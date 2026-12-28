// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2025 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/sockets.h>
#include <dsd-neo/platform/timing.h>

#if DSD_PLATFORM_WIN_NATIVE

#include <errno.h>
#include <limits.h>
#include <mstcpip.h>
#include <stdint.h>

/* Winsock initialization tracking */
static int s_wsa_initialized = 0;

int
dsd_socket_init(void) {
    if (s_wsa_initialized) {
        return 0;
    }

    WSADATA wsa;
    int result = WSAStartup(MAKEWORD(2, 2), &wsa);
    if (result != 0) {
        return result;
    }
    s_wsa_initialized = 1;
    return 0;
}

void
dsd_socket_cleanup(void) {
    if (s_wsa_initialized) {
        WSACleanup();
        s_wsa_initialized = 0;
    }
}

dsd_socket_t
dsd_socket_create(int domain, int type, int protocol) {
    /* Ensure Winsock is initialized */
    if (!s_wsa_initialized) {
        if (dsd_socket_init() != 0) {
            return DSD_INVALID_SOCKET;
        }
    }
    return socket(domain, type, protocol);
}

int
dsd_socket_close(dsd_socket_t sock) {
    return closesocket(sock);
}

int
dsd_socket_bind(dsd_socket_t sock, const struct sockaddr* addr, int addrlen) {
    return bind(sock, addr, addrlen);
}

int
dsd_socket_listen(dsd_socket_t sock, int backlog) {
    return listen(sock, backlog);
}

dsd_socket_t
dsd_socket_accept(dsd_socket_t sock, struct sockaddr* addr, int* addrlen) {
    return accept(sock, addr, addrlen);
}

int
dsd_socket_connect(dsd_socket_t sock, const struct sockaddr* addr, int addrlen) {
    return connect(sock, addr, addrlen);
}

/* Wait to @p deadline_ms on the monotonic clock, the connect's one deadline (dsd_socket_connect_bounded()), which the
   cancel checks' own time counts against too: a caller's check can block (the decoder services a P25 tick there, which
   can wait on a rigctl reply), and never stretches the bound. No check starts once the deadline has passed (the one
   before the connect may have spent it); the connect then gets one last look that does not wait. */
static int
socket_wait_connect(dsd_socket_t sock, uint64_t deadline_ms, dsd_socket_cancel_fn cancelled, void* context) {
    int code = 0;
    for (;;) {
        if (dsd_time_monotonic_ms() < deadline_ms && cancelled && cancelled(context)) {
            code = WSAEINTR;
            return code;
        }
        const uint64_t now_ms = dsd_time_monotonic_ms();
        const uint64_t left_ms = now_ms < deadline_ms ? deadline_ms - now_ms : 0U;
        const unsigned int wait_ms = left_ms > 100U ? 100U : (unsigned int)left_ms;
        struct timeval wait = {0, (long)wait_ms * 1000L};
        fd_set writable, errors;
        FD_ZERO(&writable);
        FD_ZERO(&errors);
        FD_SET(sock, &writable);
        FD_SET(sock, &errors);
        const int ready = select(0, NULL, &writable, &errors, &wait);
        if (ready < 0) {
            code = dsd_socket_get_error();
            if (code != WSAEINTR) {
                return code;
            }
        } else if (ready > 0) {
            int length = (int)sizeof(code);
            if (dsd_socket_getsockopt(sock, SOL_SOCKET, SO_ERROR, &code, &length) != 0) {
                code = dsd_socket_get_error();
            }
            return code;
        }
        if (left_ms == 0U) {
            break; /* the last look found the connect still pending (or was interrupted) */
        }
    }
    return WSAETIMEDOUT;
}

int
dsd_socket_connect_bounded(dsd_socket_t sock, const struct sockaddr* addr, int addrlen, unsigned int timeout_ms,
                           // Cppcheck 2.21 loses names after a callback typedef; these match sockets.h.
                           // cppcheck-suppress funcArgNamesDifferentUnnamed
                           dsd_socket_cancel_fn cancelled, void* context, int* error_code) {
    const uint64_t deadline_ms = dsd_time_monotonic_ms() + timeout_ms;
    int code = 0;
    int result = -1;
    if (cancelled && cancelled(context)) {
        code = WSAEINTR;
        goto done;
    }
    if (dsd_socket_set_nonblocking(sock, 1) != 0) {
        code = dsd_socket_get_error();
        goto done;
    }
    if (dsd_socket_connect(sock, addr, addrlen) == 0) {
        result = 0;
        goto restore;
    }
    code = dsd_socket_get_error();
    if (code != WSAEWOULDBLOCK && code != WSAEINPROGRESS) {
        goto restore;
    }
    code = socket_wait_connect(sock, deadline_ms, cancelled, context);
    result = code == 0 ? 0 : -1;
restore:
    if (dsd_socket_set_nonblocking(sock, 0) != 0 && result == 0) {
        code = dsd_socket_get_error();
        result = -1;
    }
done:
    if (error_code) {
        *error_code = code;
    }
    return result;
}

