// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#ifndef DSD_NEO_INCLUDE_DSD_NEO_IO_UDP_SOCKET_CONNECT_H_H
#define DSD_NEO_INCLUDE_DSD_NEO_IO_UDP_SOCKET_CONNECT_H_H

#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/state_fwd.h>

#ifdef __cplusplus
extern "C" {
#endif

int udp_socket_connect(dsd_opts* opts, dsd_state* state);
int udp_socket_connectA(dsd_opts* opts, dsd_state* state);

/**
 * @brief Point the UDP audio output at @p host:@p port, the digital audio there and the analog audio on port + 2, for a
 * running session's output change. The host is resolved once and both sockets are made before anything changes: a
 * host that does not resolve, a port with no port + 2 (above 65533), a host name too long for the options or a socket
 * that cannot be made returns -1 with the sockets, the destinations and the options as they were, so the output sends
 * where it did. On success the old sockets are closed, the new ones and their destinations installed, the send reports
 * reset, and udp_hostname / udp_portno set. Decoder thread only.
 */
int udp_audio_retarget(dsd_opts* opts, const char* host, int port);

#ifdef __cplusplus
}
#endif
#endif /* DSD_NEO_INCLUDE_DSD_NEO_IO_UDP_SOCKET_CONNECT_H_H */
