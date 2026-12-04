#include "state.h"

namespace {

std::string lowercase(const std::string& text) {
    std::string result = text;
    for (char& character : result) {
        if (character >= 'A' && character <= 'Z') {
            character = static_cast<char>(character - 'A' + 'a');
        }
    }
    return result;
}

}

std::string DownloadQueue::url_key(const Url& url) {
    return lowercase(url.scheme) + "://" + lowercase(url.host) + ":" +
           std::to_string(url.port) + url.path;
}

bool DownloadQueue::add_start_url(const Url& url) {
    if (!scheduled_urls_.insert(url_key(url)).second) {
        return false;
    }
    tasks_.push_back({url, 0});
    return true;
}

bool DownloadQueue::add_link(const Url& url, std::size_t depth,
                             std::size_t max_depth) {
    // depth 0 代表只下載起始頁，不加入任何下一層連結。
    if (depth >= max_depth) {
        return false;
    }
    if (!scheduled_urls_.insert(url_key(url)).second) {
        return false;
    }
    tasks_.push_back({url, depth + 1});
    return true;
}

bool DownloadQueue::add_link(const Url& url, const Url& start_url,
                             std::size_t depth, std::size_t max_depth,
                             bool allow_external) {
    if (!allow_external && !is_same_host(url, start_url)) {
        return false;
    }
    return add_link(url, depth, max_depth);
}

bool DownloadQueue::empty() const {
    return tasks_.empty();
}

DownloadTask DownloadQueue::pop() {
    DownloadTask task = tasks_.front();
    tasks_.pop_front();
    return task;
}

std::size_t DownloadQueue::size() const {
    return tasks_.size();
}
