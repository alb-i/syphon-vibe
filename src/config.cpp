#include "config.h"
#include "log.h"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>

namespace {

static std::string trim(const std::string& value) {
    size_t first = 0;
    while (first < value.size() && std::isspace(static_cast<unsigned char>(value[first]))) {
        first++;
    }
    size_t last = value.size();
    while (last > first && std::isspace(static_cast<unsigned char>(value[last - 1]))) {
        last--;
    }
    return value.substr(first, last - first);
}

static bool parse_bool(const std::string& value) {
    std::string lower;
    lower.reserve(value.size());
    for (char c : value) {
        lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    return lower == "1" || lower == "true" || lower == "yes" || lower == "on";
}

} // namespace

bool parse_config_file(const std::string& path, Config& config, std::string& error) {
    std::ifstream file(path);
    if (!file) {
        error = "Could not open config file: " + path;
        return false;
    }

    std::string line;
    int line_no = 0;
    while (std::getline(file, line)) {
        line_no++;
        size_t comment_pos = line.find_first_of("#;");
        if (comment_pos != std::string::npos) {
            line = line.substr(0, comment_pos);
        }

        line = trim(line);
        if (line.empty()) {
            continue;
        }

        size_t separator = line.find('=');
        if (separator == std::string::npos) {
            continue;
        }

        std::string key = trim(line.substr(0, separator));
        std::string value = trim(line.substr(separator + 1));
        if (value.size() >= 2 && ((value.front() == '"' && value.back() == '"') || (value.front() == '\'' && value.back() == '\''))) {
            value = value.substr(1, value.size() - 2);
        }

        if (key == "host") {
            config.ssh_host = value;
        } else if (key == "user") {
            config.ssh_user = value;
        } else if (key == "key") {
            config.ssh_private_key = value;
        } else if (key == "pubkey") {
            config.ssh_public_key = value;
        } else if (key == "passphrase") {
            config.ssh_key_passphrase = value;
        } else if (key == "ssh_port") {
            try {
                config.ssh_port = std::stoi(value);
            } catch (...) {
                error = "Invalid ssh_port value on line " + std::to_string(line_no);
                return false;
            }
        } else if (key == "remote_port") {
            try {
                config.remote_bind_port = std::stoi(value);
            } catch (...) {
                error = "Invalid remote_port value on line " + std::to_string(line_no);
                return false;
            }
        } else if (key == "bind_host") {
            config.remote_bind_host = value;
        } else if (key == "verbose") {
            config.verbose = parse_bool(value);
        } else if (key == "debug") {
            config.debug = parse_bool(value);
        } else if (key == "log_file") {
            config.log_file = value;
        } else if (key == "auto_reconnect") {
            config.auto_reconnect = parse_bool(value);
        } else if (key == "reconnect_delay_ms") {
            try {
                config.reconnect_delay_ms = std::stoi(value);
            } catch (...) {
                error = "Invalid reconnect_delay_ms value on line " + std::to_string(line_no);
                return false;
            }
        } else if (key == "max_connections") {
            try {
                config.max_connections = std::stoi(value);
            } catch (...) {
                error = "Invalid max_connections value on line " + std::to_string(line_no);
                return false;
            }
        }
    }

    return true;
}

std::string parse_config_path(int argc, char* argv[]) {
    for (int i = 1; i < argc; ++i) {
        if (std::string(argv[i]) == "--config" && i + 1 < argc) {
            return argv[i + 1];
        }
    }
    return {};
}

bool parse_arguments(int argc, char* argv[], Config& config) {
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--config" && i + 1 < argc) {
            i++; // configuration path handled elsewhere
        } else if (arg == "--host" && i + 1 < argc) {
            config.ssh_host = argv[++i];
        } else if (arg == "--user" && i + 1 < argc) {
            config.ssh_user = argv[++i];
        } else if (arg == "--key" && i + 1 < argc) {
            config.ssh_private_key = argv[++i];
        } else if (arg == "--pubkey" && i + 1 < argc) {
            config.ssh_public_key = argv[++i];
        } else if (arg == "--passphrase" && i + 1 < argc) {
            config.ssh_key_passphrase = argv[++i];
        } else if (arg == "--log-file" && i + 1 < argc) {
            config.log_file = argv[++i];
        } else if (arg == "--remote-port" && i + 1 < argc) {
            try {
                config.remote_bind_port = std::stoi(argv[++i]);
            } catch (...) {
                error_log("Invalid --remote-port value");
                return false;
            }
        } else if (arg == "--ssh-port" && i + 1 < argc) {
            try {
                config.ssh_port = std::stoi(argv[++i]);
            } catch (...) {
                error_log("Invalid --ssh-port value");
                return false;
            }
        } else if (arg == "--bind-host" && i + 1 < argc) {
            config.remote_bind_host = argv[++i];
        } else if (arg == "--verbose") {
            config.verbose = true;
        } else if (arg == "--debug") {
            config.debug = true;
        } else if (arg == "--no-reconnect") {
            config.auto_reconnect = false;
        } else if (arg == "--reconnect-delay-ms" && i + 1 < argc) {
            try {
                config.reconnect_delay_ms = std::stoi(argv[++i]);
            } catch (...) {
                error_log("Invalid --reconnect-delay-ms value");
                return false;
            }
        } else if (arg == "--max-connections" && i + 1 < argc) {
            try {
                config.max_connections = std::stoi(argv[++i]);
            } catch (...) {
                error_log("Invalid --max-connections value");
                return false;
            }
        } else if (arg == "--help" || arg == "-h") {
            return false;
        } else {
            error_log("Unknown option: " + arg);
            return false;
        }
    }

    if (config.ssh_host.empty() || config.ssh_user.empty() || config.ssh_private_key.empty()) {
        return false;
    }

    if (config.ssh_public_key.empty()) {
        config.ssh_public_key = config.ssh_private_key + ".pub";
    }

    if (config.reconnect_delay_ms < 100) {
        config.reconnect_delay_ms = 100;
    }

    if (config.ssh_port < 1 || config.ssh_port > 65535) {
        error_log("ssh_port must be between 1 and 65535");
        return false;
    }
    if (config.remote_bind_port < 1 || config.remote_bind_port > 65535) {
        error_log("remote_port must be between 1 and 65535");
        return false;
    }
    if (config.max_connections < 1) {
        error_log("max_connections must be at least 1");
        return false;
    }

    return true;
}

