#include "url.h"

#include <cctype>

bool is_http_url(const std::string& url) {
    constexpr const char* scheme = "http://";

    if (url.compare(0, 7, scheme) != 0 || url.size() <= 7) {
        return false;
    }

    // URL 不接受空白字元；本階段不處理編碼或 HTTPS。
    for (unsigned char character : url) {
        if (std::isspace(character)) {
            return false;
        }
    }

    // 必須有主機名稱；路徑、查詢字串與片段可以留給後續 HTTP 模組處理。
    const std::string authority_and_path = url.substr(7);
    const std::string::size_type end_of_authority =
        authority_and_path.find_first_of("/?#");
    const std::string authority = authority_and_path.substr(0, end_of_authority);
    return !authority.empty();
}
