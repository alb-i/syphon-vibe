#include "status.h"

#include "log.h"
#include "shutdown.h"

#include <array>
#include <atomic>
#include <chrono>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>

#ifdef _WIN32
#include <io.h>
#include <windows.h>
#ifndef ENABLE_VIRTUAL_TERMINAL_PROCESSING
#define ENABLE_VIRTUAL_TERMINAL_PROCESSING 0x0004
#endif
#else
#include <sys/ioctl.h>
#include <unistd.h>
#endif

namespace {

constexpr int kRefreshIntervalMs = 500;
constexpr int kStatusLineHeight = 1;
constexpr int kErrorWindowSeconds = 90;

std::atomic<bool> g_enabled{false};
std::atomic<bool> g_thread_running{false};
std::thread g_thread;

std::atomic<std::uint64_t> g_total_connections{0};
std::atomic<std::uint64_t> g_total_errors{0};
std::atomic<std::int64_t> g_last_open_ms{0};
std::atomic<std::int64_t> g_start_ms{0};
std::atomic<std::size_t> g_max_connections{0};

struct WindowBucket {
    std::int64_t epoch_sec = 0;
    std::uint32_t successes = 0;
    std::uint32_t errors = 0;
};

std::array<WindowBucket, kErrorWindowSeconds> g_buckets{};
std::mutex g_buckets_mutex;

std::function<std::size_t()> g_active_getter;
std::mutex g_active_getter_mutex;

int g_last_rows = 0;
int g_last_cols = 0;

std::int64_t monotonic_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

bool stderr_is_tty() {
#ifdef _WIN32
    return _isatty(_fileno(stderr)) != 0;
#else
    return isatty(fileno(stderr)) != 0;
#endif
}

bool get_terminal_size(int& rows, int& cols) {
#ifdef _WIN32
    HANDLE h = GetStdHandle(STD_ERROR_HANDLE);
    if (h == INVALID_HANDLE_VALUE || h == nullptr) {
        return false;
    }
    CONSOLE_SCREEN_BUFFER_INFO csbi;
    if (!GetConsoleScreenBufferInfo(h, &csbi)) {
        return false;
    }
    cols = csbi.srWindow.Right - csbi.srWindow.Left + 1;
    rows = csbi.srWindow.Bottom - csbi.srWindow.Top + 1;
    return rows > 0 && cols > 0;
#else
    struct winsize ws;
    if (ioctl(fileno(stderr), TIOCGWINSZ, &ws) != 0) {
        return false;
    }
    rows = ws.ws_row;
    cols = ws.ws_col;
    return rows > 0 && cols > 0;
#endif
}

bool enable_virtual_terminal() {
#ifdef _WIN32
    HANDLE handles[2] = {GetStdHandle(STD_OUTPUT_HANDLE), GetStdHandle(STD_ERROR_HANDLE)};
    bool any_ok = false;
    for (HANDLE h : handles) {
        if (h == INVALID_HANDLE_VALUE || h == nullptr) {
            continue;
        }
        DWORD mode = 0;
        if (!GetConsoleMode(h, &mode)) {
            continue;
        }
        if ((mode & ENABLE_VIRTUAL_TERMINAL_PROCESSING) != 0) {
            any_ok = true;
            continue;
        }
        if (SetConsoleMode(h, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING)) {
            any_ok = true;
        }
    }
    return any_ok;
#else
    return true;
#endif
}

void format_duration(std::int64_t ms, std::string& out) {
    if (ms < 0) {
        out = "--";
        return;
    }
    const std::int64_t sec = ms / 1000;
    char buf[64];
    if (sec < 60) {
        std::snprintf(buf, sizeof(buf), "%llds", static_cast<long long>(sec));
    } else if (sec < 3600) {
        std::snprintf(buf, sizeof(buf), "%lldm%02llds",
                      static_cast<long long>(sec / 60),
                      static_cast<long long>(sec % 60));
    } else if (sec < 86400) {
        std::snprintf(buf, sizeof(buf), "%lldh%02lldm",
                      static_cast<long long>(sec / 3600),
                      static_cast<long long>((sec % 3600) / 60));
    } else {
        std::snprintf(buf, sizeof(buf), "%lldd%02lldh",
                      static_cast<long long>(sec / 86400),
                      static_cast<long long>((sec % 86400) / 3600));
    }
    out = buf;
}

void write_stderr(const char* data, std::size_t n) {
    std::fwrite(data, 1, n, stderr);
}

void write_stderr(const std::string& s) {
    write_stderr(s.data(), s.size());
}

void apply_scroll_region(int rows) {
    char buf[64];
    const int n =
        std::snprintf(buf, sizeof(buf), "\x1b[1;%dr", rows - kStatusLineHeight);
    write_stderr(buf, static_cast<std::size_t>(n));
}

void reset_scroll_region() {
    write_stderr("\x1b[r", 3);
}

const char* active_color(std::size_t active, std::size_t maxc) {
    if (maxc == 0) {
        return "32";
    }
    const double pct = static_cast<double>(active) / static_cast<double>(maxc);
    if (pct >= 0.9) {
        return "31";  // red
    }
    if (pct >= 0.6) {
        return "33";  // yellow
    }
    return "32";  // green
}

const char* last_color(std::int64_t since_ms) {
    if (since_ms < 0) {
        return "90";  // bright black / grey
    }
    if (since_ms > 5LL * 60 * 1000) {
        return "31";
    }
    if (since_ms > 30LL * 1000) {
        return "33";
    }
    return "32";
}

void record_event(bool success) {
    const std::int64_t sec = monotonic_ms() / 1000;
    const std::size_t idx = static_cast<std::size_t>(
        ((sec % kErrorWindowSeconds) + kErrorWindowSeconds) % kErrorWindowSeconds);
    std::lock_guard<std::mutex> lock(g_buckets_mutex);
    WindowBucket& bucket = g_buckets[idx];
    if (bucket.epoch_sec != sec) {
        bucket.epoch_sec = sec;
        bucket.successes = 0;
        bucket.errors = 0;
    }
    if (success) {
        ++bucket.successes;
    } else {
        ++bucket.errors;
    }
}

void window_totals(std::uint32_t& successes, std::uint32_t& errors) {
    const std::int64_t now_sec = monotonic_ms() / 1000;
    const std::int64_t cutoff = now_sec - (kErrorWindowSeconds - 1);
    successes = 0;
    errors = 0;
    std::lock_guard<std::mutex> lock(g_buckets_mutex);
    for (const WindowBucket& bucket : g_buckets) {
        if (bucket.epoch_sec >= cutoff && bucket.epoch_sec <= now_sec) {
            successes += bucket.successes;
            errors += bucket.errors;
        }
    }
}

const char* error_color(std::uint32_t errors, std::uint32_t total) {
    if (errors == 0) {
        return "32";  // green
    }
    if (total == 0) {
        return "31";
    }
    const double ratio = static_cast<double>(errors) / static_cast<double>(total);
    if (ratio >= 0.20) {
        return "31";  // red
    }
    if (ratio >= 0.05) {
        return "33";  // yellow
    }
    return "32";  // green-ish (low error rate)
}

std::size_t active_count() {
    std::function<std::size_t()> getter;
    {
        std::lock_guard<std::mutex> lock(g_active_getter_mutex);
        getter = g_active_getter;
    }
    return getter ? getter() : 0;
}

void render_status_line(int rows, int cols) {
    const std::size_t active = active_count();
    const std::size_t total = static_cast<std::size_t>(
        g_total_connections.load(std::memory_order_acquire));
    const std::size_t maxc = g_max_connections.load(std::memory_order_acquire);
    const std::int64_t last_open = g_last_open_ms.load(std::memory_order_acquire);
    const std::int64_t start = g_start_ms.load(std::memory_order_acquire);
    const std::int64_t now = monotonic_ms();
    const std::int64_t since_last = (last_open == 0) ? -1 : (now - last_open);
    const std::int64_t uptime = now - start;

    std::string last_str;
    std::string uptime_str;
    format_duration(since_last, last_str);
    format_duration(uptime, uptime_str);

    std::uint32_t window_succ = 0;
    std::uint32_t window_err = 0;
    window_totals(window_succ, window_err);
    const std::uint32_t window_total = window_succ + window_err;

    const std::uint64_t total_succ =
        g_total_connections.load(std::memory_order_acquire);
    const std::uint64_t total_err =
        g_total_errors.load(std::memory_order_acquire);
    const std::uint64_t total_handled = total_succ + total_err;

    char err_field[128];
    if (window_total > 0) {
        const double ratio = 100.0 * static_cast<double>(window_err) /
                             static_cast<double>(window_total);
        std::snprintf(err_field, sizeof(err_field),
                      "err(90s): \x1b[%sm%u/%u (%.1f%%)\x1b[0m",
                      error_color(window_err, window_total),
                      window_err, window_total, ratio);
    } else if (total_handled > 0) {
        // The 90s window is empty (typical when only long-lived connections
        // are still active). Fall back to cumulative numbers so the ratio
        // remains visible.
        const double ratio =
            100.0 * static_cast<double>(total_err) /
            static_cast<double>(total_handled);
        const std::uint32_t err_for_color =
            total_err > UINT32_MAX ? UINT32_MAX : static_cast<std::uint32_t>(total_err);
        const std::uint32_t total_for_color =
            total_handled > UINT32_MAX ? UINT32_MAX : static_cast<std::uint32_t>(total_handled);
        std::snprintf(err_field, sizeof(err_field),
                      "err(all): \x1b[%sm%llu/%llu (%.1f%%)\x1b[0m",
                      error_color(err_for_color, total_for_color),
                      static_cast<unsigned long long>(total_err),
                      static_cast<unsigned long long>(total_handled),
                      ratio);
    } else {
        std::snprintf(err_field, sizeof(err_field),
                      "err(90s): \x1b[2midle\x1b[0m");
    }

    char line[768];
    const int n = std::snprintf(
        line, sizeof(line),
        "\x1b[1;36m[ syphon ]\x1b[0m  "
        "active: \x1b[%sm%zu\x1b[0m/\x1b[2m%zu\x1b[0m  "
        "total: \x1b[1m%llu\x1b[0m  "
        "last: \x1b[%sm%s\x1b[0m  "
        "%s  "
        "uptime: \x1b[2m%s\x1b[0m",
        active_color(active, maxc), active, maxc,
        static_cast<unsigned long long>(total),
        last_color(since_last), last_str.c_str(),
        err_field,
        uptime_str.c_str());

    (void)cols;

    char prefix[64];
    const int pn =
        std::snprintf(prefix, sizeof(prefix), "\x1b" "7\x1b[%d;1H\x1b[2K", rows);

    std::lock_guard<std::mutex> log_lock(g_log_mutex);
    write_stderr(prefix, static_cast<std::size_t>(pn));
    write_stderr(line, n > 0 ? static_cast<std::size_t>(n) : 0);
    write_stderr("\x1b" "8", 2);  // restore cursor
    std::fflush(stderr);
}

void render_tick() {
    int rows = 0;
    int cols = 0;
    if (!get_terminal_size(rows, cols)) {
        return;
    }
    if (rows < 3 || cols < 20) {
        return;
    }

    if (rows != g_last_rows || cols != g_last_cols) {
        std::lock_guard<std::mutex> log_lock(g_log_mutex);
        apply_scroll_region(rows);
        std::fflush(stderr);
        g_last_rows = rows;
        g_last_cols = cols;
    }

    render_status_line(rows, cols);
}

void status_thread_main() {
    while (g_thread_running.load(std::memory_order_acquire) && g_running) {
        render_tick();
        for (int i = 0; i < kRefreshIntervalMs / 50; ++i) {
            if (!g_thread_running.load(std::memory_order_acquire) || !g_running) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    }
}

}  // namespace

void status_start(std::function<std::size_t()> active_getter, std::size_t max_connections) {
    if (g_enabled.load(std::memory_order_acquire)) {
        return;
    }
    if (!stderr_is_tty()) {
        return;
    }
    if (!enable_virtual_terminal()) {
        return;
    }

    int rows = 0;
    int cols = 0;
    if (!get_terminal_size(rows, cols) || rows < 3) {
        return;
    }

    {
        std::lock_guard<std::mutex> lock(g_active_getter_mutex);
        g_active_getter = std::move(active_getter);
    }
    g_max_connections.store(max_connections, std::memory_order_release);
    g_start_ms.store(monotonic_ms(), std::memory_order_release);

    {
        std::lock_guard<std::mutex> log_lock(g_log_mutex);
        apply_scroll_region(rows);
        // Reserve the bottom line by moving cursor into the scroll region so
        // future log output doesn't print over our status row.
        char buf[32];
        const int n = std::snprintf(buf, sizeof(buf), "\x1b[%d;1H", rows - kStatusLineHeight);
        write_stderr(buf, static_cast<std::size_t>(n));
        std::fflush(stderr);
    }

    g_last_rows = rows;
    g_last_cols = cols;

    g_thread_running.store(true, std::memory_order_release);
    g_enabled.store(true, std::memory_order_release);
    try {
        g_thread = std::thread(status_thread_main);
    } catch (...) {
        g_thread_running.store(false, std::memory_order_release);
        g_enabled.store(false, std::memory_order_release);
    }
}

void status_stop() {
    if (!g_enabled.exchange(false, std::memory_order_acq_rel)) {
        return;
    }
    g_thread_running.store(false, std::memory_order_release);
    if (g_thread.joinable()) {
        g_thread.join();
    }

    std::lock_guard<std::mutex> log_lock(g_log_mutex);
    if (g_last_rows > 0) {
        char buf[64];
        const int n = std::snprintf(buf, sizeof(buf),
                                    "\x1b" "7\x1b[%d;1H\x1b[2K\x1b" "8",
                                    g_last_rows);
        write_stderr(buf, static_cast<std::size_t>(n));
    }
    reset_scroll_region();
    std::fflush(stderr);

    {
        std::lock_guard<std::mutex> lock(g_active_getter_mutex);
        g_active_getter = nullptr;
    }
}

void status_record_success() {
    g_total_connections.fetch_add(1, std::memory_order_acq_rel);
    g_last_open_ms.store(monotonic_ms(), std::memory_order_release);
    record_event(true);
}

void status_record_error() {
    g_total_errors.fetch_add(1, std::memory_order_acq_rel);
    record_event(false);
}
