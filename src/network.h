#pragma once

#include <string>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
using socket_t = SOCKET;
const SOCKET INVALID_SOCKET_FD = INVALID_SOCKET;
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
using socket_t = int;
const int INVALID_SOCKET_FD = -1;
#endif

bool init_sockets();
void cleanup_sockets();
void close_socket(socket_t sock);
bool set_nonblocking(socket_t sock, bool nonblocking);
std::string format_socket_error();
int get_socket_error();
bool socket_error_would_block(int err);
bool socket_error_is_disconnect(int err);
socket_t tcp_connect(const std::string& host, int port, std::string& error);
bool tcp_send_all(socket_t sock, const void* data, size_t size);
