// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * UDP audio/M17 backend tests use socket stubs to verify setup, address
 * selection, and send/receive behavior without a live network peer.
 */

#include <assert.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/io/m17_udp.h>
#include <dsd-neo/io/udp_audio.h>
#include <dsd-neo/io/udp_bind.h>
#include <dsd-neo/io/udp_socket_connect.h>
#include <dsd-neo/platform/sockets.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/log.h>
#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "dsd-neo/platform/platform.h"

#if !DSD_PLATFORM_WIN_NATIVE
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#endif

static dsd_socket_t g_create_result;
/* udp_audio_retarget() (issue #1020 B3): distinct handles from g_create_next when it is set, a create or socket option
   that fails at the Nth call, the closed handles, the address a lookup gives, and where each send went. */
static dsd_socket_t g_create_next;
static int g_create_fail_at;
static int g_setsockopt_fail_at;
static dsd_socket_t g_closed[8];
static int g_closed_count;
static uint32_t g_resolve_addr; /* host order; the tests use documentation addresses (192.0.2.0/24) */
static uint32_t g_last_sendto_addr;
static int g_last_sendto_port;
static int g_setsockopt_result;
static int g_resolve_result;
static int g_create_count;
static int g_setsockopt_count;
static int g_resolve_count;
static int g_bind_result;
static int g_bind_count;
static int g_close_count;
static int g_recv_timeout_result;
static int g_recv_timeout_count;
static unsigned int g_last_recv_timeout_ms;
static char g_last_resolve_host[64];
static int g_last_resolve_port;
static uint32_t g_last_bind_addr;
static int g_last_bind_port;
static dsd_socket_t g_last_sendto_sock;
static uint8_t g_last_sendto_data[32];
static size_t g_last_sendto_len;
static int g_sendto_result;
static int g_recvfrom_result;
static int g_socket_error;
static uint8_t g_recvfrom_payload[32];
static size_t g_recvfrom_payload_len;
/* The socket a receive read, and the sender a received datagram names as its source (host order). */
static dsd_socket_t g_last_recvfrom_sock;
static uint32_t g_recvfrom_source_addr;
static int g_recvfrom_source_port;

/* The blasters report send failures through the log, rate-limited on the real-time clock (issue #659). */
static int g_log_warn_count;
static int g_log_info_count;
static uint64_t g_now_ms = 1000U;
/* The start failures are logged as errors, so the terminal UI keeps them while it hides stderr (issue #1023): how
   many, and the last one's text. */
static int g_log_error_count;
static char g_last_error[256];

void
dsd_neo_log_write(dsd_neo_log_level_t level, const char* format, ...) {
    if (level == LOG_LEVEL_WARN) {
        g_log_warn_count++;
    } else if (level == LOG_LEVEL_INFO) {
        g_log_info_count++;
    } else if (level == LOG_LEVEL_ERROR) {
        g_log_error_count++;
        va_list args;
        va_start(args, format);
        DSD_VSNPRINTF(g_last_error, sizeof g_last_error, format, args);
        va_end(args);
    }
}

uint64_t
dsd_realtime_mono_ms(void) {
    return g_now_ms;
}

static void
reset_stubs(void) {
    g_log_error_count = 0;
    g_last_error[0] = '\0';
    g_create_result = 11;
    g_create_next = DSD_INVALID_SOCKET;
    g_create_fail_at = 0;
    g_setsockopt_fail_at = 0;
    g_closed_count = 0;
    g_resolve_addr = 0U;
    g_last_sendto_addr = 0U;
    g_last_sendto_port = 0;
    g_setsockopt_result = 0;
    g_resolve_result = 0;
    g_bind_result = 0;
    g_recv_timeout_result = 0;
    g_create_count = 0;
    g_setsockopt_count = 0;
    g_resolve_count = 0;
    g_bind_count = 0;
    g_close_count = 0;
    g_recv_timeout_count = 0;
    g_last_recv_timeout_ms = 0U;
    DSD_MEMSET(g_last_resolve_host, 0, sizeof(g_last_resolve_host));
    g_last_resolve_port = 0;
    g_last_bind_addr = 0U;
    g_last_bind_port = 0;
    g_last_sendto_sock = DSD_INVALID_SOCKET;
    DSD_MEMSET(g_last_sendto_data, 0, sizeof(g_last_sendto_data));
    g_last_sendto_len = 0;
    g_sendto_result = 0;
    g_recvfrom_result = 0;
    g_socket_error = 0;
    DSD_MEMSET(g_recvfrom_payload, 0, sizeof(g_recvfrom_payload));
    g_recvfrom_payload_len = 0;
    g_last_recvfrom_sock = DSD_INVALID_SOCKET;
    g_recvfrom_source_addr = 0U;
    g_recvfrom_source_port = 0;
}

