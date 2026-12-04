#include "ui.h"

#include "control.h"
#include "downloader.h"
#include "state.h"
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

namespace {

enum class ResumeChoice { Resume, Restart, Failed };

// 詢問使用者要「繼續」或「重新下載」；輸入不合法會重問，遇到 EOF 回傳 Failed。
ResumeChoice ask_resume_choice() {
    while (true) {
        cout << "請選擇：[1] 繼續下載（跳過已完成） / [2] 重新下載（刪除已完成檔案後從頭）: ";
        string answer;
        if (!getline(cin, answer)) {
            return ResumeChoice::Failed;
        }
        const string whitespace = " \t\r";
        const string::size_type first = answer.find_first_not_of(whitespace);
        string choice;
        if (first != string::npos) {
            const string::size_type last = answer.find_last_not_of(whitespace);
            choice = answer.substr(first, last - first + 1);
            for (char& character : choice) {
                if (character >= 'A' && character <= 'Z') {
                    character = static_cast<char>(character - 'A' + 'a');
                }
            }
        }
        if (choice == "1" || choice == "c" || choice == "continue") {
            return ResumeChoice::Resume;
        }
        if (choice == "2" || choice == "r" || choice == "restart") {
            return ResumeChoice::Restart;
        }
        cerr << "請輸入 1（繼續）或 2（重新下載）。\n";
    }
}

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

    // 偵測輸出目錄是否有上次停止留下的進度檔（必須在啟動停止監聽執行緒前詢問，避免爭搶 stdin）。
    ProgressData saved_progress;
    const ProgressData* resume_progress = nullptr;
    error_code exists_error;
    if (fs::exists(progress_file_path(options.output_directory), exists_error) &&
        !exists_error) {
        string load_error;
        if (!load_progress(options.output_directory, saved_progress, load_error)) {
            cerr << "警告: 舊進度檔已損毀（" << load_error
                 << "），已刪除進度檔並將從頭下載。\n";
            remove_progress(options.output_directory);
        } else {
            cout << "偵測到未完成的下載進度：\n"
                 << "  起始 URL: " << url_to_string(saved_progress.start_url) << "\n"
                 << "  深度: " << saved_progress.max_depth
                 << "，外部網站: " << (saved_progress.allow_external ? "允許" : "不允許") << "\n"
                 << "  已完成: " << saved_progress.done.size()
                 << " 個，未完成: " << saved_progress.pending.size()
                 << " 個，失敗: " << saved_progress.failed.size() << " 個\n";
            const bool settings_differ =
                url_to_string(saved_progress.start_url) != url_to_string(options.parsed_url) ||
                saved_progress.max_depth != options.max_depth ||
                saved_progress.allow_external != options.allow_external;
            if (settings_differ) {
                cout << "注意: 目前參數與進度檔不同；若選擇「繼續」，將沿用進度檔原本的設定。\n";
            }

            const ResumeChoice choice = ask_resume_choice();
            if (choice == ResumeChoice::Failed) {
                cerr << "錯誤: 偵測到舊進度檔，但無法讀取使用者選擇。\n";
                return 1;
            }
            if (choice == ResumeChoice::Resume) {
                options.parsed_url = saved_progress.start_url;
                options.url = url_to_string(saved_progress.start_url);
                options.max_depth = saved_progress.max_depth;
                options.allow_external = saved_progress.allow_external;
                resume_progress = &saved_progress;
            } else {
                const size_t deleted = delete_completed_files(options.output_directory, saved_progress);
                remove_progress(options.output_directory);
                cout << "已刪除上次下載的 " << deleted << " 個檔案，將從頭重新下載。\n";
            }
        }
    }

    cout << "（下載中輸入 q 並按 Enter 可隨時停止）\n";
    string download_error;
    start_stop_listener();
    const bool downloaded = download_site(options.parsed_url, options.output_directory,
                                          options.max_depth, options.allow_external,
                                          download_error, resume_progress);
    stop_stop_listener();
    if (stop_requested()) {
        cout << "下載已停止。\n";
        return 0;
    }
    if (!downloaded) {
        cerr << "錯誤: " << download_error << "\n";
        return 1;
    }
    cout << "下載完成。\n";
    return 0;
}
