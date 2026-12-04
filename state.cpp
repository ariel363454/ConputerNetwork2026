#include "state.h"

#include <fstream>

namespace {

// 將字串轉為全小寫（供 URL 去重鍵與設定欄位正規化使用）。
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

// 產生正規化 URL 去重鍵（小寫 scheme://host:port + path），避免大小寫差異造成重複抓取。
std::string DownloadQueue::url_key(const Url& url) {
    return lowercase(url.scheme) + "://" + lowercase(url.host) + ":" +
           std::to_string(url.port) + url.path;
}

// 加入起始頁（深度 0），若已存在去重集合則略過。
bool DownloadQueue::add_start_url(const Url& url) {
    if (!scheduled_urls_.insert(url_key(url)).second) {
        return false;
    }
    tasks_.push_back({url, 0});
    return true;
}

// 加入下一層子連結（depth + 1）；超過最大深度或重複 URL 時拒絕加入。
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

// 依外部網站開關檢查 host，通過後才加入下一層佇列。
bool DownloadQueue::add_link(const Url& url, const Url& start_url,
                             std::size_t depth, std::size_t max_depth,
                             bool allow_external) {
    if (!allow_external && !is_same_host(url, start_url)) {
        return false;
    }
    return add_link(url, depth, max_depth);
}

// 回傳待下載佇列是否為空。
bool DownloadQueue::empty() const {
    return tasks_.empty();
}

// 依 FIFO 順序（廣度優先）取出下一個待下載工作。
DownloadTask DownloadQueue::pop() {
    DownloadTask task = tasks_.front();
    tasks_.pop_front();
    return task;
}

// 回傳目前佇列中等待下載的工作數。
std::size_t DownloadQueue::size() const {
    return tasks_.size();
}

// 複製回傳所有尚未開始的工作清單（停止寫入進度檔用）。
std::vector<DownloadTask> DownloadQueue::pending_tasks() const {
    return std::vector<DownloadTask>(tasks_.begin(), tasks_.end());
}

// 續傳還原用：直接以原深度將未完成工作放回佇列並加入去重集合。
bool DownloadQueue::add_task(const DownloadTask& task) {
    if (!scheduled_urls_.insert(url_key(task.url)).second) {
        return false;
    }
    tasks_.push_back(task);
    return true;
}

// 續傳還原用：標記已完成或已略過的 URL，避免重複抓取。
void DownloadQueue::mark_done(const Url& url) {
    scheduled_urls_.insert(url_key(url));
}

// 將 Url 序列化為單行字串（預設 port 80 省略，空白字元轉百分比編碼以維持 tab 分隔格式）。
std::string url_to_string(const Url& url) {
    std::string text = url.scheme + "://" + url.host;
    if (url.port != 80) text += ":" + std::to_string(url.port);
    // 進度檔以 tab / 換行分隔欄位，路徑中的空白字元改用百分比編碼，避免破壞格式。
    for (char character : url.path.empty() ? std::string("/") : url.path) {
        if (character == ' ') text += "%20";
        else if (character == '\t') text += "%09";
        else if (character == '\r') text += "%0D";
        else if (character == '\n') text += "%0A";
        else text += character;
    }
    return text;
}

// 回傳指定輸出目錄下的進度檔路徑（.downloader_progress）。
std::filesystem::path progress_file_path(const std::filesystem::path& output_directory) {
    return output_directory / ".downloader_progress";
}

// 原子寫入進度檔：先寫入 .downloader_progress.tmp，確認完整寫出後再 rename 覆蓋正式進度檔。
bool save_progress(const std::filesystem::path& output_directory,
                   const ProgressData& progress, std::string& error_message) {
    const std::filesystem::path final_path = progress_file_path(output_directory);
    const std::filesystem::path temporary_path = final_path.string() + ".tmp";

    std::ofstream output(temporary_path, std::ios::binary | std::ios::trunc);
    if (!output) {
        error_message = "無法建立進度檔: " + temporary_path.string();
        return false;
    }
    output << "DOWNLOADER_PROGRESS 1\n"
           << "start\t" << url_to_string(progress.start_url) << "\n"
           << "max_depth\t" << progress.max_depth << "\n"
           << "allow_external\t" << (progress.allow_external ? 1 : 0) << "\n";
    if (!progress.allowed_types.empty()) {
        output << "types\t";
        for (std::size_t i = 0; i < progress.allowed_types.size(); ++i) {
            if (i > 0) output << ',';
            output << progress.allowed_types[i];
        }
        output << "\n";
    }
    if (progress.min_size > 0) {
        output << "min_size\t" << progress.min_size << "\n";
    }
    if (progress.max_size > 0) {
        output << "max_size\t" << progress.max_size << "\n";
    }
    for (const ProgressEntry& entry : progress.done) {
        output << "done\t" << entry.depth << "\t" << url_to_string(entry.url)
               << "\t" << entry.local_path << "\n";
    }
    for (const ProgressEntry& entry : progress.visited) {
        output << "visited\t" << entry.depth << "\t" << url_to_string(entry.url) << "\n";
    }
    for (const ProgressEntry& entry : progress.failed) {
        output << "failed\t" << entry.depth << "\t" << url_to_string(entry.url) << "\n";
    }
    for (const ProgressEntry& entry : progress.pending) {
        output << "pending\t" << entry.depth << "\t" << url_to_string(entry.url) << "\n";
    }
    output << "end\n";
    output.close();
    if (!output) {
        error_message = "寫入進度檔失敗: " + temporary_path.string();
        std::error_code ignored;
        std::filesystem::remove(temporary_path, ignored);
        return false;
    }

    // rename 是原子操作：讀到的進度檔不是舊版就是完整的新版。
    std::error_code file_error;
    std::filesystem::rename(temporary_path, final_path, file_error);
    if (file_error) {
        error_message = "無法儲存進度檔: " + file_error.message();
        std::error_code ignored;
        std::filesystem::remove(temporary_path, ignored);
        return false;
    }
    return true;
}

// 刪除進度檔與可能殘留的進度暫存檔（全部下載完成或重新下載時呼叫）。
void remove_progress(const std::filesystem::path& output_directory) {
    const std::filesystem::path final_path = progress_file_path(output_directory);
    std::error_code ignored;
    std::filesystem::remove(final_path, ignored);
    std::filesystem::remove(final_path.string() + ".tmp", ignored);
}

namespace {

// 以 tab 切割一行文字。
std::vector<std::string> split_tabs(const std::string& line) {
    std::vector<std::string> fields;
    std::string::size_type start = 0;
    while (true) {
        const std::string::size_type tab = line.find('\t', start);
        fields.push_back(line.substr(start, tab == std::string::npos ? std::string::npos
                                                                     : tab - start));
        if (tab == std::string::npos) return fields;
        start = tab + 1;
    }
}

// 解析非負整數；整個字串都必須是數字。
bool parse_size(const std::string& text, std::size_t& value) {
    if (text.empty() || text.size() > 18) return false;
    value = 0;
    for (char character : text) {
        if (character < '0' || character > '9') return false;
        value = value * 10 + static_cast<std::size_t>(character - '0');
    }
    return true;
}

// 檢查本機路徑是安全的相對路徑（不可為絕對路徑、不可含 . / ..、不可指向內部暫存/進度檔），
// 避免進度檔損毀或遭竄改時刪到輸出目錄以外或程式內部檔案。
bool is_safe_relative_path(const std::string& text) {
    if (text.empty()) return false;
    for (unsigned char character : text) {
        if (character < 32) return false;
    }
    const std::filesystem::path path(text);
    if (path.is_absolute() || path.has_root_name() || path.has_root_directory()) return false;
    if (path.filename().empty()) return false;
    for (const auto& part : path) {
        if (part == "." || part == "..") return false;
    }
    const std::string filename = path.filename().string();
    if (filename == ".downloader_progress" ||
        filename == ".downloader_progress.tmp" ||
        filename == ".downloader_response.tmp" ||
        (filename.compare(0, 21, ".downloader_response.") == 0 &&
         filename.size() > 4 &&
         filename.compare(filename.size() - 4, 4, ".tmp") == 0)) {
        return false;
    }
    return true;
}

}

// 讀取並嚴格驗證進度檔：檢查檔頭版本、二進位亂碼、重複欄位、路徑安全性與 end 結尾標記。
bool load_progress(const std::filesystem::path& output_directory,
                   ProgressData& progress, std::string& error_message) {
    progress = ProgressData{};
    const std::filesystem::path path = progress_file_path(output_directory);
    std::error_code file_error;
    if (!std::filesystem::is_regular_file(path, file_error) || file_error) {
        error_message = "進度檔不存在或不是一般檔案。";
        return false;
    }

    std::ifstream input(path, std::ios::binary);
    if (!input) {
        error_message = "無法開啟進度檔。";
        return false;
    }

    std::string line;
    if (!std::getline(input, line) || line.find('\0') != std::string::npos ||
        line != "DOWNLOADER_PROGRESS 1") {
        error_message = "檔頭或版本不符。";
        return false;
    }

    bool has_start = false, has_depth = false, has_external = false,
         has_types = false, has_min_size = false, has_max_size = false, has_end = false;
    std::size_t line_number = 1;
    while (std::getline(input, line)) {
        ++line_number;
        const std::string where = "第 " + std::to_string(line_number) + " 行";
        if (line.find('\0') != std::string::npos) {
            error_message = where + "：包含無效二進位字元。";
            return false;
        }
        if (has_end) {
            error_message = where + "：end 標記之後還有資料。";
            return false;
        }
        const std::vector<std::string> fields = split_tabs(line);
        const std::string& key = fields[0];
        std::string url_error;

        if (key == "end" && fields.size() == 1) {
            has_end = true;
        } else if (key == "start" && fields.size() == 2) {
            if (has_start) {
                error_message = where + "：重複的 start 欄位。";
                return false;
            }
            if (!parse_url(fields[1], progress.start_url, url_error)) {
                error_message = where + "：起始 URL 無效。";
                return false;
            }
            has_start = true;
        } else if (key == "max_depth" && fields.size() == 2) {
            if (has_depth) {
                error_message = where + "：重複的 max_depth 欄位。";
                return false;
            }
            if (!parse_size(fields[1], progress.max_depth)) {
                error_message = where + "：max_depth 無效。";
                return false;
            }
            has_depth = true;
        } else if (key == "allow_external" && fields.size() == 2 &&
                   (fields[1] == "0" || fields[1] == "1")) {
            if (has_external) {
                error_message = where + "：重複的 allow_external 欄位。";
                return false;
            }
            progress.allow_external = fields[1] == "1";
            has_external = true;
        } else if (key == "types" && fields.size() == 2) {
            if (has_types || fields[1].empty()) {
                error_message = where + "：types 欄位無效或重複。";
                return false;
            }
            std::string::size_type start = 0;
            while (true) {
                const std::string::size_type comma = fields[1].find(',', start);
                const std::string token = fields[1].substr(
                    start, comma == std::string::npos ? std::string::npos : comma - start);
                if (token.empty()) {
                    error_message = where + "：types 包含空白項目。";
                    return false;
                }
                progress.allowed_types.push_back(lowercase(token));
                if (comma == std::string::npos) break;
                start = comma + 1;
            }
            has_types = true;
        } else if (key == "min_size" && fields.size() == 2) {
            if (has_min_size || !parse_size(fields[1], progress.min_size)) {
                error_message = where + "：min_size 無效或重複。";
                return false;
            }
            has_min_size = true;
        } else if (key == "max_size" && fields.size() == 2) {
            if (has_max_size || !parse_size(fields[1], progress.max_size)) {
                error_message = where + "：max_size 無效或重複。";
                return false;
            }
            has_max_size = true;
        } else if ((key == "done" && fields.size() == 4) ||
                   ((key == "visited" || key == "failed" || key == "pending") && fields.size() == 3)) {
            ProgressEntry entry;
            if (!parse_size(fields[1], entry.depth) ||
                !parse_url(fields[2], entry.url, url_error)) {
                error_message = where + "：深度或 URL 無效。";
                return false;
            }
            if (key == "done") {
                if (!is_safe_relative_path(fields[3])) {
                    error_message = where + "：本機路徑不安全。";
                    return false;
                }
                entry.local_path = fields[3];
                progress.done.push_back(entry);
            } else if (key == "visited") {
                progress.visited.push_back(entry);
            } else if (key == "failed") {
                progress.failed.push_back(entry);
            } else {
                progress.pending.push_back(entry);
            }
        } else {
            error_message = where + "：無法辨識的內容。";
            return false;
        }
    }

    if (input.bad()) {
        error_message = "讀取進度檔發生 I/O 錯誤。";
        return false;
    }
    if (!has_end) {
        error_message = "缺少 end 標記（檔案可能未寫完整）。";
        return false;
    }
    if (!has_start || !has_depth || !has_external) {
        error_message = "缺少下載設定欄位。";
        return false;
    }
    if (progress.min_size > 0 && progress.max_size > 0 &&
        progress.min_size > progress.max_size) {
        error_message = "min_size 不可大於 max_size。";
        return false;
    }
    return true;
}

// 依進度檔 done 清單刪除所有先前已完成的檔案，並由內往外清理變空的子目錄（保留輸出目錄本身）。
std::size_t delete_completed_files(const std::filesystem::path& output_directory,
                                   const ProgressData& progress) {
    std::filesystem::path base = output_directory.lexically_normal();
    if (base.filename().empty() && base.has_parent_path() && base != base.root_path()) {
        base = base.parent_path();
    }
    std::size_t deleted = 0;
    for (const ProgressEntry& entry : progress.done) {
        if (!is_safe_relative_path(entry.local_path)) continue;
        std::filesystem::path file = base / entry.local_path;
        std::error_code error;
        if (std::filesystem::remove(file, error)) ++deleted;

        // 由內往外移除變空的子目錄，但不刪除輸出目錄本身。
        std::filesystem::path directory = file.parent_path();
        while (directory != base && directory.string().size() > base.string().size()) {
            if (!std::filesystem::is_empty(directory, error) || error) break;
            if (!std::filesystem::remove(directory, error)) break;
            directory = directory.parent_path();
        }
    }
    return deleted;
}
