#ifndef DOWNLOADER_H
#define DOWNLOADER_H

#include "state.h"
#include "url.h"
#include <filesystem>
#include <string>
#include <vector>

bool url_to_local_path(const Url& url, const std::filesystem::path& output_directory,
                       std::filesystem::path& local_path,
                       std::string& error_message,
                       const Url* start_url = nullptr);

bool download_page(const Url& url, const std::filesystem::path& output_directory,
                   std::filesystem::path& saved_path,
                   std::string& error_message,
                   bool allow_external = false);

bool download_site(const Url& start_url, const std::filesystem::path& output_directory,
                   std::size_t max_depth, bool allow_external,
                   std::string& error_message,
                   const ProgressData* resume_progress = nullptr,
                   std::size_t max_concurrency = 1,
                   const std::vector<std::string>& allowed_types = {},
                   std::size_t min_size = 0,
                   std::size_t max_size = 0);

#endif
