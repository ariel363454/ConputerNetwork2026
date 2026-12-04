#include "downloader.h"

#include "http.h"

#include <cctype>
#include <fstream>

using namespace std;
namespace fs = std::filesystem;

namespace {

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
                   fs::path& saved_path, string& error_message) {
    Url current_url = url;
    constexpr int max_redirects = 5;
    const fs::path temporary_path = output_directory / ".downloader_response.tmp";

    for (int redirect_count = 0; redirect_count <= max_redirects; ++redirect_count) {
        const int socket_fd = send_get_request(current_url, error_message);
        if (socket_fd < 0) return false;

        ofstream output(temporary_path, ios::binary | ios::trunc);
        if (!output) {
            error_message = "無法開啟暫存檔案: " + temporary_path.string();
            close_http_socket(socket_fd);
            return false;
        }
        HttpResponse response;
        const bool received = receive_http_response_to_stream(
            socket_fd, response, output, error_message);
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
