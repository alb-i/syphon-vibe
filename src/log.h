#pragma once

#include <string>

void set_debug_enabled(bool enabled);
bool set_log_file(const std::string& path, std::string& error);
void info_log(const std::string& message);
void error_log(const std::string& message);
void debug_log(const std::string& message);
