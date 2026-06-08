#pragma once

#include <mutex>
#include <string>

// Shared mutex held while writing to the terminal. Any code that prints to
// stdout/stderr (e.g. the status bar) should hold this so output does not
// interleave with log lines mid-write.
extern std::mutex g_log_mutex;

void set_debug_enabled(bool enabled);
bool set_log_file(const std::string& path, std::string& error);
void info_log(const std::string& message);
void error_log(const std::string& message);
void debug_log(const std::string& message);