dsd_socket_t
dsd_socket_create(int domain, int type, int protocol) {
    (void)domain;
    (void)type;
    (void)protocol;
    g_create_count++;
    if (g_create_count == g_create_fail_at) {
        return DSD_INVALID_SOCKET;
    }
    if (g_create_next != DSD_INVALID_SOCKET) {
        return g_create_next++;
    }
    return g_create_result;
}

int
dsd_socket_close(dsd_socket_t sock) {
    if (g_closed_count < (int)(sizeof g_closed / sizeof g_closed[0])) {
        g_closed[g_closed_count++] = sock;
    }
    g_close_count++;
    return 0;
}

int
dsd_socket_bind(dsd_socket_t sock, const struct sockaddr* addr, int addrlen) {
    (void)sock;
    (void)addrlen;
    g_bind_count++;
    const struct sockaddr_in* in = (const struct sockaddr_in*)addr;
    if (in) {
        g_last_bind_addr = ntohl(in->sin_addr.s_addr);
        g_last_bind_port = ntohs(in->sin_port);
    }
    return g_bind_result;
}

int
dsd_socket_set_recv_timeout(dsd_socket_t sock, unsigned int timeout_ms) {
    (void)sock;
    g_recv_timeout_count++;
    g_last_recv_timeout_ms = timeout_ms;
    return g_recv_timeout_result;
}

int
dsd_socket_setsockopt(dsd_socket_t sock, int level, int optname, const void* optval, int optlen) {
    (void)sock;
    (void)level;
    (void)optname;
    (void)optval;
    (void)optlen;
    g_setsockopt_count++;
    if (g_setsockopt_count == g_setsockopt_fail_at) {
        return 7;
    }
    return g_setsockopt_result;
}

int
dsd_socket_resolve(const char* hostname, int port, struct sockaddr_in* addr) {
    g_resolve_count++;
    DSD_SNPRINTF(g_last_resolve_host, sizeof(g_last_resolve_host), "%s", hostname ? hostname : "");
    g_last_resolve_port = port;
    if (addr) {
        DSD_MEMSET(addr, 0, sizeof(*addr));
        addr->sin_family = AF_INET;
        addr->sin_port = htons((uint16_t)port);
        addr->sin_addr.s_addr = htonl(g_resolve_addr);
    }
    return g_resolve_result;
}

int
dsd_socket_sendto(dsd_socket_t sock, const void* buf, size_t len, int flags, const struct sockaddr* dest_addr,
                  int addrlen) {
    (void)flags;
    (void)addrlen;
    if (dest_addr) {
        const struct sockaddr_in* in = (const struct sockaddr_in*)(const void*)dest_addr;
        g_last_sendto_addr = ntohl(in->sin_addr.s_addr);
        g_last_sendto_port = ntohs(in->sin_port);
    }
    g_last_sendto_sock = sock;
    g_last_sendto_len = len;
    size_t copy_len = len;
    if (copy_len > sizeof(g_last_sendto_data)) {
        copy_len = sizeof(g_last_sendto_data);
    }
    if (buf && copy_len > 0U) {
        DSD_MEMCPY(g_last_sendto_data, buf, copy_len);
    }
    return g_sendto_result ? g_sendto_result : (int)len;
}

