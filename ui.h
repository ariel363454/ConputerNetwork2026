#ifndef UI_H
#define UI_H

#include <string>
#include <vector>

#include "url.h"

// 使用者介面模組：封裝命令列／互動模式參數解析與主流程控制。
struct CommandLineOptions {
    std::string url;
    std::string output_directory;
    bool show_help = false;
    bool allow_external = false;
    std::size_t max_depth = 0;
    std::size_t max_concurrency = 1;
    std::vector<std::string> allowed_types;
    std::size_t min_size = 0;
    std::size_t max_size = 0;
    Url parsed_url;
};

// 解析並驗證命令列參數。
bool parse_command_line(int argc, char* argv[], CommandLineOptions& options);
// 以互動式問答讀取下載參數。
bool read_interactive_options(CommandLineOptions& options);
// 顯示命令列使用說明與選項列表。
void print_usage(const char* program);
// 印出目前生效的下載參數。
void print_options(const CommandLineOptions& options);
// 程式主控函式：負責參數讀取、舊進度處理、啟動停止監聽與執行下載。
int run_program(int argc, char* argv[]);

#endif
