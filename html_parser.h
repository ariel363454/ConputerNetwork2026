#ifndef HTML_PARSER_H
#define HTML_PARSER_H

#include <string>
#include <filesystem>
#include "url.h"
#include <vector>

// 從 HTML 標籤擷取 href 與 src 屬性值，保留出現順序。
void extract_html_links(const std::string& html,
                        std::vector<std::string>& links);

bool rewrite_html_links(const std::string& html, const Url& current_url,
                        const std::filesystem::path& current_local_path,
                        const std::filesystem::path& output_directory,
                        bool allow_external, std::string& rewritten,
                        std::string& error_message,
                        const Url* start_url = nullptr,
                        bool only_existing = false);

#endif
