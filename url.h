#ifndef URL_H
#define URL_H

#include <string>

// URL 模組：解析 HTTP URL、判斷同站（host + port）及相對路徑轉絕對路徑。
struct Url {
    std::string scheme;
    std::string host;
    int port = 80;
    std::string path = "/";
};

// 解析 http://host[:port][/path] 字串；失敗時填入 error_message 並回傳 false。
bool parse_url(const std::string& text, Url& result, std::string& error_message);
// 檢查字串是否為合法的 HTTP URL。
bool is_http_url(const std::string& text);
// 比較兩個 URL 的 host（不分大小寫）與 port 是否相同。
bool is_same_host(const Url& first, const Url& second);
// 依據 base URL 將相對連結（./、../、/、//host）轉成完整絕對 URL。
bool resolve_url(const Url& base, const std::string& reference, Url& result,
                std::string& error_message);

#endif