void print_usage(const char* program_name) {
    std::ostringstream usage;
    usage << "Usage: " << program_name << " --host HOST --user USER --key PRIVATE_KEY [options]\n"
          << "Options:\n"
          << "  --config FILE           Path to a config file with key=value pairs\n"
          << "  --host HOST             SSH server host\n"
          << "  --ssh-port PORT         SSH server port (default 22)\n"
          << "  --user USER             SSH username\n"
          << "  --key PRIVATE_KEY       Path to the private key file\n"
          << "  --pubkey PUBLIC_KEY     Path to the public key file (default: PRIVATE_KEY.pub)\n"
          << "  --passphrase PASSPHRASE Private key passphrase if needed\n"
          << "  --log-file FILE         Write all logs to the given file\n"
          << "  --remote-port PORT      Remote SOCKS proxy port on the SSH server (default 1080)\n"
          << "  --bind-host ADDRESS     Remote bind address for the forwarded port (default 0.0.0.0)\n"
          << "  --verbose               Print high-level progress logs\n"
          << "  --debug                 Enable debug logging for troubleshooting\n"
          << "  --no-reconnect          Exit when the SSH session is lost (reconnect is on by default)\n"
          << "  --reconnect-delay-ms MS Delay before reconnecting after a disconnect (default 2000)\n"
          << "  --max-connections N     Maximum number of concurrent SOCKS connections (default 8192)\n"
          << "  --help, -h              Show this message\n"
          << "Environment:\n"
          << "  SYPHON_CONFIG           Path to a config file if --config is not supplied\n"
          << "  SYPHON_DEBUG            Enable debug logging when set to 1 or true\n";
    info_log(usage.str());
}