int
dsd_socket_recvfrom(dsd_socket_t sock, void* buf, size_t len, int flags, struct sockaddr* src_addr, int* addrlen) {
    (void)flags;
    g_last_recvfrom_sock = sock;
    /* As the system's call does: the sender's address goes where the caller asked for it. */
    if (src_addr != NULL && addrlen != NULL && *addrlen >= (int)sizeof(struct sockaddr_in)) {
        struct sockaddr_in* in = (struct sockaddr_in*)(void*)src_addr;
        DSD_MEMSET(in, 0, sizeof(*in));
        in->sin_family = AF_INET;
        in->sin_addr.s_addr = htonl(g_recvfrom_source_addr);
        in->sin_port = htons((uint16_t)g_recvfrom_source_port);
        *addrlen = (int)sizeof(*in);
    }
    size_t copy_len = g_recvfrom_payload_len;
    if (copy_len > len) {
        copy_len = len;
    }
    if (buf && copy_len > 0U) {
        DSD_MEMCPY(buf, g_recvfrom_payload, copy_len);
    }
    return g_recvfrom_result ? g_recvfrom_result : (int)copy_len;
}

int
dsd_socket_get_error(void) {
    return g_socket_error;
}

static void
init_opts(dsd_opts* opts) {
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_SNPRINTF(opts->udp_hostname, sizeof(opts->udp_hostname), "%s", "239.1.2.3");
    opts->udp_portno = 23456;
    DSD_SNPRINTF(opts->m17_hostname, sizeof(opts->m17_hostname), "%s", "239.4.5.6");
    opts->m17_portno = 17000;
}

static int
test_udp_connect_failures(void) {
    static dsd_opts opts;
    static dsd_state state;
    init_opts(&opts);
    DSD_MEMSET(&state, 0, sizeof(state));

    reset_stubs();
    g_create_result = DSD_INVALID_SOCKET;
    assert(udp_socket_connect(&opts, &state) == -1);
    assert(g_create_count == 1);
    assert(g_setsockopt_count == 0);
    assert(g_resolve_count == 0);

    reset_stubs();
    g_setsockopt_result = 7;
    assert(udp_socket_connect(&opts, &state) == 7);
    assert(opts.udp_sockfd == DSD_INVALID_SOCKET);
    assert(g_close_count == 1);
    assert(g_setsockopt_count == 1);
    assert(g_resolve_count == 0);

    reset_stubs();
    g_resolve_result = -1;
    assert(udp_socket_connect(&opts, &state) == -1);
    assert(g_resolve_count == 1);
    assert(strcmp(g_last_resolve_host, "239.1.2.3") == 0);
    assert(g_last_resolve_port == 23456);
    assert(opts.udp_sockfd == DSD_INVALID_SOCKET);
    assert(g_close_count == 1);

    reset_stubs();
    g_create_result = DSD_INVALID_SOCKET;
    assert(udp_socket_connectA(&opts, &state) == -1);
    assert(g_create_count == 1);
    assert(g_setsockopt_count == 0);
    assert(g_resolve_count == 0);

    reset_stubs();
    g_setsockopt_result = 8;
    assert(udp_socket_connectA(&opts, &state) == 8);
    assert(opts.udp_sockfdA == DSD_INVALID_SOCKET);
    assert(g_close_count == 1);
    assert(g_setsockopt_count == 1);
    assert(g_resolve_count == 0);

    reset_stubs();
    g_resolve_result = -1;
    assert(udp_socket_connectA(&opts, &state) == -1);
    assert(g_resolve_count == 1);
    assert(strcmp(g_last_resolve_host, "239.1.2.3") == 0);
    assert(g_last_resolve_port == 23458);
    assert(opts.udp_sockfdA == DSD_INVALID_SOCKET);
    assert(g_close_count == 1);
    return 0;
}

