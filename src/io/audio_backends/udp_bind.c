// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <dsd-neo/io/udp_bind.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/platform/sockets.h>
#include <dsd-neo/runtime/log.h>
#include <errno.h>
#if !DSD_PLATFORM_WIN_NATIVE
#include <arpa/inet.h>
#include <netinet/in.h>
#endif
#include <stdint.h>
#include <string.h>
#if !DSD_PLATFORM_WIN_NATIVE
#include <sys/socket.h>
#endif
#include "dsd-neo/core/safe_api.h"

/* The start failures are logged as errors (issue #1023): the terminal UI, which hides stderr from its open, keeps them
   and shows them once it closes, and an M17 UDP input binds after it opened. */
dsd_socket_t
UDPBind(char* hostname, int portno) {
    dsd_socket_t sockfd;
    struct sockaddr_in serveraddr;
    const char* bind_host = (hostname && hostname[0] != '\0') ? hostname : "127.0.0.1";
    /* The 0.0.0.0 bind below takes no lookup that would refuse a port htons() would narrow (issue #743 B15). */
    if (portno < 0 || portno > 65535) {
        LOG_ERROR("ERROR invalid UDP port %d\n", portno);
        return DSD_INVALID_SOCKET;
    }

    /* socket: create the socket */
    //UDP socket
    sockfd = dsd_socket_create(AF_INET, SOCK_DGRAM, IPPROTO_UDP);

    if (sockfd == DSD_INVALID_SOCKET) {
        const int err = errno; /* the reason, as perror() printed it, before any print can change errno */
        LOG_ERROR("ERROR opening UDP socket\n");
        LOG_ERROR("ERROR opening UDP socket: %s\n", strerror(err));
        return DSD_INVALID_SOCKET;
    }

    /* build the server's Internet address */
    DSD_MEMSET((char*)&serveraddr, 0, sizeof(serveraddr));
    serveraddr.sin_family = AF_INET;
    serveraddr.sin_port = htons((uint16_t)portno);
    if (strcmp(bind_host, "0.0.0.0") == 0) {
        serveraddr.sin_addr.s_addr = htonl(INADDR_ANY);
    } else if (dsd_socket_resolve(bind_host, portno, &serveraddr) != 0) {
        LOG_ERROR("ERROR resolving UDP bind address %s\n", bind_host);
        dsd_socket_close(sockfd);
        return DSD_INVALID_SOCKET;
    }

    //Bind socket to listening
    if (dsd_socket_bind(sockfd, (struct sockaddr*)&serveraddr, sizeof(serveraddr)) != 0) {
        LOG_ERROR("ERROR on binding UDP Port: %s\n", strerror(errno));
        dsd_socket_close(sockfd);
        return DSD_INVALID_SOCKET;
    }

    /* A short receive timeout keeps the receiver's loop polling: a blocking socket would wait out a Stop for the next
       datagram, so a socket that cannot take one is refused. */
    if (dsd_socket_set_recv_timeout(sockfd, 1) != 0) {
        DSD_DIAG_FPRINTF(stderr, "ERROR setting the UDP receive timeout (socket error %d)\n", dsd_socket_get_error());
        dsd_socket_close(sockfd);
        return DSD_INVALID_SOCKET;
    }

    return sockfd;
}