int
dsd_socket_send(dsd_socket_t sock, const void* buf, size_t len, int flags) {
    return send(sock, (const char*)buf, (int)len, flags);
}

int
dsd_socket_sendto(dsd_socket_t sock, const void* buf, size_t len, int flags, const struct sockaddr* dest_addr,
                  int addrlen) {
    return sendto(sock, (const char*)buf, (int)len, flags, dest_addr, addrlen);
}

int
dsd_socket_recv(dsd_socket_t sock, void* buf, size_t len, int flags) {
    return recv(sock, (char*)buf, (int)len, flags);
}

int
dsd_socket_recvfrom(dsd_socket_t sock, void* buf, size_t len, int flags, struct sockaddr* src_addr, int* addrlen) {
    return recvfrom(sock, (char*)buf, (int)len, flags, src_addr, addrlen);
}

int
dsd_socket_setsockopt(dsd_socket_t sock, int level, int optname, const void* optval, int optlen) {
    return setsockopt(sock, level, optname, (const char*)optval, optlen);
}

int
dsd_socket_getsockopt(dsd_socket_t sock, int level, int optname, void* optval, int* optlen) {
    if (!optlen) {
        WSASetLastError(WSAEINVAL);
        return DSD_SOCKET_ERROR;
    }
    return getsockopt(sock, level, optname, (char*)optval, optlen);
}

int
dsd_socket_shutdown(dsd_socket_t sock, int how) {
    /* Map POSIX constants to Windows constants */
    int win_how;
    switch (how) {
        case SHUT_RD: win_how = SD_RECEIVE; break;
        case SHUT_WR: win_how = SD_SEND; break;
        case SHUT_RDWR: win_how = SD_BOTH; break;
        default: return -1;
    }
    return shutdown(sock, win_how);
}

int
dsd_socket_get_error(void) {
    return WSAGetLastError();
}

void
dsd_socket_set_error(int code) {
    WSASetLastError(code);
}

int
dsd_socket_set_nonblocking(dsd_socket_t sock, int nonblock) {
    u_long mode = nonblock ? 1 : 0;
    return ioctlsocket(sock, FIONBIO, &mode);
}

long
dsd_socket_readable_bytes(dsd_socket_t sock) {
    u_long ready = 0;
    if (sock == DSD_INVALID_SOCKET || ioctlsocket(sock, FIONREAD, &ready) != 0) {
        return -1;
    }
    return ready > (u_long)LONG_MAX ? LONG_MAX : (long)ready;
}

int
dsd_socket_wait(dsd_socket_t sock, int events, unsigned int timeout_ms) {
    if ((events & (DSD_SOCKET_WAIT_READ | DSD_SOCKET_WAIT_WRITE)) == 0) {
        return -1;
    }
    fd_set readable, writable, errors;
    FD_ZERO(&readable);
    FD_ZERO(&writable);
    FD_ZERO(&errors);
    FD_SET(sock, &readable);
    FD_SET(sock, &writable);
    FD_SET(sock, &errors);
    struct timeval wait = {(long)(timeout_ms / 1000U), (long)(timeout_ms % 1000U) * 1000L};
    const int ready = select(0, (events & DSD_SOCKET_WAIT_READ) ? &readable : NULL,
                             (events & DSD_SOCKET_WAIT_WRITE) ? &writable : NULL, &errors, &wait);
    if (ready == SOCKET_ERROR) {
        return dsd_socket_get_error() == WSAEINTR ? 0 : -1;
    }
    if (ready == 0) {
        return 0;
    }
    const int broken = FD_ISSET(sock, &errors) ? 1 : 0;
    int out = 0;
    if ((events & DSD_SOCKET_WAIT_READ) && (broken || FD_ISSET(sock, &readable))) {
        out |= DSD_SOCKET_WAIT_READ;
    }
    if ((events & DSD_SOCKET_WAIT_WRITE) && (broken || FD_ISSET(sock, &writable))) {
        out |= DSD_SOCKET_WAIT_WRITE;
    }
    return out;
}

