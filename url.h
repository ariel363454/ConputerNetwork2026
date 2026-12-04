#ifndef URL_H
#define URL_H

#include <string>

struct Url {
    std::string scheme;
    std::string host;
    int port = 80;
    std::string path = "/";
};

bool parse_url(const std::string& text, Url& result, std::string& error_message);
bool is_http_url(const std::string& text);
bool is_same_host(const Url& first, const Url& second);
bool resolve_url(const Url& base, const std::string& reference, Url& result,
                std::string& error_message);

#endif
