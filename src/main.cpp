#include "config.h"
#include "log.h"
#include "network.h"
#include "ssh.h"
#include "shutdown.h"
#include "socks.h"
#include "status.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#ifndef _WIN32
#include <pthread.h>
#endif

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

static void configure_session_tracing(LIBSSH2_SESSION* session) {
    libssh2_trace(session, LIBSSH2_TRACE_CONN | LIBSSH2_TRACE_KEX | LIBSSH2_TRACE_TRANS | LIBSSH2_TRACE_AUTH | LIBSSH2_TRACE_SOCKET);
    const int trace_rc = libssh2_trace_sethandler(session, nullptr, libssh2_trace_callback);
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

namespace {
constexpr size_t kDefaultMaxConcurrentWorkers = 8192;
constexpr int kAcceptPollTimeoutMs = 100;
constexpr int kListenerQueueDepth = 256;
std::atomic<size_t> g_max_concurrent_workers{kDefaultMaxConcurrentWorkers};

struct SshConnection {
    socket_t sock = INVALID_SOCKET_FD;
    LIBSSH2_SESSION* session = nullptr;
    LIBSSH2_LISTENER* listener = nullptr;
    int bound_port = 0;
};

std::atomic<size_t> g_active_workers{0};
std::mutex g_workers_mutex;
std::condition_variable g_workers_cv;

void worker_started() {
    g_active_workers.fetch_add(1, std::memory_order_acq_rel);
}

void worker_finished() {
    {
        std::lock_guard<std::mutex> lock(g_workers_mutex);
        g_active_workers.fetch_sub(1, std::memory_order_acq_rel);
    }
    g_workers_cv.notify_all();
}

// Returns true when a worker slot is free, false if shutdown was requested.
bool wait_for_worker_slot() {
    std::unique_lock<std::mutex> lock(g_workers_mutex);
    while (g_running &&
           g_active_workers.load(std::memory_order_acquire) >=
               g_max_concurrent_workers.load(std::memory_order_acquire)) {
        g_workers_cv.wait_for(lock, std::chrono::milliseconds(100));
    }
    return g_running != 0;
}

void wait_for_all_workers() {
    std::unique_lock<std::mutex> lock(g_workers_mutex);
    while (g_active_workers.load(std::memory_order_acquire) > 0) {
        g_workers_cv.wait_for(lock, std::chrono::milliseconds(100));
    }
}

// Spawn a worker with a deliberately small stack. The pump loop only needs a
// few kilobytes; the default per-thread stack (8 MB on glibc, 1 MB on MinGW)
// makes thousands of concurrent workers reserve a lot of virtual memory.
bool spawn_worker(std::function<void()> task) {
    constexpr size_t kWorkerStackSize = 256 * 1024;  // 256 KiB
#ifdef _WIN32
    (void)kWorkerStackSize;
    try {
        std::thread(std::move(task)).detach();
        return true;
    } catch (const std::system_error& e) {
        error_log(std::string("spawn_worker: std::thread failed: ") + e.what());
        return false;
    }
#else
    auto* heap_task = new (std::nothrow) std::function<void()>(std::move(task));
    if (!heap_task) {
        return false;
    }
    pthread_attr_t attr;
    if (pthread_attr_init(&attr) != 0) {
        delete heap_task;
        return false;
    }
    pthread_attr_setstacksize(&attr, kWorkerStackSize);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_t tid;
    const int rc = pthread_create(
        &tid, &attr,
        [](void* arg) -> void* {
            auto* fn = static_cast<std::function<void()>*>(arg);
            (*fn)();
            delete fn;
            return nullptr;
        },
        heap_task);
    pthread_attr_destroy(&attr);
    if (rc != 0) {
        error_log("spawn_worker: pthread_create failed with code " + std::to_string(rc));
        delete heap_task;
        return false;
    }
    return true;
#endif
}

void interruptible_sleep(int delay_ms) {
    constexpr int kStepMs = 100;
    while (delay_ms > 0 && g_running) {
        const int chunk = delay_ms < kStepMs ? delay_ms : kStepMs;
        std::this_thread::sleep_for(std::chrono::milliseconds(chunk));
        delay_ms -= chunk;
    }
}

void teardown_ssh_connection(SshConnection& conn) {
    if (conn.listener) {
        std::lock_guard<std::mutex> lock(g_libssh2_mutex);
        libssh2_channel_forward_cancel(conn.listener);
        conn.listener = nullptr;
    }
    if (conn.session) {
        std::lock_guard<std::mutex> lock(g_libssh2_mutex);
        libssh2_session_disconnect(conn.session, "Normal Shutdown");
        libssh2_session_free(conn.session);
        conn.session = nullptr;
    }
    close_socket(conn.sock);
    conn.sock = INVALID_SOCKET_FD;
    conn.bound_port = 0;
}

}  // namespace

static bool establish_ssh_connection(const Config& config, SshConnection& conn, std::string& error, bool& permanent_failure) {
    permanent_failure = false;
    teardown_ssh_connection(conn);

    std::string connect_error;
    conn.sock = tcp_connect(config.ssh_host, config.ssh_port, connect_error);
    if (conn.sock == INVALID_SOCKET_FD) {
        error = "Unable to connect to " + config.ssh_host + ":" + std::to_string(config.ssh_port) + ": " + connect_error;
        return false;
    }

    conn.session = libssh2_session_init_ex(nullptr, nullptr, nullptr, nullptr);
    if (!conn.session) {
        error = "Could not initialize SSH session.";
        teardown_ssh_connection(conn);
        return false;
    }

    if (config.debug) {
        configure_session_tracing(conn.session);
    }

    libssh2_session_set_blocking(conn.session, 1);
    if (config.debug) {
        debug_log("SSH session set to blocking mode for handshake");
        debug_log("Starting SSH handshake");
    }

    const int handshake_rc = libssh2_session_handshake(conn.session, conn.sock);
    if (config.debug) {
        debug_log("SSH handshake returned: " + std::to_string(handshake_rc));
    }
    if (config.debug && handshake_rc == 0) {
        debug_log(std::string("Negotiated KEX: ") + format_negotiated_method(conn.session, LIBSSH2_METHOD_KEX));
        debug_log(std::string("Negotiated hostkey: ") + format_negotiated_method(conn.session, LIBSSH2_METHOD_HOSTKEY));
        debug_log(std::string("Negotiated cipher (c->s): ") + format_negotiated_method(conn.session, LIBSSH2_METHOD_CRYPT_CS));
        debug_log(std::string("Negotiated cipher (s->c): ") + format_negotiated_method(conn.session, LIBSSH2_METHOD_CRYPT_SC));
    }
    if (handshake_rc != 0) {
        error = "SSH handshake failed: " + get_last_libssh2_error(conn.session, handshake_rc);
        teardown_ssh_connection(conn);
        return false;
    }

    if (config.debug) {
        debug_log("Attempting public key authentication with private key: " + config.ssh_private_key +
                  " and public key: " + config.ssh_public_key);
        debug_log(std::string("Passphrase provided: ") + (config.ssh_key_passphrase.empty() ? "no" : "yes"));
    }
    if (libssh2_userauth_publickey_fromfile(conn.session,
                                            config.ssh_user.c_str(),
                                            config.ssh_public_key.c_str(),
                                            config.ssh_private_key.c_str(),
                                            config.ssh_key_passphrase.empty() ? nullptr : config.ssh_key_passphrase.c_str()) != 0) {
        error = "SSH public key authentication failed: " + get_last_libssh2_error(conn.session, -1);
        permanent_failure = true;
        teardown_ssh_connection(conn);
        return false;
    }

    if (config.verbose) {
        std::cout << "Connected to " << config.ssh_host << " as " << config.ssh_user << ".\n";
    }

    ssh_enable_keepalive(conn.session);

    debug_log("Requesting remote port forwarding on " + config.remote_bind_host + ":" +
              std::to_string(config.remote_bind_port));
    {
        std::lock_guard<std::mutex> lock(g_libssh2_mutex);
        libssh2_session_set_blocking(conn.session, 1);
        conn.listener = libssh2_channel_forward_listen_ex(conn.session,
                                                          config.remote_bind_host.c_str(),
                                                          config.remote_bind_port,
                                                          &conn.bound_port,
                                                          kListenerQueueDepth);
        libssh2_session_set_blocking(conn.session, 0);
    }
    if (!conn.listener) {
        error = "Failed to request remote port forwarding: " + get_last_libssh2_error(conn.session, -1);
        teardown_ssh_connection(conn);
        return false;
    }

    return true;
}

static bool run_forward_accept_loop(const Config& config, SshConnection& conn) {
    (void)config;
    while (g_running) {
        if (!wait_for_worker_slot()) {
            return false;
        }

        LIBSSH2_CHANNEL* channel;
        {
            std::lock_guard<std::mutex> lock(g_libssh2_mutex);
            channel = libssh2_channel_forward_accept(conn.listener);
        }
        if (!channel) {
            if (!g_running) {
                return false;
            }

            const int accept_errno = ssh_session_last_errno(conn.session);
            if (!ssh_is_transient_error(accept_errno)) {
                const std::string message = get_last_libssh2_error(conn.session, accept_errno);
                if (ssh_is_fatal_session_error(accept_errno)) {
                    error_log("SSH session lost while accepting forwarded connections: " + message);
                    return true;
                }
                debug_log("forward_accept returned no channel: " + message);
            }

            ssh_wait_session(conn.sock, conn.session, kAcceptPollTimeoutMs);
            continue;
        }

        debug_log("Accepted forwarded channel (active workers=" +
                  std::to_string(g_active_workers.load(std::memory_order_acquire) + 1) + ")");
        worker_started();
        const bool spawned = spawn_worker([channel]() {
            // handle_socks5_channel records success/error in the status
            // window itself; success ticks once the SOCKS handshake completes
            // so long-lived connections show up immediately.
            handle_socks5_channel(channel);
            ssh_free_channel(channel);
            worker_finished();
        });
        if (!spawned) {
            error_log("Failed to spawn worker thread; closing channel");
            ssh_close_channel(channel);
            ssh_free_channel(channel);
            status_record_error();
            worker_finished();
        }
    }

    return false;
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
        debug_log(std::string("Auto reconnect: ") + (config.auto_reconnect ? "enabled" : "disabled"));
        debug_log("Reconnect delay (ms): " + std::to_string(config.reconnect_delay_ms));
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
    if (config.auto_reconnect) {
        info_log("Automatic SSH reconnect is enabled.");
    }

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

    g_max_concurrent_workers.store(static_cast<size_t>(config.max_connections),
                                   std::memory_order_release);
    info_log("Maximum concurrent connections: " + std::to_string(config.max_connections));

    status_start([] { return g_active_workers.load(std::memory_order_acquire); },
                 static_cast<std::size_t>(config.max_connections));

    SshConnection conn;
    bool had_successful_connection = false;
    int exit_code = 0;

    while (g_running) {
        std::string connect_error;
        bool permanent_failure = false;
        if (!establish_ssh_connection(config, conn, connect_error, permanent_failure)) {
            error_log(connect_error);
            if (permanent_failure || !config.auto_reconnect) {
                exit_code = 1;
                break;
            }
            info_log("Retrying SSH connection in " + std::to_string(config.reconnect_delay_ms) + " ms...");
            interruptible_sleep(config.reconnect_delay_ms);
            continue;
        }

        had_successful_connection = true;
        info_log("Remote SOCKS proxy listening on " + config.ssh_host + ":" + std::to_string(conn.bound_port));
        info_log("Use the SSH server as a SOCKS5 endpoint: " + config.ssh_host + ":" + std::to_string(conn.bound_port));

        const bool session_lost = run_forward_accept_loop(config, conn);
        // Workers hold raw pointers into the SSH session; we must wait for them
        // to finish before tearing the session down to avoid use-after-free.
        wait_for_all_workers();
        teardown_ssh_connection(conn);

        if (!g_running) {
            break;
        }
        if (!session_lost) {
            break;
        }
        if (!config.auto_reconnect) {
            exit_code = 1;
            break;
        }

        info_log("Reconnecting to " + config.ssh_host + ":" + std::to_string(config.ssh_port) + " in " +
                 std::to_string(config.reconnect_delay_ms) + " ms...");
        interruptible_sleep(config.reconnect_delay_ms);
    }

    status_stop();

    libssh2_exit();
    cleanup_sockets();

    if (exit_code == 0 && !had_successful_connection) {
        exit_code = 1;
    }
    return exit_code;
}
