#pragma once

#include <mutex>
#include <string>

#include <libssh2.h>

#include "network.h"

extern std::mutex g_libssh2_mutex;

constexpr int kSocks5HandshakeTimeoutMs = 10000;

bool ssh_is_transient_error(int code);
bool ssh_is_fatal_session_error(int code);

std::string get_last_libssh2_error(LIBSSH2_SESSION* session, int code);
int ssh_session_last_errno(LIBSSH2_SESSION* session);

void ssh_enable_keepalive(LIBSSH2_SESSION* session);
bool ssh_wait_session(socket_t sock, LIBSSH2_SESSION* session, int timeout_ms);

bool ssh_write_all(LIBSSH2_CHANNEL* channel, const void* data, size_t size);
bool ssh_read_exact(LIBSSH2_CHANNEL* channel, void* buffer, size_t bytes, int timeout_ms = 0);

void ssh_close_channel(LIBSSH2_CHANNEL* channel);
void ssh_free_channel(LIBSSH2_CHANNEL* channel);
