#include "ui.h"

#include "downloader.h"
#include "url.h"
#include <filesystem>
#include <iostream>
#include <limits>
#include <stdexcept>

using namespace std;
namespace fs = std::filesystem;

void print_usage(const char* program) {
    cerr << "用法: " << program << " <URL> <輸出目錄> [選項]\n"
         << "\n"
         << "目前支援的選項:\n"
         << "  -h, --help       顯示這段說明\n"
         << "  --allow-external 允許下載不同 host 的連結\n"
         << "  --depth N        遞迴下載最大深度（預設 0）\n";
}

bool validate_output_directory(const string& path) {
    if (path.empty()) {
        cerr << "錯誤: 輸出目錄不可為空。\n";
        return false;
    }

    error_code error;
    const fs::path directory(path);
    if (fs::exists(directory, error)) {
        if (error || !fs::is_directory(directory, error)) {
            cerr << "錯誤: 輸出路徑不是目錄: " << path << "\n";
            return false;
        }
        if (error) {
            cerr << "錯誤: 無法檢查輸出目錄: " << path << "\n";
            return false;
        }
        return true;
    }

    if (error || !fs::create_directories(directory, error)) {
        if (error) {
            cerr << "錯誤: 無法建立輸出目錄: " << path
                 << " (" << error.message() << ")\n";
        } else {
            cerr << "錯誤: 無法建立輸出目錄: " << path << "\n";
        }
        return false;
    }
    return true;
}

bool parse_command_line(int argc, char* argv[], CommandLineOptions& options) {
    if (argc == 2 && (string(argv[1]) == "-h" || string(argv[1]) == "--help")) {
        print_usage(argv[0]);
        options.show_help = true;
        return true;
    }

    if (argc < 3) {
        cerr << "錯誤: 必須提供 URL 與輸出目錄。\n";
        print_usage(argv[0]);
        return false;
    }

    options.url = argv[1];
    options.output_directory = argv[2];

    string url_error;
    if (!parse_url(options.url, options.parsed_url, url_error)) {
        cerr << "錯誤: URL 格式無效；" << url_error << "\n";
        return false;
    }

    if (!validate_output_directory(options.output_directory)) {
        return false;
    }

    for (int index = 3; index < argc; ++index) {
        if (string(argv[index]) == "--allow-external") {
            options.allow_external = true;
        } else if (string(argv[index]) == "--depth" && index + 1 < argc) {
            try {
                const string value = argv[++index];
                size_t parsed = 0;
                const unsigned long long depth = stoull(value, &parsed);
                if (parsed != value.size() || depth > numeric_limits<size_t>::max()) throw invalid_argument("depth");
                options.max_depth = static_cast<size_t>(depth);
            } catch (...) {
                cerr << "錯誤: depth 必須是非負整數。\n";
                return false;
            }
        } else {
            cerr << "錯誤: 尚未支援選項: " << argv[index] << "\n";
            print_usage(argv[0]);
            return false;
        }
    }

    return true;
}

bool read_interactive_options(CommandLineOptions& options) {
    cout << "請輸入 URL: ";
    if (!getline(cin, options.url) || options.url.empty()) {
        cerr << "錯誤: URL 不可為空。\n";
        return false;
    }

    cout << "請輸入輸出目錄: ";
    if (!getline(cin, options.output_directory) || options.output_directory.empty()) {
        cerr << "錯誤: 輸出目錄不可為空。\n";
        return false;
    }

    cout << "是否下載外部網站？(y/N): ";
    string answer;
    getline(cin, answer);
    options.allow_external = answer == "y" || answer == "Y";
    cout << "請輸入最大遞迴深度（預設 0）: ";
    string depth_text;
    getline(cin, depth_text);
    if (!depth_text.empty()) {
        try { options.max_depth = stoull(depth_text); }
        catch (...) { cerr << "錯誤: depth 必須是非負整數。\n"; return false; }
    }

    string url_error;
    if (!parse_url(options.url, options.parsed_url, url_error)) {
        cerr << "錯誤: URL 格式無效；" << url_error << "\n";
        return false;
    }

    return validate_output_directory(options.output_directory);
}

void print_options(const CommandLineOptions& options) {
    cout << "URL: " << options.url << "\n"
         << "輸出目錄: " << options.output_directory << "\n";
}

int run_program(int argc, char* argv[]) {
    CommandLineOptions options;
    const bool valid = (argc == 1)
        ? read_interactive_options(options)
        : parse_command_line(argc, argv, options);

    if (!valid) {
        return 1;
    }
    if (options.show_help) {
        return 0;
    }
    print_options(options);
    string download_error;
    if (!download_site(options.parsed_url, options.output_directory,
                       options.max_depth, options.allow_external, download_error)) {
        cerr << "錯誤: " << download_error << "\n";
        return 1;
    }
    cout << "下載完成。\n";
    return 0;
}
