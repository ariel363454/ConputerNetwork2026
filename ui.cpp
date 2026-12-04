#include "ui.h"

#include "control.h"
#include "downloader.h"
#include "state.h"
#include "url.h"
#include <algorithm>
#include <cctype>
#include <filesystem>
#include <iostream>
#include <limits>
#include <stdexcept>

using namespace std;
namespace fs = std::filesystem;

namespace {

// 解析逗號分隔的檔案類型清單（例如 "jpg,png" 或 ".JPG, .png"），轉小寫並去重。
bool parse_allowed_types(const string& text, vector<string>& result) {
    result.clear();
    if (text.empty()) return false;
    string::size_type start = 0;
    while (true) {
        const string::size_type comma = text.find(',', start);
        string token = text.substr(
            start, comma == string::npos ? string::npos : comma - start);
        const string whitespace = " \t\r";
        const string::size_type first = token.find_first_not_of(whitespace);
        if (first == string::npos) return false;
        const string::size_type last = token.find_last_not_of(whitespace);
        token = token.substr(first, last - first + 1);
        if (!token.empty() && token[0] == '.') token.erase(0, 1);
        if (token.empty()) return false;
        for (char& character : token) {
            const unsigned char byte = static_cast<unsigned char>(character);
            if (!isalnum(byte) && character != '-' && character != '_') return false;
            character = static_cast<char>(tolower(byte));
        }
        if (find(result.begin(), result.end(), token) == result.end()) {
            result.push_back(token);
        }
        if (comma == string::npos) break;
        start = comma + 1;
    }
    return !result.empty();
}

// 將檔案類型清單格式化為 "jpg, png" 顯示字串。
string join_types(const vector<string>& types) {
    string text;
    for (size_t i = 0; i < types.size(); ++i) {
        if (i > 0) text += ", ";
        text += types[i];
    }
    return text;
}

// 嚴格解析非負整數（只接受純數字 0~9，避免 stoull 把 "-1" 轉成極大正數）。
bool parse_non_negative_size(const string& text, size_t& value) {
    if (text.empty()) return false;
    for (unsigned char c : text) {
        if (!isdigit(c)) return false;
    }
    try {
        size_t parsed = 0;
        const unsigned long long n = stoull(text, &parsed);
        if (parsed != text.size() || n > numeric_limits<size_t>::max()) return false;
        value = static_cast<size_t>(n);
        return true;
    } catch (...) {
        return false;
    }
}

// 解析檔案大小字串（例如 "102400"、"100KB"、"2MB"、"1GB"），回傳位元組數（必須 > 0）。
bool parse_byte_size(const string& raw, size_t& bytes) {
    const string whitespace = " \t\r";
    const string::size_type first = raw.find_first_not_of(whitespace);
    if (first == string::npos) return false;
    const string::size_type last = raw.find_last_not_of(whitespace);
    const string text = raw.substr(first, last - first + 1);

    size_t pos = 0;
    while (pos < text.size() && isdigit(static_cast<unsigned char>(text[pos]))) ++pos;
    if (pos == 0) return false;

    unsigned long long value = 0;
    try {
        value = stoull(text.substr(0, pos));
    } catch (...) {
        return false;
    }
    if (value == 0) return false;

    string unit = text.substr(pos);
    for (char& c : unit) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));

    unsigned long long multiplier = 1;
    if (unit.empty() || unit == "b") multiplier = 1;
    else if (unit == "k" || unit == "kb") multiplier = 1024ULL;
    else if (unit == "m" || unit == "mb") multiplier = 1024ULL * 1024ULL;
    else if (unit == "g" || unit == "gb") multiplier = 1024ULL * 1024ULL * 1024ULL;
    else return false;

    if (value > numeric_limits<size_t>::max() / multiplier) return false;
    bytes = static_cast<size_t>(value * multiplier);
    return true;
}

}

