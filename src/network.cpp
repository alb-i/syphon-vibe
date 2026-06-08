#include "network.h"
#include "log.h"

#include <cerrno>
#include <climits>
#include <cstring>
#include <string>
#include <thread>
#include <sys/time.h>

static bool wait_for_socket_writable(socket_t sock, int timeout_seconds) {
#ifdef _WIN32
    fd_set wfds;
    FD_ZERO(&wfds);
    FD_SET(sock, &wfds);
    timeval tv = {timeout_seconds, 0};
    int rc = select(0, NULL, &wfds, NULL, &tv);
    if (rc <= 0) {
        return false;
    }
    int err = 0;
    int len = sizeof(err);
    if (getsockopt(sock, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&err), &len) != 0) {
        return false;
    }
    return err == 0;
#else
    fd_set wfds;
    FD_ZERO(&wfds);
    FD_SET(sock, &wfds);
    struct timeval tv = {timeout_seconds, 0};
    int rc = select(sock + 1, NULL, &wfds, NULL, &tv);
    if (rc <= 0) {
        return false;
    }
    int err = 0;
    socklen_t len = sizeof(err);
    if (getsockopt(sock, SOL_SOCKET, SO_ERROR, &err, &len) != 0) {
        return false;
    }
    if (err != 0) {
        errno = err;
        return false;
    }
    return true;
#endif
}

bool init_sockets() {
#ifdef _WIN32
    WSADATA wsaData;
    return WSAStartup(MAKEWORD(2, 2), &wsaData) == 0;
#else
    return true;
#endif
}

void cleanup_sockets() {
#ifdef _WIN32
    WSACleanup();
#endif
}

void close_socket(socket_t sock) {
    if (sock == INVALID_SOCKET_FD) {
        return;
    }
#ifdef _WIN32
    closesocket(sock);
#else
    close(sock);
#endif
}

bool set_nonblocking(socket_t sock, bool nonblocking) {
#ifdef _WIN32
    u_long mode = nonblocking ? 1UL : 0UL;
    return ioctlsocket(sock, FIONBIO, &mode) == 0;
#else
    int flags = fcntl(sock, F_GETFL, 0);
    if (flags < 0) {
        return false;
    }
    if (nonblocking) {
        flags |= O_NONBLOCK;
    } else {
        flags &= ~O_NONBLOCK;
    }
    return fcntl(sock, F_SETFL, flags) == 0;
#endif
}

int get_socket_error() {
#ifdef _WIN32
    return WSAGetLastError();
#else
    return errno;
#endif
}

bool socket_error_would_block(int err) {
#ifdef _WIN32
    return err == WSAEWOULDBLOCK;
#else
    return err == EAGAIN || err == EWOULDBLOCK;
#endif
}

bool socket_error_is_disconnect(int err) {
#ifdef _WIN32
    return err == WSAECONNRESET || err == WSAESHUTDOWN || err == WSAENOTCONN || err == WSAECONNABORTED ||
           err == WSAENETRESET || err == WSAETIMEDOUT;
#else
    return err == ECONNRESET || err == EPIPE || err == ENOTCONN || err == ECONNABORTED || err == ENETRESET ||
           err == ETIMEDOUT || err == EHOSTUNREACH;
#endif
}

std::string format_socket_error() {
    const int err = get_socket_error();
#ifdef _WIN32
    return "socket error " + std::to_string(err);
#else
    return std::string(std::strerror(err));
#endif
}

socket_t tcp_connect(const std::string& host, int port, std::string& error) {
    const int timeout_seconds = 10;
    if (port < 1 || port > 65535) {
        error = "invalid port";
        return INVALID_SOCKET_FD;
    }
    debug_log("tcp_connect: " + host + ":" + std::to_string(port));

    struct addrinfo hints;
    std::memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;

    std::string port_str = std::to_string(port);
    struct addrinfo* result = nullptr;
    int rc = getaddrinfo(host.c_str(), port_str.c_str(), &hints, &result);
    if (rc != 0) {
#ifdef _WIN32
        error = "getaddrinfo failed: " + std::to_string(rc);
#else
        error = gai_strerror(rc);
#endif
        debug_log("tcp_connect failed: " + error);
        return INVALID_SOCKET_FD;
    }

    socket_t sock = INVALID_SOCKET_FD;
    for (struct addrinfo* ptr = result; ptr != nullptr; ptr = ptr->ai_next) {
        sock = socket(ptr->ai_family, ptr->ai_socktype, ptr->ai_protocol);
        if (sock == INVALID_SOCKET_FD) {
            continue;
        }

        if (!set_nonblocking(sock, true)) {
            close_socket(sock);
            sock = INVALID_SOCKET_FD;
            continue;
        }

        if (connect(sock, ptr->ai_addr, static_cast<int>(ptr->ai_addrlen)) == 0) {
            set_nonblocking(sock, false);
            freeaddrinfo(result);
            debug_log("tcp_connect succeeded");
            return sock;
        }

#ifndef _WIN32
        if (errno == EINPROGRESS) {
            if (wait_for_socket_writable(sock, timeout_seconds)) {
                set_nonblocking(sock, false);
                freeaddrinfo(result);
                debug_log("tcp_connect succeeded");
                return sock;
            }
        }
#else
        int last_err = WSAGetLastError();
        if (last_err == WSAEWOULDBLOCK || last_err == WSAEINPROGRESS) {
            if (wait_for_socket_writable(sock, timeout_seconds)) {
                set_nonblocking(sock, false);
                freeaddrinfo(result);
                debug_log("tcp_connect succeeded");
                return sock;
            }
        }
#endif

        close_socket(sock);
        sock = INVALID_SOCKET_FD;
    }

    freeaddrinfo(result);
    error = format_socket_error();
    debug_log("tcp_connect failed: " + error);
    return INVALID_SOCKET_FD;
}

bool tcp_send_all(socket_t sock, const void* data, size_t size) {
    const uint8_t* ptr = static_cast<const uint8_t*>(data);
    while (size > 0) {
        const int to_send = size > static_cast<size_t>(INT_MAX) ? INT_MAX : static_cast<int>(size);
        int sent = static_cast<int>(send(sock, reinterpret_cast<const char*>(ptr), to_send, 0));
        if (sent <= 0) {
#ifdef _WIN32
            if (WSAGetLastError() == WSAEWOULDBLOCK) {
#else
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
#endif
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
                continue;
            }
            return false;
        }
        ptr += sent;
        size -= sent;
    }
    return true;
}
