#ifndef UI_H
#define UI_H

#include <string>
#include <vector>

#include "url.h"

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

bool parse_command_line(int argc, char* argv[], CommandLineOptions& options);
bool read_interactive_options(CommandLineOptions& options);
void print_usage(const char* program);
void print_options(const CommandLineOptions& options);
int run_program(int argc, char* argv[]);

#endif
