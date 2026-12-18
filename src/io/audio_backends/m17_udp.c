// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <dsd-neo/core/constants.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/io/m17_udp.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/platform/sockets.h>
#include <dsd-neo/runtime/log.h>
#if !DSD_PLATFORM_WIN_NATIVE
#include <netinet/in.h>
#endif
#include <stddef.h>
#if !DSD_PLATFORM_WIN_NATIVE
#include <sys/socket.h>
#endif
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"

static struct sockaddr_in addressM17;

/* The failures are logged as errors (issue #1023), so the terminal UI, which hides stderr while it runs, shows them
   once it closes. */
int
udp_socket_connectM17(dsd_opts* opts, dsd_state* state) {
    UNUSED(state);

    int err = 0;
    opts->m17_udp_sock = dsd_socket_create(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (opts->m17_udp_sock == DSD_INVALID_SOCKET) {
        LOG_ERROR(" UDP Socket Error\n");
        return -1;
    }

    // Don't think this is needed, but doesn't seem to hurt to keep it here either
    int broadcastEnable = 1;
    err =
        dsd_socket_setsockopt(opts->m17_udp_sock, SOL_SOCKET, SO_BROADCAST, &broadcastEnable, sizeof(broadcastEnable));
    if (err != 0) {
        LOG_ERROR(" UDP Broadcast Set Error %d\n", err);
        dsd_socket_close(opts->m17_udp_sock);
        opts->m17_udp_sock = DSD_INVALID_SOCKET;
        return err;
    }

    DSD_MEMSET((char*)&addressM17, 0, sizeof(addressM17));
    addressM17.sin_family = AF_INET;
    if (dsd_socket_resolve(opts->m17_hostname, opts->m17_portno, &addressM17) != 0) {
        LOG_ERROR(" UDP address resolve error for %s\n", opts->m17_hostname);
        dsd_socket_close(opts->m17_udp_sock);
        opts->m17_udp_sock = DSD_INVALID_SOCKET;
        return -1;
    }

    return 0;
}

int
m17_socket_blaster(const dsd_opts* opts, dsd_state* state, size_t nsam, const void* data) {
    UNUSED(state);
    int err = 0;

    //See notes in m17.c on line ~3395 regarding usage

    //send audio or data to socket
    err = dsd_socket_sendto(opts->m17_udp_sock, data, nsam, 0, (const struct sockaddr*)&addressM17,
                            sizeof(struct sockaddr_in));
    //RETURN Value should be ACKN or NACK, or PING, or PONG

    return (err);
}