static int
test_udp_connect_success_and_send_paths(void) {
    static dsd_opts opts;
    static dsd_state state;
    init_opts(&opts);
    DSD_MEMSET(&state, 0, sizeof(state));

    reset_stubs();
    assert(udp_socket_connect(&opts, &state) == 0);
    assert(opts.udp_sockfd == 11);
    assert(g_setsockopt_count == 1);
    assert(g_resolve_count == 1);
    assert(strcmp(g_last_resolve_host, "239.1.2.3") == 0);
    assert(g_last_resolve_port == 23456);

    const uint8_t payload[] = {1, 2, 3, 4};
    udp_socket_blaster(&opts, &state, sizeof(payload), payload);
    assert(g_last_sendto_sock == opts.udp_sockfd);
    assert(g_last_sendto_len == sizeof(payload));
    assert(memcmp(g_last_sendto_data, payload, sizeof(payload)) == 0);

    reset_stubs();
    init_opts(&opts);
    assert(udp_socket_connectA(&opts, &state) == 0);
    assert(opts.udp_sockfdA == 11);
    assert(g_last_resolve_port == 23458);

    const uint8_t analog_payload[] = {9, 8, 7};
    udp_socket_blasterA(&opts, &state, sizeof(analog_payload), analog_payload);
    assert(g_last_sendto_sock == opts.udp_sockfdA);
    assert(g_last_sendto_len == sizeof(analog_payload));
    assert(memcmp(g_last_sendto_data, analog_payload, sizeof(analog_payload)) == 0);

    /* No analog socket (never opened, or the open failed): nothing is sent, and nothing is reported per block. */
    reset_stubs();
    opts.udp_sockfdA = DSD_INVALID_SOCKET;
    g_sendto_result = -1;
    udp_socket_blasterA(&opts, &state, sizeof(analog_payload), analog_payload);
    assert(g_last_sendto_len == 0);
    assert(g_last_sendto_sock == DSD_INVALID_SOCKET);
    return 0;
}

/* A failing blaster socket reports the first failure of a run, then at most one line a minute, and one line when sends
   go through again; a datagram cut short counts as a failure (issue #659). */
static int
test_udp_send_failures_are_rate_limited(void) {
    static dsd_opts opts;
    static dsd_state state;
    init_opts(&opts);
    DSD_MEMSET(&state, 0, sizeof(state));
    reset_stubs();
    assert(udp_socket_connect(&opts, &state) == 0);

    const uint8_t payload[] = {1, 2, 3, 4};
    g_log_warn_count = 0;
    g_log_info_count = 0;
    g_now_ms = 5000U;
    g_sendto_result = -1;
    for (int i = 0; i < 500; i++) {
        udp_socket_blaster(&opts, &state, sizeof(payload), payload);
        g_now_ms += 20U;
    }
    /* 10 s of failures: one line. */
    assert(g_log_warn_count == 1);
    assert(g_log_info_count == 0);

    g_sendto_result = 0;
    udp_socket_blaster(&opts, &state, sizeof(payload), payload);
    assert(g_log_info_count == 1);
    udp_socket_blaster(&opts, &state, sizeof(payload), payload);
    assert(g_log_info_count == 1);

    /* Flapping inside the minute: no new failure line, so no recovery line either. */
    for (int i = 0; i < 100; i++) {
        g_sendto_result = (i % 2 == 0) ? -1 : 0;
        udp_socket_blaster(&opts, &state, sizeof(payload), payload);
        g_now_ms += 20U;
    }
    assert(g_log_warn_count == 1);
    assert(g_log_info_count == 1);

    /* A minute on, a short datagram is reported again. */
    g_now_ms += 60000U;
    g_sendto_result = 2;
    udp_socket_blaster(&opts, &state, sizeof(payload), payload);
    assert(g_log_warn_count == 2);

    /* The analog socket keeps its own count. */
    reset_stubs();
    init_opts(&opts);
    assert(udp_socket_connectA(&opts, &state) == 0);
    g_sendto_result = -1;
    udp_socket_blasterA(&opts, &state, sizeof(payload), payload);
    udp_socket_blasterA(&opts, &state, sizeof(payload), payload);
    assert(g_log_warn_count == 3);
    g_sendto_result = 0;
    udp_socket_blasterA(&opts, &state, sizeof(payload), payload);
    assert(g_log_info_count == 2);

    /* A new socket, including one reusing the same descriptor number, starts a new reporting session. Its first
       failure must not inherit the old socket's minute-long suppression. */
    assert(udp_socket_connect(&opts, &state) == 0);
    assert(udp_socket_connectA(&opts, &state) == 0);
    g_sendto_result = -1;
    udp_socket_blaster(&opts, &state, sizeof(payload), payload);
    udp_socket_blasterA(&opts, &state, sizeof(payload), payload);
    assert(g_log_warn_count == 5);
    return 0;
}