// 印出命令列用法與所有支援的參數說明。
void print_usage(const char* program) {
    cerr << "用法: " << program << " <URL> <輸出目錄> [選項]\n"
         << "\n"
         << "目前支援的選項:\n"
         << "  -h, --help       顯示這段說明\n"
         << "  --allow-external 允許下載不同 host 的連結\n"
         << "  --depth N        遞迴下載最大深度（預設 0）\n"
         << "  --concurrency N  同時下載檔案上限（預設 1，範圍 1~64）\n"
         << "  --types LIST     只下載指定類型（逗號分隔，例如 jpg,png）\n"
         << "  --min-size SIZE  只下載大於等於此大小的檔案（例如 100KB、1MB）\n"
         << "  --max-size SIZE  只下載小於等於此大小的檔案（例如 5MB）\n";
}

// 驗證輸出目錄：若已存在則確認必須是資料夾，若不存在則自動遞迴建立。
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

// 命令列模式：解析 <URL> <輸出目錄> 與各項選項，完成格式檢查後填入 CommandLineOptions。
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
            if (!parse_non_negative_size(argv[++index], options.max_depth)) {
                cerr << "錯誤: depth 必須是非負整數。\n";
                return false;
            }
        } else if (string(argv[index]) == "--concurrency" && index + 1 < argc) {
            size_t concurrency = 0;
            if (!parse_non_negative_size(argv[++index], concurrency) ||
                concurrency < 1 || concurrency > 64) {
                cerr << "錯誤: concurrency 必須是 1 到 64 之間的正整數。\n";
                return false;
            }
            options.max_concurrency = concurrency;
        } else if (string(argv[index]) == "--types" && index + 1 < argc) {
            if (!parse_allowed_types(argv[++index], options.allowed_types)) {
                cerr << "錯誤: types 格式無效（請以逗號分隔副檔名，例如 jpg,png）。\n";
                return false;
            }
        } else if (string(argv[index]) == "--min-size" && index + 1 < argc) {
            if (!parse_byte_size(argv[++index], options.min_size)) {
                cerr << "錯誤: min-size 格式無效（請輸入正整數或加單位 B/KB/MB/GB，例如 100KB）。\n";
                return false;
            }
        } else if (string(argv[index]) == "--max-size" && index + 1 < argc) {
            if (!parse_byte_size(argv[++index], options.max_size)) {
                cerr << "錯誤: max-size 格式無效（請輸入正整數或加單位 B/KB/MB/GB，例如 5MB）。\n";
                return false;
            }
        } else {
            cerr << "錯誤: 尚未支援選項: " << argv[index] << "\n";
            print_usage(argv[0]);
            return false;
        }
    }

    if (options.min_size > 0 && options.max_size > 0 && options.min_size > options.max_size) {
        cerr << "錯誤: 最小檔案大小不可大於最大檔案大小。\n";
        return false;
    }

    return true;
}

// 互動模式（未帶命令列參數時）：依序提示使用者輸入 URL、輸出目錄與各項下載設定。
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
    if (!depth_text.empty() && !parse_non_negative_size(depth_text, options.max_depth)) {
        cerr << "錯誤: depth 必須是非負整數。\n";
        return false;
    }

    cout << "請輸入同時下載檔案上限（預設 1，範圍 1~64）: ";
    string concurrency_text;
    getline(cin, concurrency_text);
    if (!concurrency_text.empty()) {
        size_t concurrency = 0;
        if (!parse_non_negative_size(concurrency_text, concurrency) ||
            concurrency < 1 || concurrency > 64) {
            cerr << "錯誤: concurrency 必須是 1 到 64 之間的正整數。\n";
            return false;
        }
        options.max_concurrency = concurrency;
    }

    cout << "請輸入只下載的檔案類型（例如 jpg,png，留空表示全部）: ";
    string types_text;
    getline(cin, types_text);
    if (!types_text.empty() && !parse_allowed_types(types_text, options.allowed_types)) {
        cerr << "錯誤: 檔案類型格式無效（請以逗號分隔副檔名，例如 jpg,png）。\n";
        return false;
    }

    cout << "請輸入最小檔案大小限制（例如 100KB，留空表示不限）: ";
    string min_size_text;
    getline(cin, min_size_text);
    if (!min_size_text.empty() && !parse_byte_size(min_size_text, options.min_size)) {
        cerr << "錯誤: 最小檔案大小格式無效（例如 100KB、1MB）。\n";
        return false;
    }

    cout << "請輸入最大檔案大小限制（例如 5MB，留空表示不限）: ";
    string max_size_text;
    getline(cin, max_size_text);
    if (!max_size_text.empty() && !parse_byte_size(max_size_text, options.max_size)) {
        cerr << "錯誤: 最大檔案大小格式無效（例如 5MB）。\n";
        return false;
    }
    if (options.min_size > 0 && options.max_size > 0 && options.min_size > options.max_size) {
        cerr << "錯誤: 最小檔案大小不可大於最大檔案大小。\n";
        return false;
    }

    string url_error;
    if (!parse_url(options.url, options.parsed_url, url_error)) {
        cerr << "錯誤: URL 格式無效；" << url_error << "\n";
        return false;
    }

    return validate_output_directory(options.output_directory);
}