int
dsd_socket_set_recv_timeout(dsd_socket_t sock, unsigned int timeout_ms) {
    /* Windows uses DWORD (milliseconds) for socket timeouts */
    DWORD tv = timeout_ms;
    return setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, (const char*)&tv, sizeof(tv));
}

int
dsd_socket_set_send_timeout(dsd_socket_t sock, unsigned int timeout_ms) {
    /* Windows uses DWORD (milliseconds) for socket timeouts */
    DWORD tv = timeout_ms;
    return setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, (const char*)&tv, sizeof(tv));
}

/* Seconds as the milliseconds SIO_KEEPALIVE_VALS takes, a value past it clamped. */
static ULONG
keepalive_ms(unsigned int seconds) {
    return seconds > ULONG_MAX / 1000UL ? ULONG_MAX : (ULONG)seconds * 1000UL;
}

/* The idle time and probe interval through the ioctl every Windows version has. */
static int
keepalive_vals(dsd_socket_t sock, unsigned int idle_s, unsigned int interval_s) {
    struct tcp_keepalive vals;
    DSD_MEMSET(&vals, 0, sizeof(vals));
    vals.onoff = 1;
    vals.keepalivetime = keepalive_ms(idle_s);
    vals.keepaliveinterval = keepalive_ms(interval_s);
    DWORD returned = 0;
    return WSAIoctl(sock, SIO_KEEPALIVE_VALS, &vals, sizeof(vals), NULL, 0, &returned, NULL, NULL) == 0 ? 0 : -1;
}

int
dsd_socket_set_keepalive(dsd_socket_t sock, unsigned int idle_s, unsigned int interval_s, unsigned int count) {
    const BOOL on = TRUE;
    if (setsockopt(sock, SOL_SOCKET, SO_KEEPALIVE, (const char*)&on, sizeof(on)) != 0) {
        return -1;
    }
    int rc = 0;
#if defined(TCP_KEEPIDLE) && defined(TCP_KEEPINTVL)
    /* Windows 10 1709 and later take the timing as socket options (DWORD seconds); older ones refuse them. */
    const DWORD idle = idle_s;
    const DWORD interval = interval_s;
    if (setsockopt(sock, IPPROTO_TCP, TCP_KEEPIDLE, (const char*)&idle, sizeof(idle)) != 0
        || setsockopt(sock, IPPROTO_TCP, TCP_KEEPINTVL, (const char*)&interval, sizeof(interval)) != 0) {
        rc = keepalive_vals(sock, idle_s, interval_s);
    }
#else
    rc = keepalive_vals(sock, idle_s, interval_s);
#endif
#if defined(TCP_KEEPCNT)
    /* Windows 10 1703 and later; before it the count is fixed at 10, which only lengthens the bound. */
    const DWORD probes = count;
    if (setsockopt(sock, IPPROTO_TCP, TCP_KEEPCNT, (const char*)&probes, sizeof(probes)) != 0) {
        rc = -1;
    }
#else
    (void)count;
#endif
    return rc;
}

int
dsd_socket_resolve(const char* hostname, int port, struct sockaddr_in* addr) {
    /* A port outside 0..65535 is refused rather than narrowed: 105659 would reach port 40123 (issue #743 B15). */
    if (!hostname || !addr || port < 0 || port > 65535) {
        return -1;
    }

    /* Ensure Winsock is initialized */
    if (!s_wsa_initialized) {
        if (dsd_socket_init() != 0) {
            return -1;
        }
    }

    struct addrinfo hints;
    struct addrinfo* result = NULL;
    DSD_MEMSET(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;

    int gai = getaddrinfo(hostname, NULL, &hints, &result);
    if (gai != 0 || !result || !result->ai_addr) {
        if (result) {
            freeaddrinfo(result);
        }
        return -1;
    }

    DSD_MEMCPY(addr, result->ai_addr, sizeof(*addr));
    freeaddrinfo(result);
    addr->sin_port = htons((u_short)port);
    return 0;
}

#endif /* DSD_PLATFORM_WIN_NATIVE */
