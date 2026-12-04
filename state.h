#ifndef STATE_H
#define STATE_H

#include "url.h"
#include <cstddef>
#include <deque>
#include <string>
#include <unordered_set>

struct DownloadTask {
    Url url;
    std::size_t depth = 0;
};

class DownloadQueue {
public:
    bool add_start_url(const Url& url);
    bool add_link(const Url& url, std::size_t depth, std::size_t max_depth);
    bool add_link(const Url& url, const Url& start_url, std::size_t depth,
                  std::size_t max_depth, bool allow_external);
    bool empty() const;
    DownloadTask pop();
    std::size_t size() const;

private:
    static std::string url_key(const Url& url);
    std::deque<DownloadTask> tasks_;
    std::unordered_set<std::string> scheduled_urls_;
};

#endif
