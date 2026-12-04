#include "html_parser.h"

#include <regex>

using namespace std;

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

namespace {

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

bool rewrite_html_links(const string& html, const Url& current_url,
                        const filesystem::path& current_local_path,
                        const filesystem::path& output_directory,
                        bool allow_external, string& rewritten,
                        string& error_message) {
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
                if (resolve_error.empty() && (allow_external || is_same_host(target, current_url))) {
                    filesystem::path target_path;
                    if (url_to_local_path(target, output_directory, target_path, resolve_error)) {
                        error_code path_error;
                        filesystem::path relative = filesystem::relative(
                            target_path, current_local_path.parent_path(), path_error);
                        if (!path_error) {
                            replacement = relative.generic_string();
                        }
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
