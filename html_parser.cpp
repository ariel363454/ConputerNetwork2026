#include "html_parser.h"

#include <regex>

using namespace std;

// 擷取 HTML 標籤內所有 href 與 src 屬性值（支援雙引號、單引號與無引號，不分大小寫）。
void extract_html_links(const string& html, vector<string>& links) {
    // 先逐段處理 <...>，避免把純文字中的 href= 誤認成屬性。
    const regex tag_pattern(R"(<[^>]*>)", regex::ECMAScript);
    const regex attribute_pattern(
        R"REGEX((?:^|\s)(href|src)\s*=\s*(?:"([^"]*)"|'([^']*)'|([^\s>]+)))REGEX",
        regex::ECMAScript | regex::icase);

    for (sregex_iterator tag_it(html.begin(), html.end(), tag_pattern), end;
         tag_it != end; ++tag_it) {
        const string tag = tag_it->str();
        for (sregex_iterator attribute_it(tag.begin(), tag.end(), attribute_pattern),
             attribute_end;
             attribute_it != attribute_end; ++attribute_it) {
            const smatch& match = *attribute_it;
            if (match[2].matched) {
                links.push_back(match[2].str());
            } else if (match[3].matched) {
                links.push_back(match[3].str());
            } else {
                links.push_back(match[4].str());
            }
        }
    }
}

#include "downloader.h"
#include "state.h"

namespace {

// 判斷是否為非 HTTP 資源的特殊連結（錨點、data URI、javascript、mailto、tel），改寫時原樣保留。
bool ignored_reference(const std::string& reference) {
    if (reference.empty() || reference[0] == '#') return true;
    const std::string lower = [&]() {
        std::string value = reference;
        for (char& c : value) if (c >= 'A' && c <= 'Z') c = c - 'A' + 'a';
        return value;
    }();
    return lower.compare(0, 5, "data:") == 0 ||
           lower.compare(0, 11, "javascript:") == 0 ||
           lower.compare(0, 7, "mailto:") == 0 ||
           lower.compare(0, 4, "tel:") == 0;
}

}

// 將 HTML 內的 href / src 改寫為離線可開啟的本機相對路徑；不允許外部網站時，外部連結維持原 URL。
// 若 only_existing 為 true，只有本機目標檔實際存在（下載成功）時才改寫，失敗或未下載的連結保留原始網址。
bool rewrite_html_links(const string& html, const Url& current_url,
                        const filesystem::path& current_local_path,
                        const filesystem::path& output_directory,
                        bool allow_external, string& rewritten,
                        string& error_message,
                        const Url* start_url,
                        bool only_existing) {
    rewritten.clear();
    error_message.clear();
    const regex tag_pattern(R"(<[^>]*>)", regex::ECMAScript);
    const regex attribute_pattern(
        R"REGEX((?:^|\s)(href|src)\s*=\s*(?:"([^"]*)"|'([^']*)'|([^\s>]+)))REGEX",
        regex::ECMAScript | regex::icase);
    size_t last_tag = 0;

    for (sregex_iterator tag_it(html.begin(), html.end(), tag_pattern), end;
         tag_it != end; ++tag_it) {
        const size_t tag_position = static_cast<size_t>(tag_it->position());
        const string tag = tag_it->str();
        rewritten.append(html, last_tag, tag_position - last_tag);
        string replaced_tag;
        size_t last_attribute = 0;
        for (sregex_iterator attribute_it(tag.begin(), tag.end(), attribute_pattern),
             attribute_end; attribute_it != attribute_end; ++attribute_it) {
            const smatch& match = *attribute_it;
            const string reference = match[2].matched ? match[2].str() :
                                     match[3].matched ? match[3].str() : match[4].str();
            const size_t value_start = static_cast<size_t>(match.position(
                match[2].matched ? 2 : match[3].matched ? 3 : 4));
            const size_t value_length = static_cast<size_t>(match.length(
                match[2].matched ? 2 : match[3].matched ? 3 : 4));
            replaced_tag.append(tag, last_attribute, value_start - last_attribute);
            string replacement = reference;
            if (!ignored_reference(reference)) {
                Url target;
                string resolve_error;
                if (reference.compare(0, 7, "http://") == 0) {
                    parse_url(reference, target, resolve_error);
                } else if (reference.compare(0, 2, "//") == 0 || reference[0] != '#') {
                    resolve_url(current_url, reference, target, resolve_error);
                }
                const Url& base_host_url = start_url != nullptr ? *start_url : current_url;
                if (resolve_error.empty()) {
                    if (allow_external || is_same_host(target, base_host_url)) {
                        filesystem::path target_path;
                        if (url_to_local_path(target, output_directory, target_path, resolve_error, start_url)) {
                            error_code exists_error;
                            if (!only_existing ||
                                (filesystem::is_regular_file(target_path, exists_error) && !exists_error)) {
                                const filesystem::path from_dir = current_local_path.parent_path().lexically_normal();
                                const filesystem::path relative =
                                    target_path.lexically_normal().lexically_relative(from_dir);
                                if (!relative.empty()) {
                                    replacement = relative.generic_string();
                                }
                            } else {
                                // 目標檔案下載失敗或未下載：以完整原始網址取代，避免離線點擊顯示找不到本機檔案。
                                replacement = url_to_string(target);
                            }
                        }
                    } else if (only_existing) {
                        // 外部連結未允許下載時，統一以完整原始網址保留（包含 //host 形式）。
                        replacement = url_to_string(target);
                    }
                }
            }
            replaced_tag += replacement;
            last_attribute = value_start + value_length;
        }
        replaced_tag.append(tag, last_attribute, string::npos);
        rewritten += replaced_tag;
        last_tag = tag_position + tag.size();
    }
    rewritten.append(html, last_tag, string::npos);
    return true;
}
