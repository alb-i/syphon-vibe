#pragma once

#include <libssh2.h>
#include "network.h"

bool send_socks5_reply(LIBSSH2_CHANNEL* channel, uint8_t reply, uint8_t atyp);
bool pump_channel_to_socket(LIBSSH2_CHANNEL* channel, socket_t remote_socket);
bool handle_socks5_channel(LIBSSH2_CHANNEL* channel);
