#include "http.h"

#include "control.h"

#include <cerrno>
#include <cstring>
#include <netdb.h>
#include <fcntl.h>
#include <poll.h>
#include <sstream>
#include <stdexcept>
#include <algorithm>
#include <cctype>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

using namespace std;

namespace {

constexpr int IO_TIMEOUT_SECONDS = 10;
constexpr int POLL_SLICE_MS = 200;  // 每次 poll 最多等 200ms，之後檢查停止旗標

// 等待 socket 就緒（events 為 POLLIN 或 POLLOUT）。
// 把總逾時切成 200ms 的小段，每段之間檢查停止旗標，因此不會卡在 recv / connect。
// 回傳 1 = 就緒；0 = 逾時（errno=ETIMEDOUT）；-1 = 使用者停止（errno=ECANCELED）或 poll 錯誤。
int wait_socket(int socket_fd, short events) {
    int waited_ms = 0;
    while (true) {
        if (stop_requested()) {
            errno = ECANCELED;
            return -1;
        }
        pollfd descriptor{socket_fd, events, 0};
        const int ready = poll(&descriptor, 1, POLL_SLICE_MS);
        if (ready > 0) return 1;
        if (ready < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        waited_ms += POLL_SLICE_MS;
        if (waited_ms >= IO_TIMEOUT_SECONDS * 1000) {
            errno = ETIMEDOUT;
            return 0;
        }
    }
}

// 可被停止的 recv：先確認 socket 有資料可讀才呼叫 recv，所以 recv 不會長時間阻塞。
// 失敗時回傳 -1，並以 errno 區分 ECANCELED（使用者停止）、ETIMEDOUT（逾時）或其他錯誤。
ssize_t recv_with_stop(int socket_fd, char* buffer, size_t length) {
    while (true) {
        if (wait_socket(socket_fd, POLLIN) <= 0) return -1;
        const ssize_t count = recv(socket_fd, buffer, length, 0);
        if (count < 0 && errno == EINTR) continue;
        return count;
    }
}

// 根據 recv_with_stop 留下的 errno 產生錯誤訊息。
string recv_failure(const string& waiting_for) {
    if (errno == ECANCELED) return STOP_MESSAGE;
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == ETIMEDOUT) {
        return "等待 " + waiting_for + " 逾時。";
    }
    return string("recv 失敗: ") + strerror(errno);
}

// 以非阻塞模式建立 TCP 連線，透過 wait_socket 達成逾時上限與可隨時停止，最後還原原本的 socket flags。
bool connect_with_timeout(int socket_fd, const sockaddr* address,
                          socklen_t address_length) {
    const int flags = fcntl(socket_fd, F_GETFL, 0);
    if (flags < 0 || fcntl(socket_fd, F_SETFL, flags | O_NONBLOCK) < 0) return false;
    const int result = connect(socket_fd, address, address_length);
    if (result < 0 && errno != EINPROGRESS) {
        fcntl(socket_fd, F_SETFL, flags);
        return false;
    }
    if (result < 0) {
        // 非阻塞 connect：等待可寫代表連線完成，等待期間同樣可被停止。
        if (wait_socket(socket_fd, POLLOUT) <= 0) {
            const int saved_errno = errno;
            fcntl(socket_fd, F_SETFL, flags);
            errno = saved_errno;
            return false;
        }
        int socket_error = 0;
        socklen_t error_length = sizeof(socket_error);
        if (getsockopt(socket_fd, SOL_SOCKET, SO_ERROR, &socket_error,
                       &error_length) < 0 || socket_error != 0) {
            fcntl(socket_fd, F_SETFL, flags);
            errno = socket_error == 0 ? ECONNREFUSED : socket_error;
            return false;
        }
    }
    return fcntl(socket_fd, F_SETFL, flags) == 0;
}

// 設定 socket 的讀寫逾時（作為 wait_socket 之外的底層保險）。
void set_io_timeout(int socket_fd) {
    timeval timeout{IO_TIMEOUT_SECONDS, 0};
    setsockopt(socket_fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    setsockopt(socket_fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
}

// 迴圈呼叫 send() 直到完整送出 request 字串（處理部分傳送與 EINTR）。
bool send_all(int socket_fd, const string& request, string& error_message) {
    size_t sent = 0;
    while (sent < request.size()) {
        const ssize_t count = send(socket_fd, request.data() + sent,
                                   request.size() - sent, 0);
        if (count < 0) {
            if (errno == EINTR) {
                continue;
            }
            error_message = string("send 失敗: ") + strerror(errno);
            return false;
        }
        if (count == 0) {
            error_message = "send 未傳送任何資料。";
            return false;
        }
        sent += static_cast<size_t>(count);
    }
    return true;
}

// 組合 HTTP Host header 值（預設 80 port 省略埠號，非 80 則附上 :port）。
string host_header(const Url& url) {
    if (url.port == 80) {
        return url.host;
    }
    return url.host + ":" + to_string(url.port);
}

}

// 依序執行 DNS 解析（getaddrinfo）、TCP 連線與送出手工組裝的 HTTP/1.1 GET 請求。
int send_get_request(const Url& url, string& error_message) {
    error_message.clear();
    if (url.scheme != "http") {
        error_message = "HTTP socket 模組只接受 http URL。";
        return -1;
    }
    if (url.host.empty()) {
        error_message = "host 不可為空。";
        return -1;
    }

    const string port_text = to_string(url.port);
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;

    addrinfo* addresses = nullptr;
    const int lookup_result = getaddrinfo(url.host.c_str(), port_text.c_str(),
                                          &hints, &addresses);
    if (lookup_result != 0) {
        error_message = string("DNS 解析失敗: ") + gai_strerror(lookup_result);
        return -1;
    }

    int socket_fd = -1;
    string last_error;
    for (addrinfo* address = addresses; address != nullptr; address = address->ai_next) {
        socket_fd = socket(address->ai_family, address->ai_socktype, address->ai_protocol);
        if (socket_fd < 0) {
            last_error = strerror(errno);
            continue;
        }
        if (connect_with_timeout(socket_fd, address->ai_addr, address->ai_addrlen)) {
            set_io_timeout(socket_fd);
            break;
        }
        last_error = strerror(errno);
        close(socket_fd);
        socket_fd = -1;
        if (stop_requested()) break;  // 使用者已停止，不再嘗試其他位址
    }
    freeaddrinfo(addresses);

    if (socket_fd < 0 && stop_requested()) {
        error_message = STOP_MESSAGE;
        return -1;
    }
    if (socket_fd < 0) {
        error_message = "TCP 連線失敗";
        if (!last_error.empty()) {
            error_message += ": " + last_error;
        }
        return -1;
    }

    // 手工組裝 HTTP/1.1 GET 請求（使用 Connection: close，讓伺服器送完資料即關閉連線）。
    const string request = "GET " + (url.path.empty() ? "/" : url.path) +
                           " HTTP/1.1\r\n" +
                           "Host: " + host_header(url) + "\r\n" +
                           "Connection: close\r\n" +
                           "\r\n";
    if (!send_all(socket_fd, request, error_message)) {
        close(socket_fd);
        return -1;
    }
    return socket_fd;
}

// 安全關閉 HTTP socket 描述符。
void close_http_socket(int socket_fd) {
    if (socket_fd >= 0) {
        close(socket_fd);
    }
}


namespace {

// 去除 HTTP header 欄位值前後的空白與 tab。
string trim_header_value(const string& value) {
    const string whitespace = " \t";
    const string::size_type first = value.find_first_not_of(whitespace);
    if (first == string::npos) return "";
    const string::size_type last = value.find_last_not_of(whitespace);
    return value.substr(first, last - first + 1);
}

// 回傳轉成全小寫的字串副本（用於不分大小寫比對 header 名稱）。
string lowercase(string value) {
    transform(value.begin(), value.end(), value.begin(),
              [](unsigned char c) { return static_cast<char>(tolower(c)); });
    return value;
}

// 不分大小寫尋找指定名稱的 HTTP header 值，找不到回傳 nullptr。
const string* find_header(const HttpResponse& response, const string& name) {
    const string wanted = lowercase(name);
    for (const auto& header : response.headers) {
        if (lowercase(header.first) == wanted) return &header.second;
    }
    return nullptr;
}

// 解碼整段 Transfer-Encoding: chunked body。
// 每塊格式為 "<十六進位長度>[;extension]\r\n<資料>\r\n"，直到長度為 0 的結尾塊 "0\r\n\r\n"。
bool decode_chunked(const string& encoded, string& body, string& error_message) {
    size_t position = 0;
    body.clear();
    while (true) {
        const size_t line_end = encoded.find("\r\n", position);
        if (line_end == string::npos) {
            error_message = "chunked body 缺少 chunk size。";
            return false;
        }
        // 去掉可選的 chunk extension（分號之後的附加參數）再轉成 16 進位整數。
        string size_text = encoded.substr(position, line_end - position);
        const size_t extension = size_text.find(';');
        if (extension != string::npos) size_text.erase(extension);
        size_text = trim_header_value(size_text);
        if (size_text.empty()) {
            error_message = "chunk size 無效。";
            return false;
        }
        size_t chunk_size = 0;
        try {
            chunk_size = stoul(size_text, nullptr, 16);
        } catch (...) {
            error_message = "chunk size 不是有效十六進位數字。";
            return false;
        }
        position = line_end + 2;
        if (encoded.size() - position < chunk_size + 2 ||
            encoded.compare(position + chunk_size, 2, "\r\n") != 0) {
            error_message = "chunked body 長度或結尾無效。";
            return false;
        }
        body.append(encoded, position, chunk_size);
        position += chunk_size + 2;
        if (chunk_size == 0) return true;
    }
}

// 解析 HTTP status line（例如 "HTTP/1.1 200 OK"），取出版本、狀態碼與原因片語。
bool parse_status_line(const string& line, HttpResponse& response,
                      string& error_message) {
    istringstream stream(line);
    stream >> response.version >> response.status_code;
    if (response.version.empty() || response.status_code < 100 ||
        response.status_code > 999) {
        error_message = "HTTP status line 格式無效。";
        return false;
    }
    if (response.version.compare(0, 5, "HTTP/") != 0) {
        error_message = "不支援的 HTTP version。";
        return false;
    }
    const string::size_type reason_start = line.find(' ');
    if (reason_start != string::npos) {
        const string::size_type second_space = line.find(' ', reason_start + 1);
        if (second_space != string::npos) {
            response.reason_phrase = line.substr(second_space + 1);
        }
    }
    return true;
}

}

// 一次接收完整 HTTP response 至記憶體並解析 status line、headers 與 body（供小型回應或測試用）。
bool receive_http_response(int socket_fd, HttpResponse& response,
                           string& error_message) {
    response = HttpResponse{};
    error_message.clear();
    if (socket_fd < 0) {
        error_message = "socket 無效。";
        return false;
    }

    char buffer[4096];
    while (true) {
        const ssize_t count = recv_with_stop(socket_fd, buffer, sizeof(buffer));
        if (count < 0) {
            error_message = recv_failure("HTTP response");
            return false;
        }
        if (count == 0) break;
        response.raw_data.append(buffer, static_cast<size_t>(count));
    }

    const string::size_type header_end = response.raw_data.find("\r\n\r\n");
    if (header_end == string::npos) {
        error_message = "HTTP response 缺少 header 結束標記。";
        return false;
    }
    response.body_start = header_end + 4;

    const string header_block = response.raw_data.substr(0, header_end);
    string::size_type line_start = 0;
    const string::size_type first_line_end = header_block.find("\r\n");
    if (first_line_end == string::npos) {
        error_message = "HTTP response 缺少 status line。";
        return false;
    }
    response.status_line = header_block.substr(0, first_line_end);
    if (!parse_status_line(response.status_line, response, error_message)) {
        return false;
    }

    line_start = first_line_end + 2;
    while (line_start < header_block.size()) {
        const string::size_type line_end = header_block.find("\r\n", line_start);
        const string::size_type end = line_end == string::npos ? header_block.size() : line_end;
        const string line = header_block.substr(line_start, end - line_start);
        if (line.empty()) break;
        const string::size_type colon = line.find(':');
        if (colon == string::npos || colon == 0) {
            error_message = "HTTP header 格式無效。";
            return false;
        }
        response.headers.emplace_back(line.substr(0, colon),
                                     trim_header_value(line.substr(colon + 1)));
        if (line_end == string::npos) break;
        line_start = line_end + 2;
    }

    const string encoded_body = response.raw_data.substr(response.body_start);
    const string* transfer_encoding = find_header(response, "Transfer-Encoding");
    if (transfer_encoding != nullptr &&
        lowercase(*transfer_encoding).find("chunked") != string::npos) {
        if (!decode_chunked(encoded_body, response.body, error_message)) return false;
    } else {
        const string* content_length = find_header(response, "Content-Length");
        if (content_length != nullptr) {
            size_t length = 0;
            try {
                size_t parsed = 0;
                length = stoull(trim_header_value(*content_length), &parsed);
                if (parsed != trim_header_value(*content_length).size()) throw invalid_argument("length");
            } catch (...) {
                error_message = "Content-Length 格式無效。";
                return false;
            }
            if (encoded_body.size() < length) {
                error_message = "response body 短於 Content-Length。";
                return false;
            }
            response.body.assign(encoded_body, 0, length);
        } else {
            response.body = encoded_body;
        }
    }

    if (response.status_code >= 300 && response.status_code < 400) {
        const string* location = find_header(response, "Location");
        if (location != nullptr) response.location = *location;
    }
    return true;
}

// 串流接收 HTTP response：先收完 header 並交給 header_check 過濾，再邊收 body 邊寫入 output（避免大檔吃記憶體）。
// 支援三種 body 傳輸方式：Transfer-Encoding: chunked、固定 Content-Length、以及無長度直到連線關閉。
bool receive_http_response_to_stream(int socket_fd, HttpResponse& response,
                                     ostream& output, string& error_message,
                                     ProgressCallback progress,
                                     HeaderCallback header_check,
                                     const size_t* max_body_bytes,
                                     bool* exceeded_max_bytes) {
    if (exceeded_max_bytes != nullptr) *exceeded_max_bytes = false;
    response = HttpResponse{};
    error_message.clear();
    if (socket_fd < 0) {
        error_message = "socket 無效。";
        return false;
    }

    // 階段 1：累積資料直到讀到 header 與 body 的分隔標記 "\r\n\r\n"。
    string pending;
    char buffer[8192];
    string::size_type header_end = string::npos;
    while ((header_end = pending.find("\r\n\r\n")) == string::npos) {
        const ssize_t count = recv_with_stop(socket_fd, buffer, sizeof(buffer));
        if (count < 0) {
            error_message = recv_failure("HTTP header");
            return false;
        }
        if (count == 0) {
            error_message = "HTTP response 缺少 header 結束標記。";
            return false;
        }
        pending.append(buffer, static_cast<size_t>(count));
    }

    // 階段 2：解析 status line 與每一行 "Key: Value" header。
    const string header_block = pending.substr(0, header_end);
    response.raw_data = pending.substr(0, header_end + 4);
    response.body_start = header_end + 4;
    const string::size_type first_line_end = header_block.find("\r\n");
    if (first_line_end == string::npos) {
        error_message = "HTTP response 缺少 status line。";
        return false;
    }
    response.status_line = header_block.substr(0, first_line_end);
    if (!parse_status_line(response.status_line, response, error_message)) return false;

    string::size_type line_start = first_line_end + 2;
    while (line_start < header_block.size()) {
        const string::size_type line_end = header_block.find("\r\n", line_start);
        const string::size_type end = line_end == string::npos ? header_block.size() : line_end;
        const string line = header_block.substr(line_start, end - line_start);
        const string::size_type colon = line.find(':');
        if (colon == string::npos || colon == 0) {
            error_message = "HTTP header 格式無效。";
            return false;
        }
        response.headers.emplace_back(line.substr(0, colon),
                                     trim_header_value(line.substr(colon + 1)));
        if (line_end == string::npos) break;
        line_start = line_end + 2;
    }

    // 階段 3：若為 3xx 取出 Location；若為 2xx 則先執行 header_check（檔案類型／大小預判），不符即早中止。
    if (response.status_code >= 300 && response.status_code < 400) {
        const string* location = find_header(response, "Location");
        if (location != nullptr) response.location = *location;
    }
    if (response.status_code >= 200 && response.status_code < 300 &&
        header_check && !header_check(response)) {
        error_message = "不符合下載篩選條件。";
        return false;
    }

    // 階段 4：依 header 選擇對應的串流寫檔方式，pending 中 "\r\n\r\n" 之後的位元組即為已預讀的 body 開頭。
    const string* transfer_encoding = find_header(response, "Transfer-Encoding");
    const string* content_length = find_header(response, "Content-Length");
    size_t total_length = 0;
    if (content_length != nullptr) {
        try { total_length = stoull(trim_header_value(*content_length)); }
        catch (...) { error_message = "Content-Length 格式無效。"; return false; }
    }
    size_t written_total = 0;
    if (progress) progress(0, total_length);
    string body_data = pending.substr(header_end + 4);
    bool size_exceeded = false;
    // 若無 Content-Length 且設了 --max-size，寫入前檢查是否超限，避免大串流塞滿磁碟。
    auto check_size_limit = [&](size_t incoming) {
        if (max_body_bytes != nullptr && *max_body_bytes > 0 &&
            (incoming > *max_body_bytes || written_total > *max_body_bytes - incoming)) {
            size_exceeded = true;
            if (exceeded_max_bytes != nullptr) *exceeded_max_bytes = true;
            error_message = "檔案大小超過上限。";
            return false;
        }
        return true;
    };
    auto write_data = [&](const char* data, size_t size) {
        if (!check_size_limit(size)) return false;
        output.write(data, static_cast<streamsize>(size));
        if (output) {
            written_total += size;
            if (progress) progress(written_total, total_length);
        }
        return static_cast<bool>(output);
    };
    if (transfer_encoding != nullptr && lowercase(*transfer_encoding).find("chunked") != string::npos) {
        // 模式 A：Transfer-Encoding: chunked 串流解碼（逐塊解析十六進位長度並直接寫檔，定期清除已消費緩衝區）。
        string encoded = body_data;
        size_t position = 0;
        while (true) {
            while (encoded.find("\r\n", position) == string::npos) {
                const ssize_t count = recv_with_stop(socket_fd, buffer, sizeof(buffer));
                if (count < 0) { error_message = recv_failure("chunked body"); return false; }
                if (count == 0) { error_message = "chunked body 中途斷線。"; return false; }
                encoded.append(buffer, static_cast<size_t>(count));
            }
            const size_t line_end = encoded.find("\r\n", position);
            string size_text = encoded.substr(position, line_end - position);
            const size_t extension = size_text.find(';');
            if (extension != string::npos) size_text.erase(extension);
            size_text = trim_header_value(size_text);
            size_t chunk_size = 0;
            try { chunk_size = stoul(size_text, nullptr, 16); }
            catch (...) { error_message = "chunk size 無效。"; return false; }
            if (!check_size_limit(chunk_size)) return false;
            position = line_end + 2;
            while (encoded.size() < position + chunk_size + 2) {
                const ssize_t count = recv_with_stop(socket_fd, buffer, sizeof(buffer));
                if (count < 0) { error_message = recv_failure("chunked body"); return false; }
                if (count == 0) { error_message = "chunked body 中途斷線。"; return false; }
                encoded.append(buffer, static_cast<size_t>(count));
            }
            if (!write_data(encoded.data() + position, chunk_size) ||
                encoded.compare(position + chunk_size, 2, "\r\n") != 0) {
                if (!size_exceeded) error_message = "寫入 chunked body 失敗或格式無效。";
                return false;
            }
            position += chunk_size + 2;
            if (chunk_size == 0) break;  // 0 長度 chunk 代表 chunked body 正常結束
            if (position > 65536) { encoded.erase(0, position); position = 0; }
        }
    } else if (content_length != nullptr) {
        // 模式 B：已知 Content-Length，精確讀滿指定位元組；若提前收到 EOF 視為中途斷線。
        size_t length = 0;
        try { length = stoull(trim_header_value(*content_length)); }
        catch (...) { error_message = "Content-Length 格式無效。"; return false; }
        size_t written = min(length, body_data.size());
        if (!write_data(body_data.data(), written)) {
            if (!size_exceeded) error_message = "寫入 body 失敗。";
            return false;
        }
        while (written < length) {
            const ssize_t count = recv_with_stop(socket_fd, buffer, min(sizeof(buffer), length - written));
            if (count < 0) { error_message = recv_failure("response body"); return false; }
            if (count == 0) { error_message = "response body 中途斷線，短於 Content-Length。"; return false; }
            if (!write_data(buffer, static_cast<size_t>(count))) {
                if (!size_exceeded) error_message = "寫入 body 失敗。";
                return false;
            }
            written += static_cast<size_t>(count);
        }
    } else {
        // 模式 C：無 Content-Length 且非 chunked，因請求帶 Connection: close，持續讀到伺服器關閉連線為止。
        if (!write_data(body_data.data(), body_data.size())) {
            if (!size_exceeded) error_message = "寫入 body 失敗。";
            return false;
        }
        while (true) {
            const ssize_t count = recv_with_stop(socket_fd, buffer, sizeof(buffer));
            if (count < 0) {
                error_message = recv_failure("response body");
                return false;
            }
            if (count == 0) break;
            if (!write_data(buffer, static_cast<size_t>(count))) {
                if (!size_exceeded) error_message = "寫入 body 失敗。";
                return false;
            }
        }
    }
    if (response.status_code >= 300 && response.status_code < 400) {
        const string* location = find_header(response, "Location");
        if (location != nullptr) response.location = *location;
    }
    return true;
}
