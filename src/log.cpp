#include "log.h"

#include <atomic>
#include <fstream>
#include <iostream>
#include <mutex>

static std::atomic<bool> g_debug_enabled(false);
static std::mutex g_log_mutex;
static std::ofstream g_log_file;

void set_debug_enabled(bool enabled) {
    g_debug_enabled = enabled;
}

bool set_log_file(const std::string& path, std::string& error) {
    std::lock_guard<std::mutex> lock(g_log_mutex);
    g_log_file.open(path, std::ios::app | std::ios::binary);
    if (!g_log_file) {
        error = "Failed to open log file: " + path;
        return false;
    }
    return true;
}

static void log_message(std::ostream& stream, const std::string& prefix, const std::string& message) {
    std::lock_guard<std::mutex> lock(g_log_mutex);
    std::string line = prefix + message + '\n';
    stream << line;
    if (g_log_file) {
        g_log_file << line;
        g_log_file.flush();
    }
}

void info_log(const std::string& message) {
    log_message(std::cout, "", message);
}

void error_log(const std::string& message) {
    log_message(std::cerr, "", message);
}

void debug_log(const std::string& message) {
    if (!g_debug_enabled) {
        return;
    }
    log_message(std::clog, "[DEBUG] ", message);
}
