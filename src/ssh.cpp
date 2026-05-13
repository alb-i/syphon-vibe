#include "ssh.h"
#include "log.h"
#include "shutdown.h"

#include <libssh2.h>
#include <cstring>
#include <mutex>
#include <thread>

std::mutex g_libssh2_mutex;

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
        if (written < 0) {
            if (written == LIBSSH2_ERROR_EAGAIN) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
                continue;
            }
            return false;
        }
        ptr += written;
        size -= static_cast<size_t>(written);
    }
    return true;
}

bool ssh_read_exact(LIBSSH2_CHANNEL* channel, void* buffer, size_t bytes) {
    uint8_t* ptr = static_cast<uint8_t*>(buffer);
    while (bytes > 0) {
        if (!g_running) {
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
            return false;
        }
        if (rc == LIBSSH2_ERROR_EAGAIN) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            continue;
        }
        return false;
    }
    return true;
}
