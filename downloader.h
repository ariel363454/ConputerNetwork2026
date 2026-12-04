#ifndef DOWNLOADER_H
#define DOWNLOADER_H

#include "state.h"
#include "url.h"
#include <filesystem>
#include <string>
#include <vector>

// 下載核心模組：URL 轉本機路徑、單檔下載與多執行緒全站遞迴下載。

// 將 URL 對應至輸出目錄下的本機路徑（目錄補 index.htm，外部網站分置於 <host>/ 子目錄）。
bool url_to_local_path(const Url& url, const std::filesystem::path& output_directory,
                       std::filesystem::path& local_path,
                       std::string& error_message,
                       const Url* start_url = nullptr);

// 下載單一 URL 並寫入輸出目錄（處理重導向與安全暫存檔搬移）。
bool download_page(const Url& url, const std::filesystem::path& output_directory,
                   std::filesystem::path& saved_path,
                   std::string& error_message,
                   bool allow_external = false);

// 執行全站遞迴下載（支援深度、外部網站、續傳、多執行緒上限、類型與大小過濾）。
bool download_site(const Url& start_url, const std::filesystem::path& output_directory,
                   std::size_t max_depth, bool allow_external,
                   std::string& error_message,
                   const ProgressData* resume_progress = nullptr,
                   std::size_t max_concurrency = 1,
                   const std::vector<std::string>& allowed_types = {},
                   std::size_t min_size = 0,
                   std::size_t max_size = 0);

#endif
