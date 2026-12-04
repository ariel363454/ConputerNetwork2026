#include "downloader.h"

#include "control.h"
#include "http.h"
#include "html_parser.h"
#include "state.h"

#include <cctype>
#include <fstream>
#include <chrono>
#include <iomanip>
#include <iostream>
#include <atomic>
#include <thread>

using namespace std;
namespace fs = std::filesystem;

namespace {

// 下載中的半成品一律先寫到這個暫存檔，完整收完才 rename 成正式檔名，
// 因此停止時正式路徑上不會出現不完整的檔案。
const char* const TEMPORARY_FILE_NAME = ".downloader_response.tmp";

void remove_quietly(const fs::path& path) {
    error_code ignored;
    fs::remove(path, ignored);
}

struct ProgressState {
    atomic<size_t> current{0};
    atomic<size_t> total{0};
    atomic<bool> done{false};
};

void print_progress(const string& label, const ProgressState& state,
                    chrono::steady_clock::time_point start) {
    const size_t current = state.current.load();
    const size_t total = state.total.load();
    const double seconds = chrono::duration<double>(chrono::steady_clock::now() - start).count();
    const double speed = seconds > 0.0 ? current / seconds : 0.0;
    cout << "\r" << label << " " << current << " bytes";
    if (total > 0) {
        const double percent = 100.0 * current / total;
        const int filled = min(20, static_cast<int>(percent / 5.0));
        cout << " [" << string(filled, '#') << string(20 - filled, '-') << "] "
             << fixed << setprecision(1) << percent << "%";
        const double remaining = speed > 0.0 ? (total - current) / speed : 0.0;
        cout << " ETA " << setprecision(1) << remaining << "s";
    } else {
        cout << " [--------------------] --% ETA --";
    }
    cout << " speed " << setprecision(1) << speed << " B/s" << flush;
}

string safe_component(const string& component) {
    string safe;
    for (unsigned char character : component) {
        const bool control = character < 32;
        const bool illegal = character == '<' || character == '>' ||
                             character == ':' || character == '"' ||
                             character == '/' || character == '\\' ||
                             character == '|' || character == '?' ||
                             character == '*';
        safe += (control || illegal) ? '_' : static_cast<char>(character);
    }
    while (!safe.empty() && (safe.back() == '.' || safe.back() == ' ')) {
        safe.back() = '_';
    }
    return safe.empty() ? "_" : safe;
}

}

bool url_to_local_path(const Url& url, const fs::path& output_directory,
                       fs::path& local_path, string& error_message) {
    error_message.clear();
    if (output_directory.empty()) {
        error_message = "輸出目錄不可為空。";
        return false;
    }

    string url_path = url.path.empty() ? "/" : url.path;
    const string::size_type query = url_path.find('?');
    if (query != string::npos) url_path.erase(query);
    const bool directory_url = url_path.empty() || url_path.back() == '/';

    fs::path result = output_directory;
    size_t start = 0;
    while (start < url_path.size()) {
        while (start < url_path.size() && url_path[start] == '/') ++start;
        if (start == url_path.size()) break;
        const size_t end = url_path.find('/', start);
        const string component = url_path.substr(
            start, end == string::npos ? string::npos : end - start);
        if (component != "." && component != ".." && !component.empty()) {
            result /= safe_component(component);
        }
        if (end == string::npos) break;
        start = end + 1;
    }

    if (directory_url || result == output_directory) {
        result /= "index.htm";
    }
    local_path = result;
    return true;
}

