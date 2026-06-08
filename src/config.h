#pragma once

#include <string>

struct Config {
    std::string ssh_host;
    std::string ssh_user;
    std::string ssh_private_key;
    std::string ssh_public_key;
    std::string ssh_key_passphrase;
    std::string log_file;
    std::string remote_bind_host = "0.0.0.0";
    int ssh_port = 22;
    int remote_bind_port = 1080;
    bool verbose = false;
    bool debug = false;
    bool auto_reconnect = true;
    int reconnect_delay_ms = 2000;
    int max_connections = 8192;
};

bool parse_config_file(const std::string& path, Config& config, std::string& error);
std::string parse_config_path(int argc, char* argv[]);
bool parse_arguments(int argc, char* argv[], Config& config);
void print_usage(const char* program_name);