static int
test_m17_connect_send_and_receive(void) {
    static dsd_opts opts;
    static dsd_state state;
    init_opts(&opts);
    DSD_MEMSET(&state, 0, sizeof(state));

    reset_stubs();
    assert(udp_socket_connectM17(&opts, &state) == 0);
    assert(opts.m17_udp_sock == 11);
    assert(g_setsockopt_count == 1);
    assert(strcmp(g_last_resolve_host, "239.4.5.6") == 0);
    assert(g_last_resolve_port == 17000);

    const uint8_t frame[] = {0x4D, 0x31, 0x37};
    assert(m17_socket_blaster(&opts, &state, sizeof(frame), frame) == (int)sizeof(frame));
    assert(g_last_sendto_sock == opts.m17_udp_sock);
    assert(g_last_sendto_len == sizeof(frame));
    assert(memcmp(g_last_sendto_data, frame, sizeof(frame)) == 0);

    const uint8_t reply[] = {0x41, 0x43, 0x4B, 0x4E};
    DSD_MEMCPY(g_recvfrom_payload, reply, sizeof(reply));
    g_recvfrom_payload_len = sizeof(reply);
    uint8_t out[8] = {0};
    assert(m17_socket_receiver(&opts, out) == (int)sizeof(reply));
    assert(memcmp(out, reply, sizeof(reply)) == 0);
    return 0;
}

/* Issue #1023 (B8, #1057): the M17 UDP/IP receiver reads on its own socket and keeps the sender's address to itself,
   so a frame received from another port changes neither the UDP audio output's socket nor where its audio goes. */
static int
test_m17_receiver_keeps_the_audio_output_on(dsd_opts* opts, dsd_state* state) {
    init_opts(opts);
    DSD_MEMSET(state, 0, sizeof(*state));

    reset_stubs();
    g_resolve_addr = 0xC0000201U; /* 192.0.2.1, the -o udp target */
    assert(udp_socket_connect(opts, state) == 0);
    assert(opts->udp_sockfd == 11);
    opts->m17_ip_rx_sock = (dsd_socket_t)12;

    const uint8_t frame[] = {0x4D, 0x31, 0x37, 0x20};
    DSD_MEMCPY(g_recvfrom_payload, frame, sizeof(frame));
    g_recvfrom_payload_len = sizeof(frame);
    g_recvfrom_source_addr = 0xC0000263U; /* 192.0.2.99, the M17 sender */
    g_recvfrom_source_port = 34567;
    uint8_t out[8] = {0};
    assert(m17_socket_receiver(opts, out) == (int)sizeof(frame));
    assert(g_last_recvfrom_sock == (dsd_socket_t)12);

    const uint8_t audio[] = {5, 6, 7, 8};
    udp_socket_blaster(opts, state, sizeof(audio), audio);
    assert(g_last_sendto_sock == (dsd_socket_t)11);
    assert(g_last_sendto_addr == 0xC0000201U);
    assert(g_last_sendto_port == 23456);
    assert(opts->udp_sockfd == 11);
    assert(opts->m17_ip_rx_sock == (dsd_socket_t)12);
    return 0;
}

/* The case on heap fixtures (dsd_opts and dsd_state are large). */
static int
test_m17_receiver_keeps_the_audio_output(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    int rc = 1;
    if (opts != NULL && state != NULL) {
        rc = test_m17_receiver_keeps_the_audio_output_on(opts, state);
    } else {
        DSD_FPRINTF(stderr, "FAIL: %s: fixtures\n", "test_m17_receiver_keeps_the_audio_output");
    }
    free(state);
    free(opts);
    return rc;
}

