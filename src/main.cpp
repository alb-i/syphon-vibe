#include "config.h"
#include "log.h"
#include "network.h"
#include "ssh.h"
#include "shutdown.h"
#include "socks.h"

#include <csignal>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

volatile std::sig_atomic_t g_running = 1;

static void signal_handler(int) {
    g_running = 0;
}

static bool is_file_readable(const std::string& path, std::string& error) {
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        error = "Failed to open file";
        return false;
    }
    return true;
}

static void libssh2_trace_callback(LIBSSH2_SESSION*, void*, const char* message, size_t length) {
    debug_log(std::string("[LIBSSH2 TRACE] ") + std::string(message, length));
}

static std::string format_supported_algs(LIBSSH2_SESSION* session, int method_type) {
    const char** algs = nullptr;
    const int count = libssh2_session_supported_algs(session, method_type, &algs);
    if (count < 0) {
        return "<error " + std::to_string(count) + ">";
    }
    if (count == 0) {
        return "<none>";
    }
    std::string result;
    for (int i = 0; i < count; ++i) {
        if (i > 0) {
            result += ", ";
        }
        result += algs[i];
    }
    libssh2_free(session, reinterpret_cast<void*>(const_cast<char**>(algs)));
    return result;
}

static std::string format_negotiated_method(LIBSSH2_SESSION* session, int method_type) {
    const char* method = libssh2_session_methods(session, method_type);
    return method ? std::string(method) : "<not negotiated>";
}