bool download_page(const Url& url, const fs::path& output_directory,
                   fs::path& saved_path, string& error_message,
                   bool allow_external) {
    Url current_url = url;
    constexpr int max_redirects = 5;
    const fs::path temporary_path = output_directory / TEMPORARY_FILE_NAME;

    for (int redirect_count = 0; redirect_count <= max_redirects; ++redirect_count) {
        if (stop_requested()) {
            remove_quietly(temporary_path);
            error_message = STOP_MESSAGE;
            return false;
        }
        fs::path display_path;
        url_to_local_path(current_url, output_directory, display_path, error_message);
        const auto start_time = chrono::steady_clock::now();
        const string progress_label = "下載: " + current_url.host + current_url.path +
                                      " -> " + display_path.string();
        const int socket_fd = send_get_request(current_url, error_message);
        if (socket_fd < 0) return false;

        ofstream output(temporary_path, ios::binary | ios::trunc);
        if (!output) {
            error_message = "無法開啟暫存檔案: " + temporary_path.string();
            close_http_socket(socket_fd);
            return false;
        }
        HttpResponse response;
        ProgressState progress_state;
        atomic<bool> display_finished{false};
        thread display_thread([&]() {
            while (!display_finished.load()) {
                print_progress(progress_label, progress_state, start_time);
                this_thread::sleep_for(chrono::milliseconds(100));
            }
            print_progress(progress_label, progress_state, start_time);
            cout << "\n";
        });
        const ProgressCallback progress = [&](size_t current, size_t total) {
            progress_state.current.store(current);
            progress_state.total.store(total);
        };
        const bool received = receive_http_response_to_stream(
            socket_fd, response, output, error_message, progress);
        display_finished.store(true);
        display_thread.join();
        output.close();
        close_http_socket(socket_fd);
        if (!received || !output) {
            if (received && !output) {
                error_message = "寫入暫存檔案失敗: " + temporary_path.string();
            }
            remove_quietly(temporary_path);
            return false;
        }

        if (response.status_code >= 300 && response.status_code < 400) {
            if (response.location.empty()) {
                error_message = "重新導向 response 缺少 Location。";
                remove_quietly(temporary_path);
                return false;
            }
            if (redirect_count == max_redirects) {
                error_message = "重新導向次數超過上限。";
                remove_quietly(temporary_path);
                return false;
            }
            Url redirected_url;
            if (!resolve_url(current_url, response.location, redirected_url,
                             error_message)) {
                remove_quietly(temporary_path);
                return false;
            }
            current_url = redirected_url;
            continue;
        }

        if (response.status_code < 200 || response.status_code >= 300) {
            error_message = "HTTP 回應狀態碼: " + to_string(response.status_code);
            remove_quietly(temporary_path);
            return false;
        }
        if (!url_to_local_path(current_url, output_directory, saved_path,
                               error_message)) {
            remove_quietly(temporary_path);
            return false;
        }
        bool is_html = false;
        for (const auto& header : response.headers) {
            if (header.first.size() == 12) {
                string name = header.first;
                for (char& c : name) if (c >= 'A' && c <= 'Z') c = c - 'A' + 'a';
                if (name == "content-type" && header.second.find("text/html") != string::npos) {
                    is_html = true;
                }
            }
        }
        if (is_html) {
            ifstream input(temporary_path, ios::binary);
            string html((istreambuf_iterator<char>(input)), {});
            input.close();
            string rewritten;
            if (!rewrite_html_links(html, current_url, saved_path,
                                    output_directory, allow_external,
                                    rewritten, error_message)) {
                remove_quietly(temporary_path);
                return false;
            }
            ofstream rewritten_output(temporary_path, ios::binary | ios::trunc);
            rewritten_output.write(rewritten.data(), static_cast<streamsize>(rewritten.size()));
            rewritten_output.close();
            if (!rewritten_output) {
                error_message = "寫入改寫後 HTML 失敗。";
                remove_quietly(temporary_path);
                return false;
            }
        }
        if (stop_requested()) {
            // 改寫期間才收到停止指令：不把檔案搬進正式路徑，留給進度檔記為 pending。
            remove_quietly(temporary_path);
            error_message = STOP_MESSAGE;
            return false;
        }
        error_code file_error;
        fs::create_directories(saved_path.parent_path(), file_error);
        if (file_error) {
            error_message = "無法建立輸出檔案的目錄: " +
                            saved_path.parent_path().string() +
                            " (" + file_error.message() + ")";
            remove_quietly(temporary_path);
            return false;
        }
        error_code remove_old_error;
        fs::remove(saved_path, remove_old_error);
        fs::rename(temporary_path, saved_path, file_error);
        if (file_error) {
            error_message = "無法建立輸出檔案: " + saved_path.string() +
                            " (" + file_error.message() + ")";
            remove_quietly(temporary_path);
            return false;
        }
        return true;
    }
    error_message = "重新導向失敗。";
    return false;
}

