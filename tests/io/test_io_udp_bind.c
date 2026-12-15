// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Regression test: UDPBind must honor explicit bind addresses and use
 * loopback when the caller does not provide one.
 */

#include <dsd-neo/io/udp_bind.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/platform/sockets.h>
#if !DSD_PLATFORM_WIN_NATIVE
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#endif
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "dsd-neo/core/safe_api.h"
#include "test_support.h"

static int
expect_bind_address(char* host, uint32_t expected_addr) {
    dsd_socket_t sock = UDPBind(host, 0);
    if (sock == DSD_INVALID_SOCKET) {
        DSD_FPRINTF(stderr, "UDPBind failed for host '%s'\n", host ? host : "(null)");
        return 1;
    }

    struct sockaddr_in sa;
    DSD_MEMSET(&sa, 0, sizeof(sa));
#if DSD_PLATFORM_WIN_NATIVE
    int slen = (int)sizeof(sa);
#else
    socklen_t slen = (socklen_t)sizeof(sa);
#endif
    int rc = getsockname(sock, (struct sockaddr*)&sa, &slen);
    dsd_socket_close(sock);
    if (rc != 0 || sa.sin_family != AF_INET || ntohs(sa.sin_port) == 0) {
        DSD_FPRINTF(stderr, "getsockname failed for host '%s'\n", host ? host : "(null)");
        return 1;
    }
    uint32_t actual = ntohl(sa.sin_addr.s_addr);
    if (actual != expected_addr) {
        DSD_FPRINTF(stderr, "host '%s' bound %08X expected %08X\n", host ? host : "(null)", actual, expected_addr);
        return 1;
    }
    return 0;
}

#if !DSD_PLATFORM_WIN_NATIVE
/* #1037: a port already taken is refused with the reason, as perror() printed it, and the message starts a line of
   its own even when the line before it was left open. */
static int
expect_bind_refusal_on_its_own_line(void) {
    char loopback[] = "127.0.0.1";
    dsd_socket_t taken = UDPBind(loopback, 0);
    if (taken == DSD_INVALID_SOCKET) {
        DSD_FPRINTF(stderr, "UDPBind failed for the first socket\n");
        return 1;
    }
    struct sockaddr_in sa;
    DSD_MEMSET(&sa, 0, sizeof(sa));
    socklen_t slen = (socklen_t)sizeof(sa);
    if (getsockname(taken, (struct sockaddr*)&sa, &slen) != 0) {
        dsd_socket_close(taken);
        return 1;
    }
    const int port = (int)ntohs(sa.sin_port);
    dsd_test_capture_stderr cap;
    char out[256];
    char want[256];
    if (dsd_test_capture_stderr_begin(&cap, "udp_bind_refusal") != 0) {
        dsd_socket_close(taken);
        return 1;
    }
    DSD_FPRINTF(stderr, "open");
    const dsd_socket_t second = UDPBind(loopback, port);
    (void)dsd_test_capture_stderr_end(&cap);
    dsd_socket_close(taken);
    /* Read (and so delete) the capture before any outcome is judged, so no path leaves its file behind. */
    const int read_rc = dsd_test_capture_stderr_read(&cap, out, sizeof out);
    if (second != DSD_INVALID_SOCKET) {
        dsd_socket_close(second);
        DSD_FPRINTF(stderr, "a second bind to port %d succeeded\n", port);
        return 1;
    }
    if (read_rc != 0) {
        return 1;
    }
    DSD_SNPRINTF(want, sizeof want, "open\nERROR on binding UDP Port: %s\n", strerror(EADDRINUSE));
    if (strcmp(out, want) != 0) {
        DSD_FPRINTF(stderr, "bind refusal: got \"%s\" want \"%s\"\n", out, want);
        return 1;
    }
    return 0;
}
#endif

int
main(void) {
    if (dsd_socket_init() != 0) {
        DSD_FPRINTF(stderr, "dsd_socket_init failed\n");
        return 1;
    }
    int rc = 0;
    char empty[] = "";
    char loopback[] = "127.0.0.1";
    char any[] = "0.0.0.0";
    rc |= expect_bind_address(NULL, INADDR_LOOPBACK);
    rc |= expect_bind_address(empty, INADDR_LOOPBACK);
    rc |= expect_bind_address(loopback, INADDR_LOOPBACK);
    rc |= expect_bind_address(any, INADDR_ANY);
#if !DSD_PLATFORM_WIN_NATIVE
    rc |= expect_bind_refusal_on_its_own_line();
#endif
    dsd_socket_cleanup();
    return rc;
}
