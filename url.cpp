#include "url.h"

#include <cctype>
#include <vector>

using namespace std;

// 解析 http://host[:port][/path] 字串為 Url 結構，拒絕非 http、空 host、含空白與非法 port。
bool parse_url(const string& text, Url& result, string& error_message) {
    result = Url{};
    error_message.clear();

    // 1. 檢查並擷取 scheme（依題目規定只支援純 http）。
    const string scheme_separator = "://";
    const string::size_type separator = text.find(scheme_separator);
    if (separator == string::npos || separator == 0) {
        error_message = "缺少有效的 scheme。";
        return false;
    }

    result.scheme = text.substr(0, separator);
    if (result.scheme != "http") {
        error_message = "目前只接受 http scheme。";
        return false;
    }

    // 2. 切出 authority（host[:port]），並檢查整個 URL 不得含空白字元。
    const string::size_type authority_start = separator + scheme_separator.size();
    if (authority_start >= text.size()) {
        error_message = "缺少 host。";
        return false;
    }

    const string::size_type path_start = text.find_first_of("/?#", authority_start);
    const string authority = text.substr(
        authority_start,
        path_start == string::npos ? string::npos : path_start - authority_start);
    if (authority.empty()) {
        error_message = "缺少 host。";
        return false;
    }

    for (unsigned char character : text) {
        if (isspace(character)) {
            error_message = "URL 不可包含空白字元。";
            return false;
        }
    }

    // 3. 若 authority 含 ':' 則解析 port（1~65535），否則維持預設 port 80。
    const string::size_type port_separator = authority.rfind(':');
    if (port_separator != string::npos) {
        result.host = authority.substr(0, port_separator);
        const string port_text = authority.substr(port_separator + 1);
        if (result.host.empty() || port_text.empty()) {
            error_message = "port 格式無效。";
            return false;
        }
        for (unsigned char character : port_text) {
            if (!isdigit(character)) {
                error_message = "port 必須是數字。";
                return false;
            }
        }
        try {
            const unsigned long port = stoul(port_text);
            if (port == 0 || port > 65535) {
                error_message = "port 必須介於 1 到 65535。";
                return false;
            }
            result.port = static_cast<int>(port);
        } catch (...) {
            error_message = "port 數值無效。";
            return false;
        }
    } else {
        result.host = authority;
    }

    if (result.host.empty() || result.host.find(':') != string::npos) {
        error_message = "host 格式無效。";
        return false;
    }

    // 4. 擷取 path（保留 query string，但去除錨點 #fragment）。
    if (path_start != string::npos && text[path_start] != '#') {
        const string::size_type fragment_start = text.find('#', path_start);
        result.path = text.substr(
            path_start,
            fragment_start == string::npos ? string::npos : fragment_start - path_start);
        if (result.path.empty() || result.path[0] != '/') {
            result.path = "/" + result.path;
        }
    }

    return true;
}

// 判斷字串是否為合法的 HTTP URL。
bool is_http_url(const string& text) {
    Url unused;
    string error_message;
    return parse_url(text, unused, error_message);
}

// 不分大小寫比較兩個 URL 的 host 與 port 是否相同（同 host 不同 port 也視為外部網站）。
bool is_same_host(const Url& first, const Url& second) {
    if (first.port != second.port) return false;
    if (first.host.size() != second.host.size()) return false;
    for (size_t index = 0; index < first.host.size(); ++index) {
        const char left = first.host[index];
        const char right = second.host[index];
        const char left_lower = left >= 'A' && left <= 'Z' ? left - 'A' + 'a' : left;
        const char right_lower = right >= 'A' && right <= 'Z' ? right - 'A' + 'a' : right;
        if (left_lower != right_lower) return false;
    }
    return true;
}


namespace {

// 正規化 URL 路徑：折疊多餘斜線與 "."，並將 ".." 往上層目錄回退。
std::string normalize_path(const std::string& input) {
    const bool absolute = !input.empty() && input[0] == '/';
    const bool trailing_slash = input.size() > 1 && input.back() == '/';
    std::vector<std::string> parts;
    std::string current;

    auto add_part = [&]() {
        if (current.empty() || current == ".") {
            current.clear();
            return;
        }
        if (current == "..") {
            if (!parts.empty() && parts.back() != "..") {
                parts.pop_back();
            } else if (!absolute) {
                parts.push_back(current);
            }
        } else {
            parts.push_back(current);
        }
        current.clear();
    };

    for (char character : input) {
        if (character == '/') {
            add_part();
        } else {
            current += character;
        }
    }
    add_part();

    std::string result = absolute ? "/" : "";
    for (size_t index = 0; index < parts.size(); ++index) {
        if (index > 0) result += '/';
        result += parts[index];
    }
    if (result.empty()) result = absolute ? "/" : ".";
    if (trailing_slash && result.back() != '/') result += '/';
    return result;
}

}

// 依目前頁面 URL（base）將相對連結（如 ./a.htm、../img/b.jpg、/x、//host/y）轉為完整 URL。
bool resolve_url(const Url& base, const string& reference, Url& result,
                string& error_message) {
    error_message.clear();
    if (reference.empty()) {
        error_message = "相對 URL 不可為空。";
        return false;
    }

    // protocol-relative URL（例如 //other.example/y）：沿用 base 的 scheme。
    if (reference.compare(0, 2, "//") == 0) {
        return parse_url(base.scheme + ":" + reference, result, error_message);
    }

    // 絕對 URL（含 scheme）：直接交給 parse_url 驗證（非 http 會被拒）。
    if (reference.compare(0, 7, "http://") == 0 ||
        reference.compare(0, 8, "https://") == 0) {
        return parse_url(reference, result, error_message);
    }

    // 相對路徑：去掉 #fragment 後，依是否以 '/' 開頭決定相對於站台根目錄或目前目錄。
    string reference_path = reference;
    const string::size_type fragment = reference_path.find('#');
    if (fragment != string::npos) reference_path.erase(fragment);
    if (reference_path.empty()) {
        error_message = "相對 URL 缺少 path。";
        return false;
    }

    string combined_path;
    if (reference_path[0] == '/') {
        combined_path = reference_path;
    } else {
        const string::size_type slash = base.path.rfind('/');
        const string base_directory = slash == string::npos ? "/" : base.path.substr(0, slash + 1);
        combined_path = base_directory + reference_path;
    }

    result = base;
    result.path = normalize_path(combined_path);
    return true;
}
