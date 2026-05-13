#pragma once

#include <mutex>
#include <string>

#include <libssh2.h>

extern std::mutex g_libssh2_mutex;

std::string get_last_libssh2_error(LIBSSH2_SESSION* session, int code);
bool ssh_write_all(LIBSSH2_CHANNEL* channel, const void* data, size_t size);
bool ssh_read_exact(LIBSSH2_CHANNEL* channel, void* buffer, size_t bytes);