// 顯示目前生效的下載設定摘要。
void print_options(const CommandLineOptions& options) {
    cout << "URL: " << options.url << "\n"
         << "輸出目錄: " << options.output_directory << "\n"
         << "同時下載上限: " << options.max_concurrency << "\n";
    if (!options.allowed_types.empty()) {
        cout << "檔案類型過濾: " << join_types(options.allowed_types) << "\n";
    }
    if (options.min_size > 0) {
        cout << "最小檔案大小: " << options.min_size << " bytes\n";
    }
    if (options.max_size > 0) {
        cout << "最大檔案大小: " << options.max_size << " bytes\n";
    }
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

// 程式主流程：讀取參數 → 偵測舊進度檔（繼續或重新）→ 啟動停止監聽執行緒 → 執行下載 → 回報結果。
int run_program(int argc, char* argv[]) {
    CommandLineOptions options;
    // 未帶參數進入互動模式，帶參數則走命令列模式，兩者產出相同的 CommandLineOptions 結構。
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
                 << "，外部網站: " << (saved_progress.allow_external ? "允許" : "不允許");
            if (!saved_progress.allowed_types.empty()) {
                cout << "，檔案類型: " << join_types(saved_progress.allowed_types);
            }
            if (saved_progress.min_size > 0) {
                cout << "，最小: " << saved_progress.min_size << " B";
            }
            if (saved_progress.max_size > 0) {
                cout << "，最大: " << saved_progress.max_size << " B";
            }
            cout << "\n"
                 << "  已完成: " << saved_progress.done.size()
                 << " 個，未完成: " << saved_progress.pending.size()
                 << " 個，失敗: " << saved_progress.failed.size() << " 個\n";
            const bool settings_differ =
                url_to_string(saved_progress.start_url) != url_to_string(options.parsed_url) ||
                saved_progress.max_depth != options.max_depth ||
                saved_progress.allow_external != options.allow_external ||
                saved_progress.allowed_types != options.allowed_types ||
                saved_progress.min_size != options.min_size ||
                saved_progress.max_size != options.max_size;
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
                options.allowed_types = saved_progress.allowed_types;
                options.min_size = saved_progress.min_size;
                options.max_size = saved_progress.max_size;
                resume_progress = &saved_progress;
            } else {
                const size_t deleted = delete_completed_files(options.output_directory, saved_progress);
                remove_progress(options.output_directory);
                cout << "已刪除上次下載的 " << deleted << " 個檔案，將從頭重新下載。\n";
            }
        }
    }

    // 下載前啟動獨立輸入執行緒（監聽 q/quit/stop），結束後務必 join 以釋放執行緒資源。
    cout << "（下載中輸入 q 並按 Enter 可隨時停止）\n";
    string download_error;
    start_stop_listener();
    const bool downloaded = download_site(options.parsed_url, options.output_directory,
                                          options.max_depth, options.allow_external,
                                          download_error, resume_progress,
                                          options.max_concurrency,
                                          options.allowed_types,
                                          options.min_size, options.max_size);
    stop_stop_listener();
    // 區分三種結束狀態：使用者停止（回傳 0）、起始頁或系統錯誤（回傳 1）、全部完成（回傳 0）。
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
