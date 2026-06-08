#include "shutdown.h"
#include "socks.h"
#include "ssh.h"
#include "log.h"
#include "status.h"

#include <cerrno>
#include <cstring>
#include <thread>
#include <vector>

namespace {
constexpr uint8_t kSocks5Version = 0x05;
constexpr size_t kSocks5MaxMethods = 255;
constexpr size_t kSocks5MaxDomainLen = 255;

void log_malformed_socks(const std::string& reason) {
    error_log("Malformed SOCKS5 client: " + reason);
}

bool read_socks5_exact(LIBSSH2_CHANNEL* channel, void* buffer, size_t bytes) {
    return ssh_read_exact(channel, buffer, bytes, kSocks5HandshakeTimeoutMs);
}

// Records the outcome of a single SOCKS connection in the status window.
// The success counter ticks the moment the handshake completes so long-lived
// connections show up immediately. If the pump later fails mid-stream we
// additionally record an error.
class OutcomeRecorder {
public:
    ~OutcomeRecorder() {
        if (handshake_done_) {
            status_record_success();
            if (!pump_clean_) {
                status_record_error();
            }
        } else {
            status_record_error();
        }
    }
    void mark_handshake_done() { handshake_done_ = true; }
    void mark_pump_failed() { pump_clean_ = false; }

private:
    bool handshake_done_ = false;
    bool pump_clean_ = true;
};
}  // namespace

bool send_socks5_reply(LIBSSH2_CHANNEL* channel, uint8_t reply, uint8_t atyp) {
    uint8_t response[10] = {0x05, reply, 0x00, 0x01, 0, 0, 0, 0, 0, 0};
    return ssh_write_all(channel, response, sizeof(response));
}

bool pump_channel_to_socket(LIBSSH2_CHANNEL* channel, socket_t remote_socket) {
    debug_log("pump_channel_to_socket: starting");
    std::vector<uint8_t> buffer(8192);
    bool channel_closed = false;
    bool socket_closed = false;
    bool encountered_error = false;

    // Adaptive polling: keep latency low for active connections, and back off
    // when both directions are idle so thousands of long-running idle channels
    // (e.g. Teams/Outlook WebSockets) don't peg the CPU or the libssh2 mutex.
    constexpr int kMinSleepMs = 5;
    constexpr int kMaxSleepMs = 200;
    int sleep_ms = kMinSleepMs;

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
                const size_t to_send = static_cast<size_t>(n);
                const size_t chunk = to_send > buffer.size() ? buffer.size() : to_send;
                if (!tcp_send_all(remote_socket, buffer.data(), chunk)) {
                    debug_log("pump_channel_to_socket: tcp send failed");
                    encountered_error = true;
                    socket_closed = true;
                } else {
                    progress = true;
                }
            } else if (n == 0) {
                channel_closed = true;
            } else if (static_cast<int>(n) == LIBSSH2_ERROR_EAGAIN) {
                // waiting for SSH data
            } else if (static_cast<int>(n) == LIBSSH2_ERROR_TIMEOUT) {
                // keep polling both directions
            } else if (static_cast<int>(n) == LIBSSH2_ERROR_CHANNEL_CLOSED ||
                       static_cast<int>(n) == LIBSSH2_ERROR_SOCKET_RECV) {
                debug_log("pump_channel_to_socket: channel closed by peer (" + std::to_string(n) + ")");
                channel_closed = true;
            } else {
                debug_log("pump_channel_to_socket: channel read failed (" + std::to_string(n) + ")");
                encountered_error = true;
                channel_closed = true;
            }
        }

        if (!socket_closed) {
            const int received =
                recv(remote_socket, reinterpret_cast<char*>(buffer.data()), static_cast<int>(buffer.size()), 0);
            if (received > 0) {
                if (!ssh_write_all(channel, buffer.data(), static_cast<size_t>(received))) {
                    debug_log("pump_channel_to_socket: channel write failed");
                    encountered_error = true;
                    channel_closed = true;
                } else {
                    progress = true;
                }
            } else if (received == 0) {
                socket_closed = true;
            } else {
                const int err = get_socket_error();
#ifndef _WIN32
                if (err == EINTR) {
                    continue;
                }
#endif
                if (socket_error_would_block(err)) {
                    // no data ready on the remote socket yet
                } else if (socket_error_is_disconnect(err)) {
                    debug_log("pump_channel_to_socket: remote socket closed (" + std::to_string(err) + ")");
                    socket_closed = true;
                } else {
                    debug_log("pump_channel_to_socket: socket recv error (" + std::to_string(err) + ")");
                    encountered_error = true;
                    socket_closed = true;
                }
            }
        }

        if (progress) {
            sleep_ms = kMinSleepMs;
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(sleep_ms));
            sleep_ms = sleep_ms * 2;
            if (sleep_ms > kMaxSleepMs) {
                sleep_ms = kMaxSleepMs;
            }
        }
    }

    ssh_close_channel(channel);
    debug_log(std::string("pump_channel_to_socket: completed (") +
              (encountered_error ? "with errors" : "clean") + ")");
    return !encountered_error;
}

