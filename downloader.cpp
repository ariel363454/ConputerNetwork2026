#include "downloader.h"

#include <cctype>

using namespace std;
namespace fs = std::filesystem;

namespace {

string safe_component(const string& component) {
    string safe;
    for (unsigned char character : component) {
        const bool control = character < 32;
        const bool illegal = character == '<' || character == '>' ||
                             character == ':' || character == '"' ||
                             character == '/' || character == '\\' ||
                             character == '|' || character == '?' ||
                             character == '*';
        safe += (control || illegal) ? '_' : static_cast<char>(character);
    }
    while (!safe.empty() && (safe.back() == '.' || safe.back() == ' ')) {
        safe.back() = '_';
    }
    return safe.empty() ? "_" : safe;
}

}

bool url_to_local_path(const Url& url, const fs::path& output_directory,
                       fs::path& local_path, string& error_message) {
    error_message.clear();
    if (output_directory.empty()) {
        error_message = "輸出目錄不可為空。";
        return false;
    }

    string url_path = url.path.empty() ? "/" : url.path;
    const string::size_type query = url_path.find('?');
    if (query != string::npos) url_path.erase(query);
    const bool directory_url = url_path.empty() || url_path.back() == '/';

    fs::path result = output_directory;
    size_t start = 0;
    while (start < url_path.size()) {
        while (start < url_path.size() && url_path[start] == '/') ++start;
        if (start == url_path.size()) break;
        const size_t end = url_path.find('/', start);
        const string component = url_path.substr(
            start, end == string::npos ? string::npos : end - start);
        if (component != "." && component != ".." && !component.empty()) {
            result /= safe_component(component);
        }
        if (end == string::npos) break;
        start = end + 1;
    }

    if (directory_url || result == output_directory) {
        result /= "index.htm";
    }
    local_path = result;
    return true;
}