static int
test_m17_receive_error_classification(void) {
    static dsd_opts opts;
    uint8_t out[8] = {0};
    init_opts(&opts);

    reset_stubs();
    g_recvfrom_result = -1;
#if DSD_PLATFORM_WIN_NATIVE
    g_socket_error = WSAETIMEDOUT;
#else
    g_socket_error = EAGAIN;
#endif
    assert(m17_socket_receiver(&opts, out) == 0);

#if DSD_PLATFORM_WIN_NATIVE
    g_socket_error = WSAEINTR;
#else
    g_socket_error = EINTR;
#endif
    assert(m17_socket_receiver(&opts, out) == 0);

#if DSD_PLATFORM_WIN_NATIVE
    g_socket_error = WSAECONNRESET;
#else
    g_socket_error = ECONNRESET;
#endif
    assert(m17_socket_receiver(&opts, out) == -1);
    return 0;
}

static int
test_m17_connect_failures(void) {
    static dsd_opts opts;
    static dsd_state state;
    init_opts(&opts);
    DSD_MEMSET(&state, 0, sizeof(state));

    reset_stubs();
    g_create_result = DSD_INVALID_SOCKET;
    assert(udp_socket_connectM17(&opts, &state) == -1);
    assert(g_setsockopt_count == 0);
    assert(g_log_error_count == 1 && strcmp(g_last_error, " UDP Socket Error\n") == 0);

    reset_stubs();
    g_setsockopt_result = 9;
    assert(udp_socket_connectM17(&opts, &state) == 9);
    assert(g_resolve_count == 0);
    assert(g_close_count == 1);
    assert(opts.m17_udp_sock == DSD_INVALID_SOCKET);
    assert(g_log_error_count == 1 && strcmp(g_last_error, " UDP Broadcast Set Error 9\n") == 0);

    reset_stubs();
    init_opts(&opts);
    g_resolve_result = -1;
    assert(udp_socket_connectM17(&opts, &state) == -1);
    assert(g_resolve_count == 1);
    assert(g_close_count == 1);
    assert(opts.m17_udp_sock == DSD_INVALID_SOCKET);
    assert(g_log_error_count == 1 && strstr(g_last_error, " UDP address resolve error for ") == g_last_error);
    return 0;
}

