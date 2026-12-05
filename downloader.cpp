#include "downloader.h"

#include "control.h"
#include "http.h"
#include "html_parser.h"
#include "state.h"

#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

using namespace std;
namespace fs = std::filesystem;

namespace {

// 下載中的半成品一律先寫到各自的暫存檔，完整收完才rename成正式檔名，
// 所以多執行緒不會互相覆蓋，停止時正式路徑上也不會出現不完整的檔案
const char* const TEMPORARY_FILE_NAME = ".downloader_response.tmp";
constexpr int SINGLE_DISPLAY_REFRESH_MS = 100;  // 單檔模式進度條刷新間隔（毫秒）
constexpr int DISPLAY_REFRESH_MS = 150;         // 全站下載共用顯示執行緒刷新間隔（毫秒）
constexpr int WORKER_WAIT_MS = 200;             // Worker 等待佇列喚醒間隔（毫秒，用於定時檢查停止旗標）
constexpr int MAX_REDIRECTS = 5;                // 3xx 重新導向上限，避免無限迴圈
atomic<size_t> next_temp_id{1};

// 安全刪除檔案（透過error_code忽略檔案不存在等錯誤，避免清理階段丟出例外）
void remove_quietly(const fs::path& path) {
    error_code ignored;
    fs::remove(path, ignored);
}

// 清除輸出目錄中可能殘留的單檔跟多執行緒暫存檔（.downloader_response*.tmp）
void cleanup_response_temps(const fs::path& output_directory) {
    remove_quietly(output_directory / TEMPORARY_FILE_NAME);
    error_code dir_error;
    for (const auto& entry : fs::directory_iterator(output_directory, dir_error)) {
        if (dir_error) break;
        const string name = entry.path().filename().string();
        if (name.compare(0, 21, ".downloader_response.") == 0 &&
            name.size() > 4 &&
            name.compare(name.size() - 4, 4, ".tmp") == 0) {
            remove_quietly(entry.path());
        }
    }
}

struct ProgressState {
    atomic<size_t> current{0};
    atomic<size_t> total{0};
    atomic<bool> done{false};
};

// 每個worker對應一個顯示槽位，讓獨立的display_thread定時彙整各執行緒的進度
struct WorkerSlot {
    atomic<bool> active{false};
    atomic<size_t> current{0};
    atomic<size_t> total{0};
    string label;
    chrono::steady_clock::time_point start_time{};
};

// 單檔模式進度列：以'\r'原地覆蓋輸出已下載位元組、進度條、百分比、預估剩餘時間（ETA）跟速度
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

// 印出單一worker槽位的下載進度（未知大小像chunked時顯示--%跟ETA --）
void print_worker_progress(const WorkerSlot& slot) {
    const size_t current = slot.current.load();
    const size_t total = slot.total.load();
    const double seconds = chrono::duration<double>(
        chrono::steady_clock::now() - slot.start_time).count();
    const double speed = seconds > 0.0 ? current / seconds : 0.0;
    cout << slot.label << " " << current << " bytes";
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
    cout << " speed " << setprecision(1) << speed << " B/s";
}

// 把路徑片段中跨平台非法字元與控制字元替換成'_'，避免寫檔失敗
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

// 把URL對應到輸出目錄下的本機檔案路徑（目錄URL自動補index.htm，外部host獨立建子目錄）
bool url_to_local_path(const Url& url, const fs::path& output_directory,
                       fs::path& local_path, string& error_message,
                       const Url* start_url) {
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
    // 外部網站（host跟起始網站不同）放在獨立子目錄下，避免覆蓋起始網站的同名檔案
    if (start_url != nullptr && !is_same_host(url, *start_url)) {
        string host_dir = url.host;
        for (char& c : host_dir) {
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        }
        if (url.port != 80) host_dir += "_" + to_string(url.port);
        result /= safe_component(host_dir);
    }
    const fs::path host_root = result;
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

    if (directory_url || result == host_root) {
        result /= "index.htm";
    }
    local_path = result;
    return true;
}

namespace {

enum class PageResult {
    Saved,
    TraversedOnly,  // HTML不在過濾清單裡面，但為遞迴探索已擷取連結（不存檔）
    Skipped,        // 不符合過濾條件就略過
    Failed,
    Stopped
};

// 回傳轉成全部小寫的字串副本（供副檔名與MIME比對使用）
string to_lower_copy(string text) {
    for (char& c : text) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return text;
}

// 正規化副檔名：轉小寫、去掉前導'.'，把常見別名（jpeg->jpg、htm->html）統一
string canonical_type(string ext) {
    if (!ext.empty() && ext[0] == '.') ext.erase(0, 1);
    ext = to_lower_copy(ext);
    if (ext == "jpeg") return "jpg";
    if (ext == "htm") return "html";
    return ext;
}

// 取URL path最後一段的副檔名（去掉'.'，忽略query字串）
string url_extension(const Url& url) {
    string path = url.path;
    const size_t query = path.find('?');
    if (query != string::npos) path.erase(query);
    if (path.empty() || path.back() == '/') return "";
    const size_t slash = path.rfind('/');
    const string name = slash == string::npos ? path : path.substr(slash + 1);
    const size_t dot = name.rfind('.');
    if (dot == string::npos || dot == 0 || dot + 1 >= name.size()) return "";
    return canonical_type(name.substr(dot + 1));
}

// 從HTTP response的Content-Type header去推對應副檔名
string content_type_extension(const HttpResponse& response) {
    for (const auto& header : response.headers) {
        if (to_lower_copy(header.first) != "content-type") continue;
        string mime = header.second;
        const size_t semicolon = mime.find(';');
        if (semicolon != string::npos) mime.erase(semicolon);
        const size_t first = mime.find_first_not_of(" \t");
        if (first == string::npos) return "";
        const size_t last = mime.find_last_not_of(" \t");
        mime = to_lower_copy(mime.substr(first, last - first + 1));
        if (mime == "image/jpeg" || mime == "image/jpg") return "jpg";
        if (mime == "image/png") return "png";
        if (mime == "image/gif") return "gif";
        if (mime == "image/webp") return "webp";
        if (mime == "image/bmp") return "bmp";
        if (mime == "image/svg+xml") return "svg";
        if (mime == "image/x-icon" || mime == "image/vnd.microsoft.icon") return "ico";
        if (mime == "text/html" || mime == "application/xhtml+xml") return "html";
        if (mime == "text/css") return "css";
        if (mime == "text/plain") return "txt";
        if (mime == "application/javascript" || mime == "text/javascript") return "js";
        if (mime == "application/json") return "json";
        if (mime == "application/xml" || mime == "text/xml") return "xml";
        if (mime == "application/pdf") return "pdf";
        if (mime == "application/zip") return "zip";
        if (mime == "audio/mpeg") return "mp3";
        if (mime == "video/mp4") return "mp4";
        return "";
    }
    return "";
}

// 判斷副檔名是不是常見非HTML靜態資源（用於連線前預略過，避免浪費不必要連線）
bool is_known_static_asset_extension(const string& ext) {
    static const unordered_set<string> kStatic = {
        "jpg", "png", "gif", "bmp", "webp", "svg", "ico",
        "css", "js", "pdf", "zip", "tar", "gz", "rar", "7z",
        "mp3", "wav", "ogg", "mp4", "avi", "mov", "mkv", "webm",
        "ttf", "otf", "woff", "woff2", "eot",
        "doc", "docx", "xls", "xlsx", "ppt", "pptx",
        "txt", "xml", "json", "bin", "dat", "exe"
    };
    return kStatic.count(ext) > 0;
}

// 從HTML文字截取所有可下載子連結然後轉成絕對URL
void extract_links_from_html_text(const Url& page_url, const string& html,
                                  vector<Url>& children) {
    children.clear();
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
        if (!resolve_url(page_url, reference, child, resolve_error)) continue;
        children.push_back(child);
    }
}

// 從HTTP response header嘗試解析Content-Length；沒有這個header或格式無效就回傳false
bool parse_response_content_length(const HttpResponse& response, size_t& length) {
    for (const auto& header : response.headers) {
        if (to_lower_copy(header.first) != "content-length") continue;
        const string whitespace = " \t";
        const size_t first = header.second.find_first_not_of(whitespace);
        if (first == string::npos) return false;
        const size_t last = header.second.find_last_not_of(whitespace);
        const string value = header.second.substr(first, last - first + 1);
        try {
            size_t parsed = 0;
            const unsigned long long n = stoull(value, &parsed);
            if (parsed != value.size()) return false;
            length = static_cast<size_t>(n);
            return true;
        } catch (...) {
            return false;
        }
    }
    return false;
}

// 下載單一物件的核心實作：支援最多5次3xx重導向、類型／大小過濾、HTML連結改寫跟原子搬移
// 資料一律先寫入各執行緒獨立暫存檔（.downloader_response.<id>.tmp），完整成功才rename進正式路徑
PageResult download_page_impl(const Url& url, const fs::path& output_directory,
                              fs::path& saved_path, string& error_message,
                              bool allow_external, ProgressCallback external_progress,
                              mutex* file_mutex,
                              const unordered_set<string>& allowed_types,
                              size_t min_size, size_t max_size,
                              bool need_links, vector<Url>& discovered_links,
                              const Url* start_url = nullptr,
                              bool rewrite_html_now = true) {
    // ===== 1. 連線前類型預判與建立獨立暫存檔路徑 =====
    discovered_links.clear();
    Url current_url = url;
    const bool type_filtering = !allowed_types.empty();
    const bool size_filtering = (min_size > 0 || max_size > 0);

    // 連線前預判：開啟類型過濾時，已知的非HTML靜態資源如果不符合清單就直接略過，節省連線
    if (type_filtering) {
        const string ext = url_extension(current_url);
        if (!ext.empty() && allowed_types.count(ext) == 0 &&
            is_known_static_asset_extension(ext)) {
            error_message = "不符合檔案類型過濾";
            return PageResult::Skipped;
        }
    }

    const size_t temp_id = next_temp_id.fetch_add(1);
    const fs::path temporary_path =
        output_directory / (".downloader_response." + to_string(temp_id) + ".tmp");

    // ===== 2. 連線、送出 GET 並開啟暫存檔（含最多 MAX_REDIRECTS 次重導向） =====
    for (int redirect_count = 0; redirect_count <= MAX_REDIRECTS; ++redirect_count) {
        if (stop_requested()) {
            remove_quietly(temporary_path);
            error_message = STOP_MESSAGE;
            return PageResult::Stopped;
        }
        // 步驟1：建立TCP連線跟發HTTP GET請求，開啟本執行緒獨立暫存檔準備邊收邊寫
        fs::path display_path;
        url_to_local_path(current_url, output_directory, display_path, error_message, start_url);
        const auto start_time = chrono::steady_clock::now();
        const string progress_label = "下載: " + current_url.host + current_url.path +
                                      " -> " + display_path.string();
        const int socket_fd = send_get_request(current_url, error_message);
        if (socket_fd < 0) {
            return stop_requested() ? PageResult::Stopped : PageResult::Failed;
        }

        ofstream output(temporary_path, ios::binary | ios::trunc);
        if (!output) {
            error_message = "無法開啟暫存檔案: " + temporary_path.string();
            close_http_socket(socket_fd);
            return PageResult::Failed;
        }

        // ===== 3. Header 過濾回呼（類型與 Content-Length 下載前預判） =====
        // 步驟2：在收到HTTP header之後、還沒讀取body前判斷類型跟Content-Length大小限制
        bool skipped_by_header = false;
        string skip_reason;
        bool should_save_file = true;
        bool has_known_length = false;
        size_t stream_max_bytes = 0;
        const HeaderCallback header_check = [&](const HttpResponse& resp) -> bool {
            if (!type_filtering && !size_filtering) return true;
            const string ext_url = url_extension(current_url);
            const string ext_mime = content_type_extension(resp);
            const bool is_html_resp = (ext_mime == "html") ||
                                      (ext_mime.empty() && ext_url == "html");

            bool type_ok = true;
            if (type_filtering) {
                type_ok = (!ext_url.empty() && allowed_types.count(ext_url) > 0) ||
                          (!ext_mime.empty() && allowed_types.count(ext_mime) > 0);
            }

            bool size_ok = true;
            size_t content_length = 0;
            has_known_length = parse_response_content_length(resp, content_length);
            if (size_filtering && has_known_length) {
                if (min_size > 0 && content_length < min_size) size_ok = false;
                if (max_size > 0 && content_length > max_size) size_ok = false;
            }

            if (type_ok && size_ok) {
                should_save_file = true;
                // 如果沒有Content-Length且設了大小上限，再串流接收期間超過上限就馬上停止
                if (!has_known_length && max_size > 0) {
                    stream_max_bytes = max_size;
                }
                return true;
            }
            if (is_html_resp && need_links) {
                // HTML不符合類型或大小限制，但深度沒到上限：暫存截取子連結，不落盤
                should_save_file = false;
                stream_max_bytes = 0;
                return true;
            }
            skipped_by_header = true;
            skip_reason = !type_ok ? "不符合檔案類型過濾" : "不符合檔案大小限制";
            return false;
        };

        // ===== 4. 串流接收 body 與中斷／過濾收尾 =====
        // 步驟3：串流接收body（如果由download_site呼叫就共用外層display_thread，單檔呼叫則自建顯示執行緒）
        HttpResponse response;
        bool received = false;
        bool exceeded_max_bytes = false;
        if (external_progress) {
            received = receive_http_response_to_stream(
                socket_fd, response, output, error_message, external_progress,
                header_check, &stream_max_bytes, &exceeded_max_bytes);
        } else {
            ProgressState progress_state;
            atomic<bool> display_finished{false};
            thread display_thread([&]() {
                while (!display_finished.load()) {
                    print_progress(progress_label, progress_state, start_time);
                    this_thread::sleep_for(chrono::milliseconds(SINGLE_DISPLAY_REFRESH_MS));
                }
                print_progress(progress_label, progress_state, start_time);
                cout << "\n";
            });
            const ProgressCallback progress = [&](size_t current, size_t total) {
                progress_state.current.store(current);
                progress_state.total.store(total);
            };
            received = receive_http_response_to_stream(
                socket_fd, response, output, error_message, progress,
                header_check, &stream_max_bytes, &exceeded_max_bytes);
            display_finished.store(true);
            display_thread.join();
        }
        output.close();
        close_http_socket(socket_fd);
        if (skipped_by_header) {
            remove_quietly(temporary_path);
            error_message = skip_reason;
            return PageResult::Skipped;
        }
        if (exceeded_max_bytes) {
            // 沒有Content-Length（如chunked）時串流累計超過--max-size，直接中止然後刪除暫存檔
            remove_quietly(temporary_path);
            error_message = "檔案大小超過上限（無 Content-Length，串流中中止）";
            return PageResult::Skipped;
        }
        if (!received || !output) {
            if (received && !output) {
                error_message = "寫入暫存檔案失敗: " + temporary_path.string();
            }
            remove_quietly(temporary_path);
            return stop_requested() ? PageResult::Stopped : PageResult::Failed;
        }

        // ===== 5. 狀態碼處理（3xx 重導向與非 2xx 失敗）與無 Content-Length 大小檢查 =====
        // 步驟4：處理3xx重新導向（最多追蹤MAX_REDIRECTS次，防止無限重導向迴圈）
        if (response.status_code >= 300 && response.status_code < 400) {
            if (response.location.empty()) {
                error_message = "重新導向 response 缺少 Location。";
                remove_quietly(temporary_path);
                return PageResult::Failed;
            }
            if (redirect_count == MAX_REDIRECTS) {
                error_message = "重新導向次數超過上限。";
                remove_quietly(temporary_path);
                return PageResult::Failed;
            }
            Url redirected_url;
            if (!resolve_url(current_url, response.location, redirected_url,
                             error_message)) {
                remove_quietly(temporary_path);
                return PageResult::Failed;
            }
            current_url = redirected_url;
            continue;
        }

        // 步驟5：不是2xx回應（像404或500）就刪除暫存檔然後判定下載失敗
        if (response.status_code < 200 || response.status_code >= 300) {
            error_message = "HTTP 回應狀態碼: " + to_string(response.status_code);
            remove_quietly(temporary_path);
            return PageResult::Failed;
        }
        if (!url_to_local_path(current_url, output_directory, saved_path,
                               error_message, start_url)) {
            remove_quietly(temporary_path);
            return PageResult::Failed;
        }

        const string ext_mime = content_type_extension(response);
        const bool is_html = (ext_mime == "html");

        // 沒有Content-Length時，收完暫存檔後再用實際大小檢查下限／上限
        if (should_save_file && size_filtering && !has_known_length) {
            error_code size_error;
            const uintmax_t actual_size = fs::file_size(temporary_path, size_error);
            if (!size_error &&
                ((min_size > 0 && actual_size < min_size) ||
                 (max_size > 0 && actual_size > max_size))) {
                if (is_html && need_links) {
                    should_save_file = false;
                } else {
                    remove_quietly(temporary_path);
                    error_message = "不符合檔案大小限制（無 Content-Length，下載後檢查）";
                    return PageResult::Skipped;
                }
            }
        }

        // 如果僅為遞迴掃描連結而下載（不符合過濾類型），截取連結後就刪除暫存檔、不落盤
        if (!should_save_file) {
            if (need_links) {
                ifstream input(temporary_path, ios::binary);
                const string html((istreambuf_iterator<char>(input)), {});
                input.close();
                extract_links_from_html_text(current_url, html, discovered_links);
            }
            remove_quietly(temporary_path);
            return PageResult::TraversedOnly;
        }

        // ===== 6. HTML 子連結擷取與原子 rename 提交 =====
        // 步驟6：針對HTML頁面截取子連結（獨立呼叫時順帶改寫連結；全站下載則延後至完成後統一改寫）
        if (is_html) {
            ifstream input(temporary_path, ios::binary);
            string html((istreambuf_iterator<char>(input)), {});
            input.close();
            if (need_links) {
                extract_links_from_html_text(current_url, html, discovered_links);
            }
            if (rewrite_html_now) {
                string rewritten;
                if (!rewrite_html_links(html, current_url, saved_path,
                                        output_directory, allow_external,
                                        rewritten, error_message, start_url)) {
                    remove_quietly(temporary_path);
                    return PageResult::Failed;
                }
                ofstream rewritten_output(temporary_path, ios::binary | ios::trunc);
                rewritten_output.write(rewritten.data(), static_cast<streamsize>(rewritten.size()));
                rewritten_output.close();
                if (!rewritten_output) {
                    error_message = "寫入改寫後 HTML 失敗。";
                    remove_quietly(temporary_path);
                    return PageResult::Failed;
                }
            }
        } else if (need_links) {
            const string ext_saved = canonical_type(saved_path.extension().string());
            if (ext_saved == "html") {
                ifstream input(temporary_path, ios::binary);
                const string html((istreambuf_iterator<char>(input)), {});
                input.close();
                extract_links_from_html_text(current_url, html, discovered_links);
            }
        }
        if (stop_requested()) {
            // 改寫期間才收到停止指令：不把檔案搬進正式路徑，留給進度檔記為pending
            remove_quietly(temporary_path);
            error_message = STOP_MESSAGE;
            return PageResult::Stopped;
        }

        // 建立目標目錄跟rename搬移受file_mutex的保護，避免多執行緒競爭同一個目錄或目標檔名
        unique_lock<mutex> file_lock;
        if (file_mutex != nullptr) file_lock = unique_lock<mutex>(*file_mutex);
        error_code file_error;
        fs::create_directories(saved_path.parent_path(), file_error);
        if (file_error) {
            error_message = "無法建立輸出檔案的目錄: " +
                            saved_path.parent_path().string() +
                            " (" + file_error.message() + ")";
            remove_quietly(temporary_path);
            return PageResult::Failed;
        }
        error_code remove_old_error;
        fs::remove(saved_path, remove_old_error);
        fs::rename(temporary_path, saved_path, file_error);
        if (file_error) {
            error_message = "無法建立輸出檔案: " + saved_path.string() +
                            " (" + file_error.message() + ")";
            remove_quietly(temporary_path);
            return PageResult::Failed;
        }
        return PageResult::Saved;
    }
    error_message = "重新導向失敗。";
    return PageResult::Failed;
}

}