int main(int argc, char* argv[]) {
    Config config;
    std::string config_path = parse_config_path(argc, argv);
    if (config_path.empty()) {
        const char* env_config = std::getenv("SYPHON_CONFIG");
        if (env_config) {
            config_path = env_config;
        }
    }

    if (!config_path.empty()) {
        std::string config_error;
        if (!parse_config_file(config_path, config, config_error)) {
            error_log(config_error);
            return 1;
        }
    }

    const char* env_debug = std::getenv("SYPHON_DEBUG");
    if (env_debug && std::string(env_debug) == "1") {
        config.debug = true;
    }

    if (!parse_arguments(argc, argv, config)) {
        print_usage(argv[0]);
        return 1;
    }

    const char* env_log_file = std::getenv("SYPHON_LOG_FILE");
    if (env_log_file && config.log_file.empty()) {
        config.log_file = env_log_file;
    }

    if (!config.log_file.empty()) {
        std::string log_error;
        if (!set_log_file(config.log_file, log_error)) {
            std::cerr << log_error << "\n";
            return 1;
        }
    }

    set_debug_enabled(config.debug);
    if (config.debug) {
        debug_log("Debug mode enabled");
    }

    if (config.debug) {
        debug_log("SSH host: " + config.ssh_host + ":" + std::to_string(config.ssh_port));
        debug_log("SSH user: " + config.ssh_user);
        debug_log("Private key path: " + config.ssh_private_key);
        debug_log("Public key path: " + config.ssh_public_key);
        debug_log("Remote bind address: " + config.remote_bind_host + ":" + std::to_string(config.remote_bind_port));
    }

    std::string private_key_error;
    if (!is_file_readable(config.ssh_private_key, private_key_error)) {
        error_log("Private key file not readable: " + config.ssh_private_key + ": " + private_key_error);
        return 1;
    }
    std::string public_key_error;
    if (!is_file_readable(config.ssh_public_key, public_key_error)) {
        error_log("Public key file not readable: " + config.ssh_public_key + ": " + public_key_error);
        return 1;
    }
    if (config.debug) {
        debug_log("Private key file readable: " + config.ssh_private_key);
        debug_log("Public key file readable: " + config.ssh_public_key);
        if (!config.log_file.empty()) {
            debug_log("Log file: " + config.log_file);
        }
    }

    info_log(std::string("libssh2 version: ") + libssh2_version(0));

    if (!init_sockets()) {
        error_log("Failed to initialize socket layer.");
        return 1;
    }

    std::signal(SIGINT, signal_handler);
    std::signal(SIGTERM, signal_handler);

    if (libssh2_init(0) != 0) {
        error_log("libssh2 initialization failed.");
        cleanup_sockets();
        return 1;
    }

    std::string connect_error;
    socket_t sock = tcp_connect(config.ssh_host, config.ssh_port, connect_error);
    if (sock == INVALID_SOCKET_FD) {
        error_log("Unable to connect to " + config.ssh_host + ":" + std::to_string(config.ssh_port) + ": " + connect_error);
        libssh2_exit();
        cleanup_sockets();
        return 1;
    }

    LIBSSH2_SESSION* session = libssh2_session_init_ex(NULL, NULL, NULL, NULL);
    if (!session) {
        error_log("Could not initialize SSH session.");
        close_socket(sock);
        libssh2_exit();
        cleanup_sockets();
        return 1;
    }

    if (config.debug) {
        libssh2_trace(session, LIBSSH2_TRACE_CONN | LIBSSH2_TRACE_KEX | LIBSSH2_TRACE_TRANS | LIBSSH2_TRACE_AUTH | LIBSSH2_TRACE_SOCKET);
        int trace_rc = libssh2_trace_sethandler(session, nullptr, libssh2_trace_callback);
        if (trace_rc != 0) {
            debug_log("Failed to set libssh2 trace handler: " + std::to_string(trace_rc));
        }
        debug_log("libssh2 internal trace enabled");
        debug_log(std::string("Supported KEX methods: ") + format_supported_algs(session, LIBSSH2_METHOD_KEX));
        debug_log(std::string("Supported hostkey methods: ") + format_supported_algs(session, LIBSSH2_METHOD_HOSTKEY));
        debug_log(std::string("Supported client-to-server cipher methods: ") + format_supported_algs(session, LIBSSH2_METHOD_CRYPT_CS));
        debug_log(std::string("Supported server-to-client cipher methods: ") + format_supported_algs(session, LIBSSH2_METHOD_CRYPT_SC));
        debug_log(std::string("Supported client-to-server MAC methods: ") + format_supported_algs(session, LIBSSH2_METHOD_MAC_CS));
        debug_log(std::string("Supported server-to-client MAC methods: ") + format_supported_algs(session, LIBSSH2_METHOD_MAC_SC));
        debug_log(std::string("Supported client-to-server compression methods: ") + format_supported_algs(session, LIBSSH2_METHOD_COMP_CS));
        debug_log(std::string("Supported server-to-client compression methods: ") + format_supported_algs(session, LIBSSH2_METHOD_COMP_SC));
    }

    libssh2_session_set_blocking(session, 1);
    if (config.debug) {
        debug_log("SSH session set to blocking mode for handshake");
        debug_log("Starting SSH handshake");
    }
    int handshake_rc = libssh2_session_handshake(session, sock);
    if (config.debug) {
        debug_log("SSH handshake returned: " + std::to_string(handshake_rc));
    }
    if (config.debug && handshake_rc == 0) {
        debug_log(std::string("Negotiated KEX: ") + format_negotiated_method(session, LIBSSH2_METHOD_KEX));
        debug_log(std::string("Negotiated hostkey: ") + format_negotiated_method(session, LIBSSH2_METHOD_HOSTKEY));
        debug_log(std::string("Negotiated cipher (c->s): ") + format_negotiated_method(session, LIBSSH2_METHOD_CRYPT_CS));
        debug_log(std::string("Negotiated cipher (s->c): ") + format_negotiated_method(session, LIBSSH2_METHOD_CRYPT_SC));
    }
    if (handshake_rc != 0) {
        error_log("SSH handshake failed: " + get_last_libssh2_error(session, handshake_rc));
        libssh2_session_disconnect(session, "Normal Shutdown");
        libssh2_session_free(session);
        close_socket(sock);
        libssh2_exit();
        cleanup_sockets();
        return 1;
    }

    if (config.debug) {
        debug_log("Attempting public key authentication with private key: " + config.ssh_private_key + " and public key: " + config.ssh_public_key);
        debug_log(std::string("Passphrase provided: ") + (config.ssh_key_passphrase.empty() ? "no" : "yes"));
    }
    if (libssh2_userauth_publickey_fromfile(session,
                                            config.ssh_user.c_str(),
                                            config.ssh_public_key.c_str(),
                                            config.ssh_private_key.c_str(),
                                            config.ssh_key_passphrase.empty() ? nullptr : config.ssh_key_passphrase.c_str()) != 0) {
        error_log("SSH public key authentication failed: " + get_last_libssh2_error(session, -1));
        libssh2_session_disconnect(session, "Normal Shutdown");
        libssh2_session_free(session);
        close_socket(sock);
        libssh2_exit();
        cleanup_sockets();
        return 1;
    }

    if (config.verbose) {
        std::cout << "Connected to " << config.ssh_host << " as " << config.ssh_user << ".\n";
    }

    int bound_port = 0;
    debug_log("Requesting remote port forwarding on " + config.remote_bind_host + ":" + std::to_string(config.remote_bind_port));
    LIBSSH2_LISTENER* listener;
    {
        std::lock_guard<std::mutex> lock(g_libssh2_mutex);
        libssh2_session_set_blocking(session, 1);
        listener = libssh2_channel_forward_listen_ex(session,
                                                   config.remote_bind_host.c_str(),
                                                   config.remote_bind_port,
                                                   &bound_port,
                                                   16);
        libssh2_session_set_blocking(session, 0);
    }
    if (!listener) {
        error_log("Failed to request remote port forwarding: " + get_last_libssh2_error(session, -1));
        libssh2_session_disconnect(session, "Normal Shutdown");
        libssh2_session_free(session);
        close_socket(sock);
        libssh2_exit();
        cleanup_sockets();
        return 1;
    }

    info_log("Remote SOCKS proxy listening on " + config.ssh_host + ":" + std::to_string(bound_port));
    info_log("Use the SSH server as a SOCKS5 endpoint: " + config.ssh_host + ":" + std::to_string(bound_port));

    std::vector<std::thread> workers;
    workers.reserve(16);

    while (g_running) {
        LIBSSH2_CHANNEL* channel;
        {
            std::lock_guard<std::mutex> lock(g_libssh2_mutex);
            channel = libssh2_channel_forward_accept(listener);
        }
        if (!channel) {
            if (!g_running) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            continue;
        }

        debug_log("Accepted forwarded channel");
        workers.emplace_back([channel]() {
            handle_socks5_channel(channel);
            libssh2_channel_free(channel);
        });
    }

    {
        std::lock_guard<std::mutex> lock(g_libssh2_mutex);
        libssh2_channel_forward_cancel(listener);
    }
    for (auto& worker : workers) {
        if (worker.joinable()) {
            worker.join();
        }
    }

    libssh2_session_disconnect(session, "Normal Shutdown");
    libssh2_session_free(session);
    close_socket(sock);
    libssh2_exit();
    cleanup_sockets();
    return 0;
}