static int
test_udp_bind_paths(void) {
    char empty[] = "";
    char loopback[] = "127.0.0.1";
    char any[] = "0.0.0.0";

    reset_stubs();
    g_create_result = DSD_INVALID_SOCKET;
    assert(UDPBind(loopback, 17001) == DSD_INVALID_SOCKET);
    assert(g_create_count == 1);
    assert(g_resolve_count == 0);
    assert(g_bind_count == 0);
    assert(g_close_count == 0);
    assert(g_log_error_count == 2 && strstr(g_last_error, "ERROR opening UDP socket: ") == g_last_error);

    reset_stubs();
    g_resolve_result = -1;
    assert(UDPBind(loopback, 17002) == DSD_INVALID_SOCKET);
    assert(g_resolve_count == 1);
    assert(strcmp(g_last_resolve_host, "127.0.0.1") == 0);
    assert(g_last_resolve_port == 17002);
    assert(g_bind_count == 0);
    assert(g_close_count == 1);
    assert(g_log_error_count == 1 && strcmp(g_last_error, "ERROR resolving UDP bind address 127.0.0.1\n") == 0);

    reset_stubs();
    g_bind_result = -1;
    assert(UDPBind(empty, 17003) == DSD_INVALID_SOCKET);
    assert(g_resolve_count == 1);
    assert(strcmp(g_last_resolve_host, "127.0.0.1") == 0);
    assert(g_bind_count == 1);
    assert(g_close_count == 1);
    assert(g_recv_timeout_count == 0);
    assert(g_log_error_count == 1 && strstr(g_last_error, "ERROR on binding UDP Port: ") == g_last_error);

    reset_stubs();
    assert(UDPBind(any, 17004) == 11);
    assert(g_resolve_count == 0);
    assert(g_bind_count == 1);
    assert(g_last_bind_addr == INADDR_ANY);
    assert(g_last_bind_port == 17004);
    assert(g_recv_timeout_count == 1);
    assert(g_last_recv_timeout_ms == 1U);

    /* Issue #1023: a socket that cannot take its receive timeout would block a Stop until the next datagram: it is
       closed and refused. */
    reset_stubs();
    g_recv_timeout_result = -1;
    assert(UDPBind(any, 17006) == DSD_INVALID_SOCKET);
    assert(g_bind_count == 1);
    assert(g_recv_timeout_count == 1);
    assert(g_close_count == 1);
    assert(g_closed[0] == 11);
    assert(g_log_error_count == 1
           && strstr(g_last_error, "ERROR setting the UDP receive timeout (socket error ") == g_last_error);

    reset_stubs();
    assert(UDPBind(NULL, 17005) == 11);
    assert(g_resolve_count == 1);
    assert(strcmp(g_last_resolve_host, "127.0.0.1") == 0);
    assert(g_last_bind_port == 17005);
    assert(g_recv_timeout_count == 1);

    /* Issue #743 B15: a port htons() would narrow is refused before any socket, the 0.0.0.0 bind (no lookup) too;
       70000 bound port 4464. */
    reset_stubs();
    assert(UDPBind(any, 70000) == DSD_INVALID_SOCKET);
    assert(UDPBind(any, -1) == DSD_INVALID_SOCKET);
    assert(g_create_count == 0);
    assert(g_bind_count == 0);
    assert(g_log_error_count == 2 && strcmp(g_last_error, "ERROR invalid UDP port -1\n") == 0);
    return 0;
}

/* Whether @p sock was closed since the stubs were reset. */
static int
was_closed(dsd_socket_t sock) {
    for (int i = 0; i < g_closed_count; i++) {
        if (g_closed[i] == sock) {
            return 1;
        }
    }
    return 0;
}

/* Where the digital and the analog blaster send now, as checked against @p addr, @p port and @p port + 2. The blasters
   read no decoder state. */
static void
assert_sends_to(dsd_opts* opts, uint32_t addr, int port) {
    const uint8_t payload[] = {1, 2, 3};
    udp_socket_blaster(opts, NULL, sizeof(payload), payload);
    assert(g_last_sendto_sock == opts->udp_sockfd);
    assert(g_last_sendto_addr == addr);
    assert(g_last_sendto_port == port);
    udp_socket_blasterA(opts, NULL, sizeof(payload), payload);
    assert(g_last_sendto_sock == opts->udp_sockfdA);
    assert(g_last_sendto_addr == addr);
    assert(g_last_sendto_port == port + 2);
}

/* One refused change: what fails, and the candidate sockets (from 30 on) it must have closed. */
typedef struct {
    int resolve_fails;
    int create_fail_at;
    int setsockopt_fail_at;
    int port;
    int long_host;
    int closed; /* candidates closed, 30 first */
} retarget_refusal;

static void
expect_refused(dsd_opts* opts, const retarget_refusal* r) {
    static char long_host[sizeof(((dsd_opts*)0)->udp_hostname) + 1];
    DSD_MEMSET(long_host, 'h', sizeof long_host - 1U);
    reset_stubs();
    g_create_next = (dsd_socket_t)30;
    g_resolve_addr = 0xC0000202U;
    g_resolve_result = r->resolve_fails ? -1 : 0;
    g_create_fail_at = r->create_fail_at;
    g_setsockopt_fail_at = r->setsockopt_fail_at;
    assert(udp_audio_retarget(opts, r->long_host ? long_host : "second.example", r->port) != 0);
    /* The old sockets, destinations and options stay; only the candidates made are closed. */
    assert(opts->udp_sockfd == (dsd_socket_t)20 && opts->udp_sockfdA == (dsd_socket_t)21);
    assert(g_closed_count == r->closed);
    for (int i = 0; i < r->closed; i++) {
        assert(was_closed((dsd_socket_t)(30 + i)));
    }
    assert(strcmp(opts->udp_hostname, "first.example") == 0 && opts->udp_portno == 23456);
    assert_sends_to(opts, 0xC0000201U, 23456);
}

