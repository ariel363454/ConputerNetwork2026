#ifndef DOWNLOADER_H
#define DOWNLOADER_H

#include "url.h"
#include <filesystem>
#include <string>

bool url_to_local_path(const Url& url, const std::filesystem::path& output_directory,
                       std::filesystem::path& local_path,
                       std::string& error_message);

bool download_page(const Url& url, const std::filesystem::path& output_directory,
                   std::filesystem::path& saved_path,
                   std::string& error_message);

#endif
