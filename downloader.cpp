#include "downloader.h"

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
    const fs::path temporary_path = output_directory / ".downloader_response.tmp";

    for (int redirect_count = 0; redirect_count <= max_redirects; ++redirect_count) {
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
        if (!received) {
            fs::remove(temporary_path);
            return false;
        }

        if (response.status_code >= 300 && response.status_code < 400) {
            if (response.location.empty()) {
                error_message = "重新導向 response 缺少 Location。";
                fs::remove(temporary_path);
                return false;
            }
            if (redirect_count == max_redirects) {
                error_message = "重新導向次數超過上限。";
                fs::remove(temporary_path);
                return false;
            }
            Url redirected_url;
            if (!resolve_url(current_url, response.location, redirected_url,
                             error_message)) {
                fs::remove(temporary_path);
                return false;
            }
            current_url = redirected_url;
            continue;
        }

        if (response.status_code < 200 || response.status_code >= 300) {
            error_message = "HTTP 回應狀態碼: " + to_string(response.status_code);
            fs::remove(temporary_path);
            return false;
        }
        if (!url_to_local_path(current_url, output_directory, saved_path,
                               error_message)) {
            fs::remove(temporary_path);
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
            string rewritten;
            if (!rewrite_html_links(html, current_url, saved_path,
                                    output_directory, allow_external,
                                    rewritten, error_message)) {
                fs::remove(temporary_path);
                return false;
            }
            ofstream rewritten_output(temporary_path, ios::binary | ios::trunc);
            rewritten_output.write(rewritten.data(), static_cast<streamsize>(rewritten.size()));
            if (!rewritten_output) {
                error_message = "寫入改寫後 HTML 失敗。";
                fs::remove(temporary_path);
                return false;
            }
        }
        error_code file_error;
        fs::create_directories(saved_path.parent_path(), file_error);
        if (file_error) {
            error_message = "無法建立輸出檔案的目錄: " +
                            saved_path.parent_path().string() +
                            " (" + file_error.message() + ")";
            fs::remove(temporary_path);
            return false;
        }
        fs::remove(saved_path, file_error);
        fs::rename(temporary_path, saved_path, file_error);
        if (file_error) {
            error_message = "無法建立輸出檔案: " + saved_path.string() +
                            " (" + file_error.message() + ")";
            fs::remove(temporary_path);
            return false;
        }
        return true;
    }
    error_message = "重新導向失敗。";
    return false;
}

bool download_site(const Url& start_url, const fs::path& output_directory,
                   size_t max_depth, bool allow_external,
                   string& error_message) {
    error_message.clear();
    const auto site_start = chrono::steady_clock::now();
    size_t downloaded_files = 0;
    uintmax_t downloaded_bytes = 0;
    DownloadQueue queue;
    queue.add_start_url(start_url);

    while (!queue.empty()) {
        const DownloadTask task = queue.pop();
        fs::path saved_path;
        string download_error;
        if (!download_page(task.url, output_directory, saved_path,
                           download_error, allow_external)) {
            continue;
        }

        error_code size_error;
        const uintmax_t file_size = fs::file_size(saved_path, size_error);
        if (!size_error) {
            ++downloaded_files;
            downloaded_bytes += file_size;
        }
        const double elapsed = chrono::duration<double>(
            chrono::steady_clock::now() - site_start).count();
        cout << "[總計] 檔案: " << downloaded_files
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
    return true;
}
