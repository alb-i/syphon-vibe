#pragma once

#include <cstddef>
#include <functional>

// Start the bottom-of-terminal status bar. Safe to call when stderr is not a
// TTY (the call becomes a no-op). The supplied callback is invoked from the
// status thread to obtain the current active connection count.
void status_start(std::function<std::size_t()> active_getter, std::size_t max_connections);

// Tear down the status bar, restoring the terminal scroll region.
void status_stop();

// Record that a new SOCKS connection successfully completed its handshake
// (i.e. the proxy started forwarding traffic).
void status_record_success();

// Record that a connection attempt failed (handshake error, malformed input,
// upstream connect failure, etc.). Failures within the most recent 90 seconds
// are shown in the status bar along with their ratio against successes.
void status_record_error();