// 單檔下載公開介面（不含過濾跟外部worker池，供獨立呼叫跟單元測試使用）
bool download_page(const Url& url, const fs::path& output_directory,
                   fs::path& saved_path, string& error_message,
                   bool allow_external) {
    static const unordered_set<string> kEmptyTypes;
    vector<Url> unused_links;
    return download_page_impl(url, output_directory, saved_path, error_message,
                              allow_external, {}, nullptr, kEmptyTypes,
                              0, 0, false, unused_links) == PageResult::Saved;
}

// 全站遞迴下載主控函式：管理斷點續傳還原、Worker Thread Pool、即時顯示執行緒跟停止存檔
bool download_site(const Url& start_url, const fs::path& output_directory,
                   size_t max_depth, bool allow_external,
                   string& error_message,
                   const ProgressData* resume_progress,
                   size_t max_concurrency,
                   const vector<string>& allowed_types,
                   size_t min_size, size_t max_size) {
    // ===== 1. 初始化：統計、佇列、殘留清理與進度資料 =====
    error_message.clear();
    const size_t worker_count = max<size_t>(1, max_concurrency);
    unordered_set<string> allowed_set;
    for (const string& type : allowed_types) {
        const string normalized = canonical_type(type);
        if (!normalized.empty()) allowed_set.insert(normalized);
    }

    const auto site_start = chrono::steady_clock::now();
    size_t downloaded_files = 0;
    size_t failed_files = 0;
    size_t skipped_files = 0;
    uintmax_t downloaded_bytes = 0;
    // 追蹤每個已經寫入的本機相對路徑跟大小（避免像/跟/index.htm寫到同一個檔案時重複統計）
    unordered_map<string, uintmax_t> saved_file_sizes;
    DownloadQueue queue;

    // 去掉輸出目錄結尾多餘的斜線，確保lexically_relative不會產生"../"
    fs::path base_directory = output_directory.lexically_normal();
    if (base_directory.filename().empty() && base_directory.has_parent_path() &&
        base_directory != base_directory.root_path()) {
        base_directory = base_directory.parent_path();
    }

    // 開始前先清掉上次程式被強制結束時可能殘留的半成品跟進度暫存檔
    cleanup_response_temps(output_directory);
    remove_quietly(progress_file_path(output_directory).string() + ".tmp");

    // 進度資料：成功/失敗清單隨著下載累積，停止時再補上尚未下載的工作
    ProgressData progress;
    progress.start_url = start_url;
    progress.max_depth = max_depth;
    progress.allow_external = allow_external;
    progress.allowed_types = allowed_types;
    progress.min_size = min_size;
    progress.max_size = max_size;

    // ===== 2. 繼續下載：載入舊進度或加入起始頁 =====
    if (resume_progress != nullptr) {
        // 繼續下載：已完成的物件如果本機檔還在就跳過然後計入統計；如果已經遺失就重新排入佇列
        for (const ProgressEntry& entry : resume_progress->done) {
            error_code file_error;
            const fs::path local_file = base_directory / entry.local_path;
            if (fs::exists(local_file, file_error) && !file_error &&
                fs::is_regular_file(local_file, file_error) && !file_error) {
                progress.done.push_back(entry);
                queue.mark_done(entry.url);
                const uintmax_t file_size = fs::file_size(local_file, file_error);
                const uintmax_t recorded_size = file_error ? 0 : file_size;
                if (saved_file_sizes.emplace(entry.local_path, recorded_size).second) {
                    ++downloaded_files;
                    downloaded_bytes += recorded_size;
                }
            } else {
                queue.add_task({entry.url, entry.depth});
            }
        }
        for (const ProgressEntry& entry : resume_progress->visited) {
            progress.visited.push_back(entry);
            queue.mark_done(entry.url);
            ++skipped_files;
        }
        for (const ProgressEntry& entry : resume_progress->failed) {
            progress.failed.push_back(entry);
            queue.mark_done(entry.url);
            ++failed_files;
        }
        for (const ProgressEntry& entry : resume_progress->pending) {
            queue.add_task({entry.url, entry.depth});
        }
        if (queue.empty() && progress.done.empty() && progress.visited.empty()) {
            queue.add_start_url(start_url);
        }
        cout << "[繼續] 跳過已完成 " << progress.done.size()
             << " 個，剩餘待下載 " << queue.size() << " 個。\n";
    } else {
        queue.add_start_url(start_url);
    }

    // ===== 3. 啟動顯示執行緒與多執行緒共享狀態 =====
    // ---- 多執行緒共享狀態與三把互不巢狀的mutex（避免race condition跟Deadlock）----
    // 1. state_mutex：保護佇列、去重集合、進行中worker數、統計數字與進度清單
    // 2. display_mutex：保護終端輸出與各worker顯示槽位的標籤／起始時間
    // 3. file_mutex：保護目標目錄建立與檔案rename
    mutex state_mutex;
    condition_variable state_cv;
    mutex display_mutex;
    mutex file_mutex;

    size_t active_workers = 0;
    bool finished = queue.empty();
    bool start_page_failed = false;
    string start_page_error;
    vector<DownloadTask> interrupted_tasks;

    vector<unique_ptr<WorkerSlot>> slots;
    slots.reserve(worker_count);
    for (size_t i = 0; i < worker_count; ++i) {
        slots.push_back(make_unique<WorkerSlot>());
    }
    bool progress_line_dirty = false;
    atomic<bool> display_finished{false};

    // 獨立顯示執行緒：每150ms彙整並刷新正在下載的物件進度
    thread display_thread([&]() {
        while (!display_finished.load()) {
            {
                lock_guard<mutex> lock(display_mutex);
                size_t running = 0;
                const WorkerSlot* first_active = nullptr;
                for (const auto& slot : slots) {
                    if (slot->active.load()) {
                        if (first_active == nullptr) first_active = slot.get();
                        ++running;
                    }
                }
                if (running > 0 && first_active != nullptr) {
                    cout << "\r";
                    if (worker_count > 1) {
                        cout << "[同時 " << running << "/" << worker_count << "] ";
                    }
                    print_worker_progress(*first_active);
                    if (running > 1) {
                        cout << " (另有 " << (running - 1) << " 個下載中)";
                    }
                    cout << "   " << flush;
                    progress_line_dirty = true;
                }
            }
            this_thread::sleep_for(chrono::milliseconds(DISPLAY_REFRESH_MS));
        }
        lock_guard<mutex> lock(display_mutex);
        if (progress_line_dirty) {
            cout << "\n" << flush;
            progress_line_dirty = false;
        }
    });

    // ===== 4. Worker 迴圈：取任務 → 過濾 → 下載 → 解析連結 =====
    // Worker thread pool：最多同時執行worker_count條下載執行緒
    vector<thread> workers;
    workers.reserve(worker_count);
    for (size_t worker_id = 0; worker_id < worker_count; ++worker_id) {
        workers.emplace_back([&, worker_id]() {
            WorkerSlot& slot = *slots[worker_id];
            // Worker主迴圈：等待佇列有工作或結束／停止訊號，網路I/O期間完全不持有任何mutex
            while (true) {
                DownloadTask task;
                {
                    unique_lock<mutex> lock(state_mutex);
                    // 每200ms叫一次重查stop_requested()，確認所有等待中worker都能即時收工
                    state_cv.wait_for(lock, chrono::milliseconds(WORKER_WAIT_MS), [&]() {
                        return finished || stop_requested() || !queue.empty();
                    });
                    if (finished || stop_requested()) {
                        break;
                    }
                    if (queue.empty()) {
                        continue;
                    }
                    task = queue.pop();
                    ++active_workers;
                }

                // 更新本worker的進度槽位，供共用display_thread每150ms刷新顯示
                fs::path display_path;
                string path_error;
                url_to_local_path(task.url, output_directory, display_path, path_error, &start_url);
                {
                    lock_guard<mutex> lock(display_mutex);
                    slot.label = "下載: " + task.url.host + task.url.path +
                                 " -> " + display_path.string();
                    slot.start_time = chrono::steady_clock::now();
                }
                slot.current.store(0);
                slot.total.store(0);
                slot.active.store(true);

                const ProgressCallback progress_callback = [&](size_t current, size_t total) {
                    slot.current.store(current);
                    slot.total.store(total);
                };

                fs::path saved_path;
                string download_error;
                vector<Url> discovered_links;
                const PageResult result = download_page_impl(
                    task.url, output_directory, saved_path, download_error,
                    allow_external, progress_callback, &file_mutex,
                    allowed_set, min_size, max_size,
                    task.depth < max_depth, discovered_links, &start_url,
                    /*rewrite_html_now=*/false);

                slot.active.store(false);

                uintmax_t file_size = 0;
                bool has_size = false;
                if (result == PageResult::Saved) {
                    error_code size_error;
                    file_size = fs::file_size(saved_path, size_error);
                    has_size = !size_error;
                }

                size_t files_snapshot = 0;
                size_t failed_snapshot = 0;
                uintmax_t bytes_snapshot = 0;
                // 短暫取得state_mutex彙整本次下載結果、加入新發現的子連結並更新全域統計
                {
                    lock_guard<mutex> lock(state_mutex);
                    if (result == PageResult::Stopped) {
                        interrupted_tasks.push_back(task);
                        finished = true;
                    } else if (result == PageResult::Failed) {
                        if (task.depth == 0) {
                            start_page_failed = true;
                            start_page_error = "起始頁下載失敗: " + download_error;
                            finished = true;
                        } else {
                            ++failed_files;
                            progress.failed.push_back({task.url, task.depth, ""});
                        }
                    } else if (result == PageResult::Skipped ||
                               result == PageResult::TraversedOnly) {
                        ++skipped_files;
                        progress.visited.push_back({task.url, task.depth, ""});
                        for (const Url& child : discovered_links) {
                            queue.add_link(child, start_url, task.depth, max_depth,
                                           allow_external);
                        }
                    } else {
                        const string rel_path = saved_path.lexically_normal()
                                                    .lexically_relative(base_directory)
                                                    .generic_string();
                        const uintmax_t recorded_size = has_size ? file_size : 0;
                        auto existing = saved_file_sizes.find(rel_path);
                        if (existing == saved_file_sizes.end()) {
                            progress.done.push_back({task.url, task.depth, rel_path});
                            saved_file_sizes.emplace(rel_path, recorded_size);
                            if (has_size) {
                                ++downloaded_files;
                                downloaded_bytes += recorded_size;
                            }
                        } else if (has_size) {
                            downloaded_bytes = downloaded_bytes - existing->second + recorded_size;
                            existing->second = recorded_size;
                        }
                        for (const Url& child : discovered_links) {
                            queue.add_link(child, start_url, task.depth, max_depth,
                                           allow_external);
                        }
                        files_snapshot = downloaded_files;
                        failed_snapshot = failed_files;
                        bytes_snapshot = downloaded_bytes;
                    }
                    // 只有佇列清空且沒有任何worker仍在下載／解析子連結時，才算全站下載完成
                    --active_workers;
                    if (!finished && queue.empty() && active_workers == 0) {
                        finished = true;
                    }
                }
                state_cv.notify_all();

                // 釋放state_mutex後再拿display_mutex輸出結果，確保兩把鎖永不巢狀避免Deadlock
                if (result == PageResult::Failed && task.depth > 0) {
                    lock_guard<mutex> lock(display_mutex);
                    if (progress_line_dirty) {
                        cout << "\n";
                        progress_line_dirty = false;
                    }
                    cerr << "[失敗] " << task.url.host << task.url.path
                         << "：" << download_error << "\n";
                } else if (result == PageResult::Skipped) {
                    lock_guard<mutex> lock(display_mutex);
                    if (progress_line_dirty) {
                        cout << "\n";
                        progress_line_dirty = false;
                    }
                    cout << "[略過] " << task.url.host << task.url.path
                         << "（" << (download_error.empty() ? "不符合下載條件" : download_error) << "）\n";
                } else if (result == PageResult::TraversedOnly) {
                    lock_guard<mutex> lock(display_mutex);
                    if (progress_line_dirty) {
                        cout << "\n";
                        progress_line_dirty = false;
                    }
                    cout << "[掃描] " << task.url.host << task.url.path
                         << "（僅擷取連結，未儲存）\n";
                } else if (result == PageResult::Saved) {
                    const double elapsed = chrono::duration<double>(
                        chrono::steady_clock::now() - site_start).count();
                    lock_guard<mutex> lock(display_mutex);
                    if (progress_line_dirty) {
                        cout << "\n";
                        progress_line_dirty = false;
                    }
                    cout << "[完成] " << task.url.host << task.url.path
                         << " (" << file_size << " bytes)\n"
                         << "[總計] 檔案: " << files_snapshot
                         << "，失敗: " << failed_snapshot
                         << "，容量: " << bytes_snapshot << " bytes"
                         << "，耗時: " << fixed << setprecision(1) << elapsed << "s\n";
                }
            }
        });
    }

    // ===== 5. 收尾：等待執行緒、停止存檔、統一改寫 HTML 與最終統計 =====
    // 等待所有worker跟顯示執行緒安全結束，再進行最終輸出跟進度存檔
    for (thread& worker : workers) {
        if (worker.joinable()) worker.join();
    }
    display_finished.store(true);
    if (display_thread.joinable()) display_thread.join();

    const auto print_summary = [&]() {
        cout << "[結果] 成功 " << downloaded_files << " 個、失敗 "
             << failed_files << " 個";
        if (skipped_files > 0) {
            cout << "、略過 " << skipped_files << " 個";
        }
        cout << "，共 " << downloaded_bytes << " bytes\n";
    };

    // 如果是使用者停止：把所有中斷中任務跟佇列剩餘任務合併成pending，原子寫入進度檔讓下次繼續傳
    if (stop_requested()) {
        progress.pending.clear();
        for (const DownloadTask& task : interrupted_tasks) {
            progress.pending.push_back({task.url, task.depth, ""});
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
    }

    if (start_page_failed) {
        error_message = start_page_error;
        return false;
    }

    // 遞迴下載全部完成後統一改寫已儲存的HTML：只有目標檔實際存在於磁碟時才改為本機相對路徑，
    // 下載失敗（像404）、被過濾或超過深度的連結就用完整原始網址取代，避免離線點擊找不到檔案
    // （depth == 0只抓單頁不遞迴，維持原始HTML內容不更動）
    if (max_depth > 0) {
        for (const ProgressEntry& entry : progress.done) {
            const fs::path html_path = base_directory / entry.local_path;
            const string ext = canonical_type(html_path.extension().string());
            if (ext != "html") continue;
            ifstream input(html_path, ios::binary);
            if (!input) continue;
            const string html((istreambuf_iterator<char>(input)), {});
            input.close();

            string rewritten;
            string rewrite_error;
            if (!rewrite_html_links(html, entry.url, html_path, output_directory,
                                    allow_external, rewritten, rewrite_error,
                                    &start_url, /*only_existing=*/true)) {
                continue;
            }
            if (rewritten == html) continue;

            const fs::path temp_rewrite = html_path.string() + ".rewrite.tmp";
            ofstream rewritten_output(temp_rewrite, ios::binary | ios::trunc);
            rewritten_output.write(rewritten.data(), static_cast<streamsize>(rewritten.size()));
            rewritten_output.close();
            if (!rewritten_output) {
                remove_quietly(temp_rewrite);
                continue;
            }
            error_code rename_error;
            fs::rename(temp_rewrite, html_path, rename_error);
            if (rename_error) {
                remove_quietly(temp_rewrite);
                continue;
            }
            error_code size_error;
            const uintmax_t new_size = fs::file_size(html_path, size_error);
            if (!size_error) {
                auto it = saved_file_sizes.find(entry.local_path);
                if (it != saved_file_sizes.end()) {
                    downloaded_bytes = downloaded_bytes - it->second + new_size;
                    it->second = new_size;
                }
            }
        }
    }

    print_summary();
    remove_progress(output_directory);  // 全部完成，不再需要進度檔
    return true;
}