bool handle_socks5_channel(LIBSSH2_CHANNEL* channel) {
    OutcomeRecorder outcome;
    if (!channel) {
        return false;
    }

    debug_log("handle_socks5_channel: entering");
    uint8_t header[2] = {};
    if (!read_socks5_exact(channel, header, sizeof(header))) {
        log_malformed_socks("failed to read greeting");
        return false;
    }
    if (header[0] != kSocks5Version) {
        log_malformed_socks("invalid SOCKS version " + std::to_string(header[0]));
        return false;
    }
    if (header[1] == 0 || header[1] > kSocks5MaxMethods) {
        log_malformed_socks("invalid method count " + std::to_string(header[1]));
        return false;
    }

    std::vector<uint8_t> methods(header[1]);
    if (!read_socks5_exact(channel, methods.data(), methods.size())) {
        log_malformed_socks("failed to read auth methods");
        return false;
    }

    debug_log("handle_socks5_channel: socks methods count=" + std::to_string(header[1]));
    const uint8_t method_selection[2] = {kSocks5Version, 0x00};
    if (!ssh_write_all(channel, method_selection, sizeof(method_selection))) {
        debug_log("handle_socks5_channel: failed to send method selection");
        return false;
    }

    uint8_t request_header[4] = {};
    if (!read_socks5_exact(channel, request_header, sizeof(request_header))) {
        log_malformed_socks("failed to read connect request");
        return false;
    }

    debug_log("handle_socks5_channel: request header=" + std::to_string(request_header[0]) +
              ", op=" + std::to_string(request_header[1]) + ", atyp=" + std::to_string(request_header[3]));
    if (request_header[0] != kSocks5Version) {
        log_malformed_socks("invalid request version " + std::to_string(request_header[0]));
        return false;
    }
    if (request_header[1] != 0x01) {
        send_socks5_reply(channel, 0x07, request_header[3]);
        log_malformed_socks("unsupported command " + std::to_string(request_header[1]));
        return false;
    }

    std::string target_host;
    uint16_t target_port = 0;
    const uint8_t atyp = request_header[3];

    if (atyp == 0x01) {
        uint8_t addr[4] = {};
        if (!read_socks5_exact(channel, addr, sizeof(addr))) {
            log_malformed_socks("failed to read IPv4 address");
            return false;
        }
        in_addr in;
        std::memcpy(&in, addr, sizeof(in));
        char textual[INET_ADDRSTRLEN] = {};
        if (!inet_ntop(AF_INET, &in, textual, sizeof(textual))) {
            send_socks5_reply(channel, 0x08, 0x01);
            log_malformed_socks("invalid IPv4 address");
            return false;
        }
        target_host = textual;
    } else if (atyp == 0x03) {
        uint8_t domain_length = 0;
        if (!read_socks5_exact(channel, &domain_length, 1)) {
            log_malformed_socks("failed to read domain length");
            return false;
        }
        if (domain_length == 0 || domain_length > kSocks5MaxDomainLen) {
            send_socks5_reply(channel, 0x08, 0x01);
            log_malformed_socks("invalid domain length " + std::to_string(domain_length));
            return false;
        }
        std::vector<uint8_t> domain(domain_length);
        if (!read_socks5_exact(channel, domain.data(), domain.size())) {
            log_malformed_socks("failed to read domain name");
            return false;
        }
        target_host.assign(domain.begin(), domain.end());
    } else if (atyp == 0x04) {
        uint8_t addr[16] = {};
        if (!read_socks5_exact(channel, addr, sizeof(addr))) {
            log_malformed_socks("failed to read IPv6 address");
            return false;
        }
        char textual[INET6_ADDRSTRLEN] = {};
        if (!inet_ntop(AF_INET6, addr, textual, sizeof(textual))) {
            send_socks5_reply(channel, 0x08, 0x01);
            log_malformed_socks("invalid IPv6 address");
            return false;
        }
        target_host = textual;
    } else {
        send_socks5_reply(channel, 0x08, 0x01);
        log_malformed_socks("unsupported address type " + std::to_string(atyp));
        return false;
    }

    uint8_t port_bytes[2] = {};
    if (!read_socks5_exact(channel, port_bytes, sizeof(port_bytes))) {
        log_malformed_socks("failed to read destination port");
        return false;
    }
    target_port = static_cast<uint16_t>((port_bytes[0] << 8) | port_bytes[1]);
    if (target_host.empty() || target_port == 0) {
        send_socks5_reply(channel, 0x08, 0x01);
        log_malformed_socks("empty target host or port");
        return false;
    }

    debug_log("handle_socks5_channel: target=" + target_host + ":" + std::to_string(target_port));

    std::string connect_error;
    socket_t dest = tcp_connect(target_host, static_cast<int>(target_port), connect_error);
    if (dest == INVALID_SOCKET_FD) {
        send_socks5_reply(channel, 0x05, 0x01);
        debug_log("handle_socks5_channel: connect failed: " + connect_error);
        return false;
    }

    if (!send_socks5_reply(channel, 0x00, 0x01)) {
        close_socket(dest);
        return false;
    }

    outcome.mark_handshake_done();

    const bool pump_ok = pump_channel_to_socket(channel, dest);
    close_socket(dest);
    if (!pump_ok) {
        outcome.mark_pump_failed();
    }
    return pump_ok;
}
