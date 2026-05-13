#include "shutdown.h"
#include "socks.h"
#include "ssh.h"
#include "log.h"

#include <cerrno>
#include <cstring>
#include <thread>
#include <vector>

bool send_socks5_reply(LIBSSH2_CHANNEL* channel, uint8_t reply, uint8_t atyp) {
    uint8_t response[10] = {0x05, reply, 0x00, 0x01, 0, 0, 0, 0, 0, 0};
    return ssh_write_all(channel, response, sizeof(response));
}

bool pump_channel_to_socket(LIBSSH2_CHANNEL* channel, socket_t remote_socket) {
    debug_log("pump_channel_to_socket: starting");
    std::vector<uint8_t> buffer(8192);
    bool channel_closed = false;
    bool socket_closed = false;

    set_nonblocking(remote_socket, true);
    {
        std::lock_guard<std::mutex> lock(g_libssh2_mutex);
        libssh2_channel_set_blocking(channel, 0);
    }

    while (g_running && (!channel_closed || !socket_closed)) {
        bool progress = false;

        if (!channel_closed) {
            ssize_t n;
            {
                std::lock_guard<std::mutex> lock(g_libssh2_mutex);
                n = libssh2_channel_read(channel, reinterpret_cast<char*>(buffer.data()), buffer.size());
            }
            if (n > 0) {
                if (!tcp_send_all(remote_socket, buffer.data(), static_cast<size_t>(n))) {
                    break;
                }
                progress = true;
            } else if (n == 0) {
                channel_closed = true;
            } else if (n != LIBSSH2_ERROR_EAGAIN) {
                break;
            }
        }

        if (!socket_closed) {
            int received = recv(remote_socket, reinterpret_cast<char*>(buffer.data()), static_cast<int>(buffer.size()), 0);
            if (received > 0) {
                if (!ssh_write_all(channel, buffer.data(), static_cast<size_t>(received))) {
                    break;
                }
                progress = true;
            } else if (received == 0) {
                socket_closed = true;
            } else {
#ifdef _WIN32
                if (WSAGetLastError() != WSAEWOULDBLOCK) {
#else
                if (errno != EAGAIN && errno != EWOULDBLOCK) {
#endif
                    break;
                }
            }
        }

        if (!progress) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }

    {
        std::lock_guard<std::mutex> lock(g_libssh2_mutex);
        libssh2_channel_send_eof(channel);
        libssh2_channel_close(channel);
        libssh2_channel_wait_closed(channel);
    }
    debug_log("pump_channel_to_socket: completed");
    return true;
}

bool handle_socks5_channel(LIBSSH2_CHANNEL* channel) {
    if (!channel) {
        return false;
    }

    debug_log("handle_socks5_channel: entering");
    uint8_t header[2] = {};
    if (!ssh_read_exact(channel, header, 2) || header[0] != 0x05 || header[1] == 0) {
        debug_log("handle_socks5_channel: invalid socks greeting");
        return false;
    }

    std::vector<uint8_t> methods(header[1]);
    if (!ssh_read_exact(channel, methods.data(), methods.size())) {
        debug_log("handle_socks5_channel: failed to read methods");
        return false;
    }

    debug_log("handle_socks5_channel: socks methods count=" + std::to_string(header[1]));
    const uint8_t method_selection[2] = {0x05, 0x00};
    if (!ssh_write_all(channel, method_selection, sizeof(method_selection))) {
        debug_log("handle_socks5_channel: failed to send method selection");
        return false;
    }

    uint8_t request_header[4] = {};
    if (!ssh_read_exact(channel, request_header, sizeof(request_header))) {
        debug_log("handle_socks5_channel: failed to read request header");
        return false;
    }

    debug_log("handle_socks5_channel: request header=" + std::to_string(request_header[0]) + ", op=" + std::to_string(request_header[1]) + ", atyp=" + std::to_string(request_header[3]));
    if (request_header[0] != 0x05 || request_header[1] != 0x01) {
        send_socks5_reply(channel, 0x07, request_header[3]);
        return false;
    }

    std::string target_host;
    uint16_t target_port = 0;
    uint8_t atyp = request_header[3];

    if (atyp == 0x01) {
        uint8_t addr[4] = {};
        if (!ssh_read_exact(channel, addr, sizeof(addr))) {
            return false;
        }
        in_addr in;
        std::memcpy(&in, addr, sizeof(in));
        char textual[INET_ADDRSTRLEN] = {};
        inet_ntop(AF_INET, &in, textual, sizeof(textual));
        target_host = textual;
    } else if (atyp == 0x03) {
        uint8_t domain_length = 0;
        if (!ssh_read_exact(channel, &domain_length, 1)) {
            return false;
        }
        std::vector<uint8_t> domain(domain_length);
        if (!ssh_read_exact(channel, domain.data(), domain.size())) {
            return false;
        }
        target_host.assign(domain.begin(), domain.end());
    } else if (atyp == 0x04) {
        uint8_t addr[16] = {};
        if (!ssh_read_exact(channel, addr, sizeof(addr))) {
            return false;
        }
        char textual[INET6_ADDRSTRLEN] = {};
        inet_ntop(AF_INET6, addr, textual, sizeof(textual));
        target_host = textual;
    } else {
        send_socks5_reply(channel, 0x08, 0x01);
        return false;
    }

    uint8_t port_bytes[2] = {};
    if (!ssh_read_exact(channel, port_bytes, sizeof(port_bytes))) {
        return false;
    }
    target_port = static_cast<uint16_t>((port_bytes[0] << 8) | port_bytes[1]);
    debug_log("handle_socks5_channel: target=" + target_host + ":" + std::to_string(target_port));

    socket_t dest = INVALID_SOCKET_FD;
    std::string connect_error;
    dest = tcp_connect(target_host, static_cast<int>(target_port), connect_error);
    if (dest == INVALID_SOCKET_FD) {
        send_socks5_reply(channel, 0x05, 0x01);
        return false;
    }

    if (!send_socks5_reply(channel, 0x00, 0x01)) {
        close_socket(dest);
        return false;
    }

    pump_channel_to_socket(channel, dest);
    close_socket(dest);
    return true;
}
