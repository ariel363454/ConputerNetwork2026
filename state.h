#ifndef STATE_H
#define STATE_H

#include "url.h"
#include <cstddef>
#include <deque>
#include <filesystem>
#include <string>
#include <unordered_set>
#include <vector>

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
    // 取出尚未下載的工作（不移除），停止時寫入進度檔用。
    std::vector<DownloadTask> pending_tasks() const;
    // 繼續下載時使用：把進度檔中的未完成工作放回佇列（保留原本深度）。
    bool add_task(const DownloadTask& task);
    // 繼續下載時使用：已完成的 URL 只加入去重集合，之後遇到相同連結不再下載。
    void mark_done(const Url& url);

private:
    static std::string url_key(const Url& url);
    std::deque<DownloadTask> tasks_;
    std::unordered_set<std::string> scheduled_urls_;
};

// ---- 進度檔 ----
// 停止下載時寫入輸出目錄的 .downloader_progress，內容為純文字、以 tab 分隔：
//   DOWNLOADER_PROGRESS 1                       ← 檔頭與格式版本
//   start          <起始 URL>
//   max_depth      <數字>
//   allow_external <0 或 1>
//   done           <depth> <URL> <本機相對路徑> ← 已成功下載的物件
//   failed         <depth> <URL>                ← 下載失敗的物件
//   pending        <depth> <URL>                ← 尚未下載（含停止時中斷的那一個）
//   end                                          ← 結尾標記，用來偵測檔案是否寫完整

struct ProgressEntry {
    Url url;
    std::size_t depth = 0;
    std::string local_path;  // 只有 done 使用：相對於輸出目錄的路徑
};

struct ProgressData {
    Url start_url;
    std::size_t max_depth = 0;
    bool allow_external = false;
    std::vector<std::string> allowed_types;
    std::size_t min_size = 0;
    std::size_t max_size = 0;
    std::vector<ProgressEntry> done;
    std::vector<ProgressEntry> visited;  // 過濾模式下已略過或僅擷取連結的物件
    std::vector<ProgressEntry> failed;
    std::vector<ProgressEntry> pending;
};

std::string url_to_string(const Url& url);
std::filesystem::path progress_file_path(const std::filesystem::path& output_directory);

// 先寫入暫存檔再 rename 覆蓋，避免寫到一半時中斷造成進度檔損毀。
bool save_progress(const std::filesystem::path& output_directory,
                   const ProgressData& progress, std::string& error_message);

// 下載全部完成時呼叫：刪除進度檔（已無需繼續）。
void remove_progress(const std::filesystem::path& output_directory);

// 讀取並驗證進度檔。檔頭、欄位、URL、end 標記任何一項不符都視為損毀並回傳 false。
bool load_progress(const std::filesystem::path& output_directory,
                   ProgressData& progress, std::string& error_message);

// 「重新下載」用：刪除進度檔中所有已成功下載的檔案，並移除因此變空的子目錄。
// 只刪除位於輸出目錄內的相對路徑，回傳實際刪除的檔案數。
std::size_t delete_completed_files(const std::filesystem::path& output_directory,
                                   const ProgressData& progress);

#endif
