#include "ssh.h"
#include "log.h"
#include "shutdown.h"

#include <libssh2.h>
#include <chrono>
#include <cstring>
#include <functional>
#include <mutex>
#include <thread>

#ifndef _WIN32
#include <sys/select.h>
#endif

std::mutex g_libssh2_mutex;

namespace {
constexpr int kChannelCloseTimeoutMs = 1000;

bool channel_op_with_timeout(const std::function<int()>& op, const char* op_name) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(kChannelCloseTimeoutMs);
    while (g_running) {
        const int rc = op();
        if (rc == 0) {
            return true;
        }
        if (rc == LIBSSH2_ERROR_EAGAIN) {
            if (std::chrono::steady_clock::now() >= deadline) {
                debug_log(std::string("ssh_close_channel: timed out during ") + op_name);
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            continue;
        }
        debug_log(std::string("ssh_close_channel: ") + op_name + " returned " + std::to_string(rc));
        return false;
    }
    return false;
}
}  // namespace

bool ssh_is_transient_error(int code) {
    return code == 0 || code == LIBSSH2_ERROR_EAGAIN;
}

bool ssh_is_fatal_session_error(int code) {
    switch (code) {
        case LIBSSH2_ERROR_SOCKET_DISCONNECT:
        case LIBSSH2_ERROR_SOCKET_SEND:
        case LIBSSH2_ERROR_SOCKET_NONE:
        case LIBSSH2_ERROR_SOCKET_TIMEOUT:
        case LIBSSH2_ERROR_TIMEOUT:
        case LIBSSH2_ERROR_KEX_FAILURE:
        case LIBSSH2_ERROR_KEY_EXCHANGE_FAILURE:
        case LIBSSH2_ERROR_PROTO:
            return true;
        default:
            return false;
    }
}

std::string get_last_libssh2_error(LIBSSH2_SESSION* session, int code) {
    char* errmsg = nullptr;
    int errmsg_len = 0;
    {
        std::lock_guard<std::mutex> lock(g_libssh2_mutex);
        libssh2_session_last_error(session, &errmsg, &errmsg_len, 0);
    }
    std::string message = errmsg && errmsg_len > 0 ? std::string(errmsg, errmsg_len) : "unknown error";
    debug_log("SSH error: " + message + " (" + std::to_string(code) + ")");
    return message + " (" + std::to_string(code) + ")";
}

int ssh_session_last_errno(LIBSSH2_SESSION* session) {
    std::lock_guard<std::mutex> lock(g_libssh2_mutex);
    return libssh2_session_last_errno(session);
}

void ssh_enable_keepalive(LIBSSH2_SESSION* session) {
    std::lock_guard<std::mutex> lock(g_libssh2_mutex);
    libssh2_keepalive_config(session, 1, 30);
}

bool ssh_wait_session(socket_t sock, LIBSSH2_SESSION* session, int timeout_ms) {
    if (sock == INVALID_SOCKET_FD || !session) {
        return false;
    }

    int directions = 0;
    {
        std::lock_guard<std::mutex> lock(g_libssh2_mutex);
        directions = libssh2_session_block_directions(session);
        libssh2_keepalive_send(session, nullptr);
    }

    if (directions == 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(timeout_ms));
        return true;
    }

    fd_set readfds;
    fd_set writefds;
    FD_ZERO(&readfds);
    FD_ZERO(&writefds);

    if (directions & LIBSSH2_SESSION_BLOCK_INBOUND) {
        FD_SET(sock, &readfds);
    }
    if (directions & LIBSSH2_SESSION_BLOCK_OUTBOUND) {
        FD_SET(sock, &writefds);
    }

    timeval tv;
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;

#ifdef _WIN32
    const int nfds = 0;
#else
    const int nfds = static_cast<int>(sock) + 1;
#endif
    const int rc = select(nfds, &readfds, &writefds, nullptr, &tv);
    return rc >= 0;
}

bool ssh_write_all(LIBSSH2_CHANNEL* channel, const void* data, size_t size) {
    const uint8_t* ptr = static_cast<const uint8_t*>(data);
    while (size > 0) {
        if (!g_running) {
            return false;
        }
        ssize_t written;
        {
            std::lock_guard<std::mutex> lock(g_libssh2_mutex);
            written = libssh2_channel_write(channel, reinterpret_cast<const char*>(ptr), static_cast<size_t>(size));
        }
        if (written <= 0) {
            if (written == LIBSSH2_ERROR_EAGAIN) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
                continue;
            }
            debug_log("ssh_write_all: write failed with code " + std::to_string(static_cast<int>(written)));
            return false;
        }
        ptr += written;
        size -= static_cast<size_t>(written);
    }
    return true;
}

bool ssh_read_exact(LIBSSH2_CHANNEL* channel, void* buffer, size_t bytes, int timeout_ms) {
    uint8_t* ptr = static_cast<uint8_t*>(buffer);
    const auto deadline = timeout_ms > 0
        ? std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms)
        : std::chrono::steady_clock::time_point::max();

    while (bytes > 0) {
        if (!g_running) {
            return false;
        }
        if (timeout_ms > 0 && std::chrono::steady_clock::now() >= deadline) {
            debug_log("ssh_read_exact: timed out waiting for " + std::to_string(bytes) + " bytes");
            return false;
        }

        ssize_t rc;
        {
            std::lock_guard<std::mutex> lock(g_libssh2_mutex);
            rc = libssh2_channel_read(channel, reinterpret_cast<char*>(ptr), static_cast<size_t>(bytes));
        }
        if (rc > 0) {
            ptr += rc;
            bytes -= static_cast<size_t>(rc);
            continue;
        }
        if (rc == 0) {
            debug_log("ssh_read_exact: channel closed before reading all bytes");
            return false;
        }
        if (rc == LIBSSH2_ERROR_EAGAIN) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            continue;
        }
        debug_log("ssh_read_exact: read failed with code " + std::to_string(static_cast<int>(rc)));
        return false;
    }
    return true;
}

void ssh_close_channel(LIBSSH2_CHANNEL* channel) {
    if (!channel) {
        return;
    }

    {
        std::lock_guard<std::mutex> lock(g_libssh2_mutex);
        libssh2_channel_set_blocking(channel, 0);
    }

    // Best-effort close. We deliberately skip libssh2_channel_wait_closed: it can
    // block for many seconds per channel waiting for the remote close
    // confirmation, which would stall the global libssh2 mutex and starve the
    // accept loop. libssh2_channel_free below releases all client-side state.
    channel_op_with_timeout(
        [&]() {
            std::lock_guard<std::mutex> lock(g_libssh2_mutex);
            return libssh2_channel_send_eof(channel);
        },
        "send_eof");
    channel_op_with_timeout(
        [&]() {
            std::lock_guard<std::mutex> lock(g_libssh2_mutex);
            return libssh2_channel_close(channel);
        },
        "close");
}

void ssh_free_channel(LIBSSH2_CHANNEL* channel) {
    if (!channel) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_libssh2_mutex);
    libssh2_channel_free(channel);
}