bool download_site(const Url& start_url, const fs::path& output_directory,
                   size_t max_depth, bool allow_external,
                   string& error_message,
                   const ProgressData* resume_progress) {
    error_message.clear();
    const auto site_start = chrono::steady_clock::now();
    size_t downloaded_files = 0;
    size_t failed_files = 0;
    uintmax_t downloaded_bytes = 0;
    DownloadQueue queue;

    // 去除輸出目錄結尾多餘的斜線，確保 lexically_relative 不會產生 "../"。
    fs::path base_directory = output_directory.lexically_normal();
    if (base_directory.filename().empty() && base_directory.has_parent_path() &&
        base_directory != base_directory.root_path()) {
        base_directory = base_directory.parent_path();
    }

    // 上次程式被強制結束時可能殘留的半成品與進度暫存檔，開始前先清掉。
    remove_quietly(output_directory / TEMPORARY_FILE_NAME);
    remove_quietly(progress_file_path(output_directory).string() + ".tmp");

    // 進度資料：成功 / 失敗清單隨下載累積，停止時再補上尚未下載的工作。
    ProgressData progress;
    progress.start_url = start_url;
    progress.max_depth = max_depth;
    progress.allow_external = allow_external;

    if (resume_progress != nullptr) {
        // 繼續下載：已完成的物件若本機檔還在就跳過並計入統計；若已遺失則重新排入佇列。
        for (const ProgressEntry& entry : resume_progress->done) {
            error_code file_error;
            const fs::path local_file = base_directory / entry.local_path;
            if (fs::exists(local_file, file_error) && !file_error &&
                fs::is_regular_file(local_file, file_error) && !file_error) {
                progress.done.push_back(entry);
                queue.mark_done(entry.url);
                ++downloaded_files;
                const uintmax_t file_size = fs::file_size(local_file, file_error);
                if (!file_error) downloaded_bytes += file_size;
            } else {
                queue.add_task({entry.url, entry.depth});
            }
        }
        for (const ProgressEntry& entry : resume_progress->failed) {
            progress.failed.push_back(entry);
            queue.mark_done(entry.url);
            ++failed_files;
        }
        for (const ProgressEntry& entry : resume_progress->pending) {
            queue.add_task({entry.url, entry.depth});
        }
        if (queue.empty() && progress.done.empty()) {
            queue.add_start_url(start_url);
        }
        cout << "[繼續] 跳過已完成 " << progress.done.size()
             << " 個，剩餘待下載 " << queue.size() << " 個。\n";
    } else {
        queue.add_start_url(start_url);
    }

    // 結束時（完成或停止）顯示成功 / 失敗數量。
    const auto print_summary = [&]() {
        cout << "[結果] 成功 " << downloaded_files << " 個、失敗 "
             << failed_files << " 個，共 " << downloaded_bytes << " bytes\n";
    };

    // 使用者停止：把中斷的工作（若有）與佇列剩餘工作記為 pending，寫入進度檔。
    const auto stop_and_save = [&](const DownloadTask* interrupted) {
        progress.pending.clear();
        if (interrupted != nullptr) {
            progress.pending.push_back({interrupted->url, interrupted->depth, ""});
        }
        for (const DownloadTask& task : queue.pending_tasks()) {
            progress.pending.push_back({task.url, task.depth, ""});
        }
        print_summary();
        string save_error;
        if (save_progress(output_directory, progress, save_error)) {
            cout << "[進度] 已儲存 " << progress_file_path(output_directory).string()
                 << "（完成 " << progress.done.size() << "、未完成 "
                 << progress.pending.size() << "）\n";
        } else {
            cerr << "[進度] " << save_error << "\n";
        }
        error_message = STOP_MESSAGE;
        return false;
    };

    while (!queue.empty()) {
        // 每個物件開始前檢查停止旗標；下載中的物件則由 http 模組的 recv 迴圈中斷。
        if (stop_requested()) return stop_and_save(nullptr);
        const DownloadTask task = queue.pop();
        fs::path saved_path;
        string download_error;
        if (!download_page(task.url, output_directory, saved_path,
                           download_error, allow_external)) {
            if (stop_requested()) {
                // 半成品只存在暫存檔，download_page 已刪除，不會留下不完整的檔案；
                // 這個物件記為 pending，之後繼續下載時會重抓。
                return stop_and_save(&task);
            }
            if (task.depth == 0) {
                // 起始頁（使用者指定的主頁）失敗：整體視為失敗，不繼續。
                error_message = "起始頁下載失敗: " + download_error;
                return false;
            }
            // 子資源失敗：記錄後略過，不中斷整體下載。
            ++failed_files;
            progress.failed.push_back({task.url, task.depth, ""});
            cerr << "[失敗] " << task.url.host << task.url.path
                 << "：" << download_error << "\n";
            continue;
        }

        progress.done.push_back({task.url, task.depth,
                                 saved_path.lexically_normal()
                                     .lexically_relative(base_directory)
                                     .generic_string()});
        error_code size_error;
        const uintmax_t file_size = fs::file_size(saved_path, size_error);
        if (!size_error) {
            ++downloaded_files;
            downloaded_bytes += file_size;
        }
        const double elapsed = chrono::duration<double>(
            chrono::steady_clock::now() - site_start).count();
        cout << "[總計] 檔案: " << downloaded_files
             << "，失敗: " << failed_files
             << "，容量: " << downloaded_bytes << " bytes"
             << "，耗時: " << fixed << setprecision(1) << elapsed << "s\n";

        if (task.depth >= max_depth) continue;
        const string extension = saved_path.extension().string();
        if (extension != ".htm" && extension != ".html" &&
            extension != ".HTML" && extension != ".HTM") {
            continue;
        }

        ifstream input(saved_path, ios::binary);
        if (!input) continue;
        const string html((istreambuf_iterator<char>(input)), {});
        vector<string> links;
        extract_html_links(html, links);
        for (const string& reference : links) {
            if (reference.empty() || reference[0] == '#' ||
                reference.compare(0, 5, "data:") == 0 ||
                reference.compare(0, 11, "javascript:") == 0 ||
                reference.compare(0, 7, "mailto:") == 0) {
                continue;
            }
            Url child;
            string resolve_error;
            if (!resolve_url(task.url, reference, child, resolve_error)) continue;
            queue.add_link(child, start_url, task.depth, max_depth,
                           allow_external);
        }
    }
    print_summary();
    remove_progress(output_directory);  // 全部完成，不再需要進度檔
    return true;
}