/* Issue #1020 B3/B4: a running UDP output's change of target makes both sockets for it, from one lookup, before the old
   ones close. Every refusal (a lookup that fails, a socket or its option that cannot be made, a port with no port + 2
   or none at all, a host name too long) leaves the old sockets, their destinations and the options as they were,
   closing only what it made; a change that goes through closes each old socket once, descriptor 0 included. */
static int
test_udp_retarget(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    assert(opts != NULL);
    init_opts(opts);
    opts->udp_sockfd = DSD_INVALID_SOCKET;
    opts->udp_sockfdA = DSD_INVALID_SOCKET;
    reset_stubs();
    g_create_next = (dsd_socket_t)20;
    g_resolve_addr = 0xC0000201U;
    assert(udp_audio_retarget(opts, "first.example", 23456) == 0);
    assert(strcmp(g_last_resolve_host, "first.example") == 0);
    assert(opts->udp_sockfd == (dsd_socket_t)20 && opts->udp_sockfdA == (dsd_socket_t)21);
    assert(g_resolve_count == 1 && g_close_count == 0);
    assert(strcmp(opts->udp_hostname, "first.example") == 0 && opts->udp_portno == 23456);
    assert_sends_to(opts, 0xC0000201U, 23456);

    static const retarget_refusal refusals[] = {
        {.resolve_fails = 1, .port = 30000, .closed = 0},
        {.create_fail_at = 1, .port = 30000, .closed = 0},
        {.create_fail_at = 2, .port = 30000, .closed = 1},
        {.setsockopt_fail_at = 1, .port = 30000, .closed = 1},
        {.setsockopt_fail_at = 2, .port = 30000, .closed = 2},
        {.port = 65534, .closed = 0},
        {.port = 0, .closed = 0},
        {.port = -5, .closed = 0},
        {.long_host = 1, .port = 30000, .closed = 0},
    };
    for (size_t i = 0; i < sizeof refusals / sizeof refusals[0]; i++) {
        expect_refused(opts, &refusals[i]);
    }

    reset_stubs();
    g_create_next = (dsd_socket_t)40;
    g_resolve_addr = 0xC0000202U;
    assert(udp_audio_retarget(opts, "second.example", 30000) == 0);
    assert(g_resolve_count == 1 && strcmp(g_last_resolve_host, "second.example") == 0);
    assert(g_closed_count == 2 && was_closed((dsd_socket_t)20) && was_closed((dsd_socket_t)21));
    assert(opts->udp_sockfd == (dsd_socket_t)40 && opts->udp_sockfdA == (dsd_socket_t)41);
    assert(strcmp(opts->udp_hostname, "second.example") == 0 && opts->udp_portno == 30000);
    assert_sends_to(opts, 0xC0000202U, 30000);

    /* Descriptor 0 is a socket: closed once; no analog socket open closes nothing for it. */
    opts->udp_sockfd = (dsd_socket_t)0;
    opts->udp_sockfdA = DSD_INVALID_SOCKET;
    reset_stubs();
    g_create_next = (dsd_socket_t)50;
    assert(udp_audio_retarget(opts, "second.example", 65533) == 0);
    assert(g_closed_count == 1 && was_closed((dsd_socket_t)0));
    free(opts);
    return 0;
}

int
main(void) {
    int rc = 0;
    rc |= test_udp_retarget();
    rc |= test_udp_connect_failures();
    rc |= test_udp_connect_success_and_send_paths();
    rc |= test_udp_send_failures_are_rate_limited();
    rc |= test_m17_connect_send_and_receive();
    rc |= test_m17_receiver_keeps_the_audio_output();
    rc |= test_m17_receive_error_classification();
    rc |= test_m17_connect_failures();
    rc |= test_udp_bind_paths();
    return rc;
}
