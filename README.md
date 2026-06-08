# syphon

A small portable C++ project that connects to an SSH server using public-key authentication, requests a remote port forward, and exposes a SOCKS5 proxy endpoint on the remote machine. Technically, you can achieve the same functionality with any standard ssh command line client. But this is more fun and probably less safe.

## AI Disclosure

The whole project has been created using AI coding agents.

## Features

- SSH connection using configured user, host, and private key
- Remote port forwarding via SSH
- SOCKS5 proxy handler running inside the program
- Automatic SSH reconnect when the session is lost (disable with `--no-reconnect`)
- Modular source layout with config, network, SSH, and socks modules
- Linux build with optional Windows cross-compilation via MinGW

## Build

### Linux

```bash
mkdir -p build
cd build
cmake ..
cmake --build .
```

### Windows executable via MinGW

```bash
mkdir -p build-windows
cd build-windows
cmake -DCMAKE_TOOLCHAIN_FILE=../toolchains/mingw-w64.cmake ..
cmake --build .
```

Note: A cross-compiled Windows executable requires a MinGW toolchain and a Windows build of `libssh2` available in the toolchain environment.

For architecture and module layout details, see `docs/architecture.md`.

### Debian cross-toolchain install

On Debian/Ubuntu, you can install the required cross compilation toolchain and build the MinGW libssh2 dependency using:

```bash
./install-cross-toolchain.sh
```

## Usage

```bash
./syphon --host <ssh-host> --user <ssh-user> --key ~/.ssh/id_rsa --remote-port 1080
```

### Config file

You can also provide a config file with `--config config.ini` or via the `SYPHON_CONFIG` environment variable.

Example config file:

```ini
host=example.com
user=alice
key=/home/alice/.ssh/id_rsa
remote_port=1080
ssh_port=22
bind_host=0.0.0.0
verbose=true
```

Command-line flags override config-file settings.

By default, syphon reconnects to the SSH server after a dropped session. Use `--no-reconnect` to exit instead, or set `reconnect_delay_ms` in the config file / `--reconnect-delay-ms` to control the pause between attempts.

You can also enable debug logging with `--debug` or by setting `SYPHON_DEBUG=1`.

The program will bind a SOCKS5 proxy port on the remote SSH server and forward remote connections through the SSH tunnel back to the local proxy implementation.

## Example

```bash
./syphon --host example.com --user alice --key ~/.ssh/id_rsa --remote-port 1080
```

Then point a remote SOCKS5 client at `example.com:1080`.
