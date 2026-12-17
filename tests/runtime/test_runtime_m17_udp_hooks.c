// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <assert.h>
#include <dsd-neo/runtime/m17_udp_hooks.h>
#include <stdlib.h>

#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/state_fwd.h"
#include "dsd-neo/platform/platform.h"
#include "dsd-neo/platform/sockets.h"
#if !DSD_PLATFORM_WIN_NATIVE
#include <sys/socket.h>
#endif

static int g_udp_bind_calls = 0;
static int g_connect_calls = 0;
static int g_receiver_calls = 0;
static int g_blaster_calls = 0;
static char* g_last_hostname = NULL;
static int g_last_portno = 0;
static const dsd_opts* g_last_opts = NULL;
static dsd_state* g_last_state = NULL;
static size_t g_last_nsam = 0;
static const void* g_last_data = NULL;
static int g_close_calls = 0;
static dsd_socket_t g_last_closed = DSD_INVALID_SOCKET;

static void
reset_state(void) {
    g_udp_bind_calls = 0;
    g_connect_calls = 0;
    g_receiver_calls = 0;
    g_blaster_calls = 0;
    g_last_hostname = NULL;
    g_last_portno = 0;
    g_last_opts = NULL;
    g_last_state = NULL;
    g_last_nsam = 0;
    g_last_data = NULL;
    g_close_calls = 0;
    g_last_closed = DSD_INVALID_SOCKET;
}

/* Issue #1023: a session releases what the backend opened through the backend's own close. */
static int
fake_close(dsd_socket_t sock) {
    g_close_calls++;
    g_last_closed = sock;
    return 44;
}

static dsd_socket_t
fake_udp_bind(char* hostname, int portno) {
    g_udp_bind_calls++;
    g_last_hostname = hostname;
    g_last_portno = portno;
    return (dsd_socket_t)123;
}

static int
fake_connect(dsd_opts* opts, dsd_state* state) {
    g_connect_calls++;
    if (opts) {
        ((unsigned char*)opts)[0] = 0U;
    }
    g_last_opts = opts;
    g_last_state = state;
    return 11;
}

static int
fake_receiver(const dsd_opts* opts, void* data) {
    g_receiver_calls++;
    if (data) {
        ((unsigned char*)data)[0] = 0U;
    }
    g_last_opts = opts;
    g_last_data = data;
    return 22;
}

static int
fake_blaster(const dsd_opts* opts, dsd_state* state, size_t nsam, const void* data) {
    g_blaster_calls++;
    g_last_opts = opts;
    g_last_state = state;
    g_last_nsam = nsam;
    g_last_data = data;
    return 33;
}

/* 1 when @p sock is an open datagram socket, 0 when it is not. */
static int
socket_is_open(dsd_socket_t sock) {
    int type = 0;
    int len = (int)sizeof(type);
    if (dsd_socket_getsockopt(sock, SOL_SOCKET, SO_TYPE, &type, &len) != 0) {
        return 0;
    }
    return type == SOCK_DGRAM ? 1 : 0;
}

int
main(void) {
    dsd_m17_udp_hooks_set((dsd_m17_udp_hooks){0});
    assert(dsd_m17_udp_socket_is_valid(DSD_INVALID_SOCKET) == 0);
    assert(dsd_m17_udp_socket_is_valid((dsd_socket_t)0) == 1);
    assert(dsd_m17_udp_socket_is_valid((dsd_socket_t)123) == 1);
    assert(dsd_m17_udp_hook_udp_bind(NULL, 0) == DSD_INVALID_SOCKET);
    assert(dsd_m17_udp_hook_connect(NULL, NULL) == -1);
    assert(dsd_m17_udp_hook_receiver(NULL, NULL) == -1);
    assert(dsd_m17_udp_hook_blaster(NULL, NULL, 0, NULL) == -1);

    dsd_opts* opts = (dsd_opts*)calloc(1, 1);
    dsd_state* state = (dsd_state*)calloc(1, 1);
    assert(opts != NULL);
    assert(state != NULL);

    unsigned char data[16] = {0};
    char hostname[] = "127.0.0.1";

    /* Issue #1023: with no close hook, nothing reaches the platform's close. A backend without one may hand out
       descriptors of its own; a real socket stands in for such a value here and must stay open, with no backend at all
       and with a backend that has every entry but close. */
    assert(dsd_socket_init() == 0);
    const dsd_socket_t real = dsd_socket_create(AF_INET, SOCK_DGRAM, 0);
    assert(real != DSD_INVALID_SOCKET);
    assert(socket_is_open(real) == 1);
    assert(dsd_m17_udp_hook_close(real) == -1);
    assert(socket_is_open(real) == 1);
    dsd_m17_udp_hooks_set((dsd_m17_udp_hooks){
        .udp_bind = fake_udp_bind,
        .connect = fake_connect,
        .receiver = fake_receiver,
        .blaster = fake_blaster,
    });
    assert(dsd_m17_udp_hook_close(real) == -1);
    assert(socket_is_open(real) == 1);
    assert(dsd_socket_close(real) == 0);

    reset_state();

    dsd_m17_udp_hooks_set((dsd_m17_udp_hooks){
        .udp_bind = fake_udp_bind,
        .connect = fake_connect,
        .receiver = fake_receiver,
        .blaster = fake_blaster,
        .close = fake_close,
    });

    dsd_socket_t sock = dsd_m17_udp_hook_udp_bind(hostname, 789);
    assert(sock == (dsd_socket_t)123);
    assert(g_udp_bind_calls == 1);
    assert(g_last_hostname == hostname);
    assert(g_last_portno == 789);

    reset_state();
    assert(dsd_m17_udp_hook_connect(opts, state) == 11);
    assert(g_connect_calls == 1);
    assert(g_last_opts == opts);
    assert(g_last_state == state);

    reset_state();
    assert(dsd_m17_udp_hook_receiver(opts, data) == 22);
    assert(g_receiver_calls == 1);
    assert(g_last_opts == opts);
    assert(g_last_data == data);

    reset_state();
    assert(dsd_m17_udp_hook_blaster(opts, state, 456u, data) == 33);
    assert(g_blaster_calls == 1);
    assert(g_last_opts == opts);
    assert(g_last_state == state);
    assert(g_last_nsam == 456u);
    assert(g_last_data == data);

    /* Descriptor 0 is a socket like any other: it reaches the installed close as it is. */
    reset_state();
    assert(dsd_m17_udp_hook_close((dsd_socket_t)0) == 44);
    assert(g_close_calls == 1);
    assert(g_last_closed == (dsd_socket_t)0);
    dsd_m17_udp_hooks_set((dsd_m17_udp_hooks){0});
    dsd_socket_cleanup();

    free(state);
    free(opts);
    return 0;
}
