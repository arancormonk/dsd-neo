// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef DSD_NEO_TESTS_GUI_GUI_TEST_PORTS_H
#define DSD_NEO_TESTS_GUI_GUI_TEST_PORTS_H

#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/platform/sockets.h>
#include <stdint.h>
#include <string>

#if !DSD_PLATFORM_WIN_NATIVE
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#endif

/** A UDP input nothing sends to, so a session on it never ends by itself: on a port that is free now, since port 0 is the
    decoder's own default and two tests would meet there. Empty when no port could be had. */
inline std::string
dsd_test_endless_udp_input() {
    if (dsd_socket_init() != 0) {
        return {};
    }
    const dsd_socket_t sock = dsd_socket_create(AF_INET, SOCK_DGRAM, 0);
    if (sock == DSD_INVALID_SOCKET) {
        return {};
    }
    struct sockaddr_in addr;
    DSD_MEMSET(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    struct sockaddr_in bound;
    DSD_MEMSET(&bound, 0, sizeof bound);
#if DSD_PLATFORM_WIN_NATIVE
    int length = static_cast<int>(sizeof bound);
#else
    socklen_t length = static_cast<socklen_t>(sizeof bound);
#endif
    std::string input;
    if (dsd_socket_bind(sock, reinterpret_cast<const struct sockaddr*>(&addr), static_cast<int>(sizeof addr)) == 0
        && getsockname(sock, reinterpret_cast<struct sockaddr*>(&bound), &length) == 0) {
        input = "udp:127.0.0.1:" + std::to_string(static_cast<unsigned>(ntohs(bound.sin_port)));
    }
    (void)dsd_socket_close(sock);
    return input;
}

#endif
