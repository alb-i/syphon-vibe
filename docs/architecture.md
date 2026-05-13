# syphon Architecture

## Overview

`syphon` is a portable SSH-based SOCKS proxy forwarding service.
It connects to a configured SSH server, authenticates with public-key auth, requests a remote forwarded port, and handles SOCKS5 client connections on the remote side.

## Module layout

- `src/main.cpp`
  - Program entry point
  - Configuration loading and argument parsing
  - SSH session setup and session lifecycle management
  - Remote port forwarding loop and thread orchestration

- `src/config.h` / `src/config.cpp`
  - `Config` data model
  - `--config` file parsing
  - command-line argument parsing
  - user-facing usage output

- `src/log.h` / `src/log.cpp`
  - Thread-safe debug logging
  - Runtime debug mode enable/disable

- `src/network.h` / `src/network.cpp`
  - Platform socket abstraction for Linux and Windows
  - TCP connect helpers
  - send-all helper for blocking socket writes
  - socket non-blocking control

- `src/ssh.h` / `src/ssh.cpp`
  - `libssh2` error handling helpers
  - safe SSH channel read/write wrappers

- `src/socks.h` / `src/socks.cpp`
  - SOCKS5 protocol handling
  - connection acceptance and request parsing
  - remote socket proxy pumping

## Data flow

1. `main()` loads configuration from command line, config file, or environment.
2. `network` initializes sockets and opens a TCP connection to the SSH server.
3. `libssh2` authenticates and requests remote port forwarding.
4. For each forwarded channel, a worker thread runs `handle_socks5_channel()`.
5. `handle_socks5_channel()` parses SOCKS5 metadata, connects to the target host, and proxies traffic.
6. `pump_channel_to_socket()` shuttles data between the SSH channel and the remote TCP socket.

## Build layout

- `CMakeLists.txt` now builds multiple source files:
  - `src/main.cpp`
  - `src/config.cpp`
  - `src/log.cpp`
  - `src/network.cpp`
  - `src/ssh.cpp`
  - `src/socks.cpp`

## Notes

- Debug output is enabled with `--debug` or `SYPHON_DEBUG=1`.
- High-level logs are enabled with `--verbose`.
- The project supports Linux native build and Windows cross-compilation via MinGW.
