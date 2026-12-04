#ifndef HTTP_H
#define HTTP_H

#include "url.h"
#include <cstddef>
#include <functional>
#include <ostream>
#include <string>
#include <utility>
#include <vector>

// 儲存解析後的 HTTP 回應（status line、headers、重導向 Location 與 body 資訊）。
struct HttpResponse {
    std::string status_line;
    std::string version;
    int status_code = 0;
    std::string reason_phrase;
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;
    std::string location;
    std::string raw_data;
    std::size_t body_start = 0;
};

// 下載進度回呼：(已接收位元組數, Content-Length 總長度；未知時為 0)。
using ProgressCallback = std::function<void(std::size_t, std::size_t)>;
// 在解析完 HTTP header、尚未讀取 body 前呼叫；回傳 false 會立即中止接收（供過濾功能使用）。
using HeaderCallback = std::function<bool(const HttpResponse&)>;

// 建立 TCP 連線並送出一個 HTTP/1.1 GET request。
// 成功時回傳已送出 request 的 socket；呼叫端必須用 close_http_socket() 關閉。
int send_get_request(const Url& url, std::string& error_message);

// 讀取 Connection: close 的完整 response，並解析 status line、headers 與 body 起點。
bool receive_http_response(int socket_fd, HttpResponse& response,
                           std::string& error_message);

// 串流接收 HTTP response 至輸出串流（支援 chunked、Content-Length 與無長度串流，並可依上限提早中止）。
bool receive_http_response_to_stream(int socket_fd, HttpResponse& response,
                                     std::ostream& output,
                                     std::string& error_message,
                                     ProgressCallback progress = {},
                                     HeaderCallback header_check = {},
                                     const std::size_t* max_body_bytes = nullptr,
                                     bool* exceeded_max_bytes = nullptr);

// 安全關閉 HTTP socket 描述符。
void close_http_socket(int socket_fd);

#endif
