// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * Issue #1023: an M17 session (the stream encoder -fZ, the BERT generator -fB, the packet encoder -fP, the UDP/IP frame
 * receiver -fU) does everything that can refuse it before the engine's lifecycle start: a refusal starts no frontend
 * and sends nothing (B9: an input the stream encoder cannot read says so). A Stop requested during the start sends
 * nothing either: no dead air, no preamble, no packet (B10). What a session opened before the start is the engine's to
 * close, once.
 *
 * The engine installs its M17 UDP hooks at each run's start, which would replace a test's fakes: where GNU ld --wrap
 * reaches the installer (DSD_TEST_M17_PREPARE_WRAP), the fakes go in right after it. The B8 case (#1057) needs no wrap:
 * the receiver, prepared through the real backend on loopback, takes a frame from one port while the UDP audio output
 * sends to another, and the audio goes to the output's target.
 */

#include <dsd-neo/core/init.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/engine/engine.h>
#include <dsd-neo/io/udp_audio.h>
#include <dsd-neo/io/udp_socket_connect.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/platform/sockets.h>
#include <dsd-neo/platform/timing.h>
#include <dsd-neo/protocol/m17/m17.h>
#include <dsd-neo/runtime/exitflag.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/m17_udp_hooks.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if !DSD_PLATFORM_WIN_NATIVE
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#endif
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/state_fwd.h"
#include "src/engine/engine_hooks_install.h"
#include "test_support.h"

#ifdef USE_CODEC2
#include <codec2/codec2.h>
#endif

static int
expect_true(const char* tag, int cond) {
    if (!cond) {
        DSD_FPRINTF(stderr, "FAIL: %s\n", tag);
        return 1;
    }
    return 0;
}

/* The loopback port @p sock is bound to, 0 when it cannot be read. */
static int
bound_port(dsd_socket_t sock) {
    struct sockaddr_in sa;
    DSD_MEMSET(&sa, 0, sizeof(sa));
#if DSD_PLATFORM_WIN_NATIVE
    int len = (int)sizeof(sa);
#else
    socklen_t len = (socklen_t)sizeof(sa);
#endif
    if (getsockname(sock, (struct sockaddr*)&sa, &len) != 0) {
        return 0;
    }
    return (int)ntohs(sa.sin_port);
}

/* A UDP socket bound to an ephemeral loopback port, with a short receive timeout. */
static dsd_socket_t
loopback_socket(int* port) {
    const dsd_socket_t sock = dsd_socket_create(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock == DSD_INVALID_SOCKET) {
        return DSD_INVALID_SOCKET;
    }
    struct sockaddr_in sa;
    DSD_MEMSET(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port = 0;
    if (dsd_socket_bind(sock, (const struct sockaddr*)&sa, (int)sizeof(sa)) != 0
        || dsd_socket_set_recv_timeout(sock, 20U) != 0) {
        (void)dsd_socket_close(sock);
        return DSD_INVALID_SOCKET;
    }
    *port = bound_port(sock);
    return sock;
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

/* One datagram from @p sock within about a second, or -1. */
static int
receive_within(dsd_socket_t sock, uint8_t* buf, size_t len) {
    for (int i = 0; i < 50; i++) {
        const int got = dsd_socket_recv(sock, buf, len, 0);
        if (got > 0) {
            return got;
        }
    }
    return -1;
}

/* B8 (#1057): with the receiver bound and the UDP audio output open, a frame from the M17 sender's port leaves the
   audio output where it was, and the receiver's close leaves the output open. */
static int
receiver_exchange(dsd_opts* opts, dsd_state* state, dsd_socket_t target, dsd_socket_t sender, dsd_socket_t output) {
    struct sockaddr_in to;
    DSD_MEMSET(&to, 0, sizeof(to));
    to.sin_family = AF_INET;
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    to.sin_port = htons((uint16_t)bound_port(opts->m17_ip_rx_sock));
    const uint8_t frame[4] = {0x4D, 0x31, 0x37, 0x20};
    int rc = expect_true("B8: the sender sends a frame",
                         dsd_socket_sendto(sender, frame, sizeof frame, 0, (const struct sockaddr*)&to, (int)sizeof(to))
                             == (int)sizeof frame);
    uint8_t got[1000];
    int received = 0;
    for (int i = 0; i < 200 && received <= 0; i++) {
        received = dsd_m17_udp_hook_receiver(opts, got);
        if (received == 0) {
            dsd_sleep_ms(5U);
        }
    }
    rc |= expect_true("B8: the receiver takes the frame", received == (int)sizeof frame);

    const uint8_t audio[4] = {1, 2, 3, 4};
    udp_socket_blaster(opts, state, sizeof audio, audio);
    uint8_t heard[16];
    rc |= expect_true("B8: the audio reaches the -o udp target",
                      receive_within(target, heard, sizeof heard) == 4 && memcmp(heard, audio, sizeof audio) == 0);
    rc |= expect_true("B8: no audio goes back to the M17 sender", dsd_socket_recv(sender, heard, sizeof heard, 0) <= 0);

    /* The engine's close is the platform's: the receiver's socket is gone, not only marked (nothing opens a socket in
       between to take its number). */
    const dsd_socket_t rx = opts->m17_ip_rx_sock;
    m17_ip_receiver_close(opts);
    rc |= expect_true("B8: the receiver's socket is marked closed", opts->m17_ip_rx_sock == DSD_INVALID_SOCKET);
    rc |= expect_true("B8: the engine's close released the receiver's socket", socket_is_open(rx) == 0);
    rc |= expect_true("B8: the output's socket stays open", opts->udp_sockfd == output);
    return rc;
}

/* The #1057 case's sockets: the -o udp listener, the M17 sender, and the session's UDP audio output and receiver. */
static int
receiver_case_open(dsd_opts* opts, dsd_state* state, dsd_socket_t* target, dsd_socket_t* sender) {
    int target_port = 0;
    int sender_port = 0;
    *target = loopback_socket(&target_port);
    *sender = loopback_socket(&sender_port);
    int rc = expect_true("B8: loopback sockets", *target != DSD_INVALID_SOCKET && *sender != DSD_INVALID_SOCKET
                                                     && target_port > 0 && sender_port > 0);
    if (rc != 0) {
        return rc;
    }
    DSD_SNPRINTF(opts->udp_hostname, sizeof opts->udp_hostname, "%s", "127.0.0.1");
    opts->udp_portno = target_port;
    rc |= expect_true("B8: the UDP audio output opens", udp_socket_connect(opts, state) == 0);
    if (rc != 0) {
        return rc;
    }
    /* Should the receiver read the output's socket instead of its own, the read ends at this timeout (no frame goes
       to that socket) and the case reports it, instead of waiting for ever. */
    rc |= expect_true("B8: the output's socket takes a receive timeout",
                      dsd_socket_set_recv_timeout(opts->udp_sockfd, 20U) == 0);
    const dsd_socket_t output = opts->udp_sockfd;
    DSD_SNPRINTF(opts->m17_hostname, sizeof opts->m17_hostname, "%s", "127.0.0.1");
    opts->m17_portno = 0;
    rc |= expect_true("B8: the receiver binds", m17_ip_receiver_open(opts) == 0);
    rc |= expect_true("B8: the receiver has a socket of its own",
                      opts->m17_ip_rx_sock != DSD_INVALID_SOCKET && opts->m17_ip_rx_sock != output);
    rc |= expect_true("B8: the output keeps its socket", opts->udp_sockfd == output);
    return rc;
}

/* B8 (#1057): with -fU and -o udp, a frame from the M17 sender's port leaves the audio output where it was. The
   receiver is prepared as the engine prepares it: m17_ip_receiver_open() through the backend the engine installs
   (dsd_engine_m17_udp_hooks_install(), wrapped where the wrap applies, with its test doubles off here). A failed
   set-up stops the case before it uses what did not open. */
static int
test_receiver_keeps_the_udp_audio_output(void) {
    if (expect_true("B8: socket layer", dsd_socket_init() == 0) != 0) {
        return 1;
    }
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    if (expect_true("B8: fixtures", opts != NULL && state != NULL) != 0) {
        free(opts);
        free(state);
        dsd_socket_cleanup();
        return 1;
    }
    opts->udp_sockfd = DSD_INVALID_SOCKET;
    opts->m17_ip_rx_sock = DSD_INVALID_SOCKET;
    dsd_engine_m17_udp_hooks_install();

    dsd_socket_t target = DSD_INVALID_SOCKET;
    dsd_socket_t sender = DSD_INVALID_SOCKET;
    int rc = receiver_case_open(opts, state, &target, &sender);
    if (rc == 0) {
        rc |= receiver_exchange(opts, state, target, sender, opts->udp_sockfd);
    }

    if (opts->m17_ip_rx_sock != DSD_INVALID_SOCKET) {
        m17_ip_receiver_close(opts);
    }
    if (opts->udp_sockfd != DSD_INVALID_SOCKET) {
        (void)dsd_socket_close(opts->udp_sockfd);
        opts->udp_sockfd = DSD_INVALID_SOCKET;
    }
    if (target != DSD_INVALID_SOCKET) {
        (void)dsd_socket_close(target);
    }
    if (sender != DSD_INVALID_SOCKET) {
        (void)dsd_socket_close(sender);
    }
    dsd_m17_udp_hooks_set((dsd_m17_udp_hooks){0});
    free(state);
    free(opts);
    /* Paired with the init above once the sockets are closed (WSAStartup/WSACleanup on Windows). */
    dsd_socket_cleanup();
    return rc;
}

#ifdef DSD_TEST_M17_PREPARE_WRAP

/* The fakes the wrapped installer puts in after the engine's own, when a case asks for them. */
static int g_fakes_on;
static dsd_m17_udp_hooks g_fakes;
static int g_start_calls;
static int g_connect_calls;
static int g_bind_calls;
static int g_receiver_calls;
static int g_blaster_calls;
static int g_connect_result;
/* The real socket a fake opened, how often the fake backend's close got it, and how often the platform closed it. */
static dsd_socket_t g_opened = DSD_INVALID_SOCKET;
static int g_backend_closes;
static int g_opened_closes;
/* The receive timeout's refusal, and the socket it was refused for. */
static int g_refuse_timeout;
static dsd_socket_t g_timeout_sock = DSD_INVALID_SOCKET;
static int g_timeout_sock_closes;

// NOLINTBEGIN(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp, misc-use-internal-linkage)
void __real_dsd_engine_m17_udp_hooks_install(void);
void __wrap_dsd_engine_m17_udp_hooks_install(void);
int __real_dsd_socket_set_recv_timeout(dsd_socket_t sock, unsigned int timeout_ms);
int __wrap_dsd_socket_set_recv_timeout(dsd_socket_t sock, unsigned int timeout_ms);
int __real_dsd_socket_close(dsd_socket_t sock);
int __wrap_dsd_socket_close(dsd_socket_t sock);

void
__wrap_dsd_engine_m17_udp_hooks_install(void) {
    __real_dsd_engine_m17_udp_hooks_install();
    if (g_fakes_on) {
        dsd_m17_udp_hooks_set(g_fakes);
    }
}

int
__wrap_dsd_socket_set_recv_timeout(dsd_socket_t sock, unsigned int timeout_ms) {
    if (g_refuse_timeout) {
        g_timeout_sock = sock;
        return -1;
    }
    return __real_dsd_socket_set_recv_timeout(sock, timeout_ms);
}

int
__wrap_dsd_socket_close(dsd_socket_t sock) {
    if (g_opened != DSD_INVALID_SOCKET && sock == g_opened) {
        g_opened_closes++;
    }
    if (g_timeout_sock != DSD_INVALID_SOCKET && sock == g_timeout_sock) {
        g_timeout_sock_closes++;
    }
    return __real_dsd_socket_close(sock);
}

// NOLINTEND(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp, misc-use-internal-linkage)

/* A connect that opens a real socket, as the backend does, or refuses with g_connect_result. */
static int
fake_connect(dsd_opts* opts, dsd_state* state) {
    (void)state;
    g_connect_calls++;
    if (g_connect_result != 0) {
        return g_connect_result;
    }
    opts->m17_udp_sock = dsd_socket_create(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    g_opened = opts->m17_udp_sock;
    return opts->m17_udp_sock == DSD_INVALID_SOCKET ? -1 : 0;
}

static dsd_socket_t
fake_bind_refused(char* hostname, int portno) {
    (void)hostname;
    (void)portno;
    g_bind_calls++;
    return DSD_INVALID_SOCKET;
}

static dsd_socket_t
fake_bind(char* hostname, int portno) {
    (void)hostname;
    (void)portno;
    g_bind_calls++;
    g_opened = dsd_socket_create(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    return g_opened;
}

/* The backend's close: what the backend opened goes back through it (and from it to the platform). */
static int
fake_close(dsd_socket_t sock) {
    if (g_opened != DSD_INVALID_SOCKET && sock == g_opened) {
        g_backend_closes++;
    }
    return dsd_socket_close(sock);
}

static int
fake_receiver(const dsd_opts* opts, void* data) {
    (void)opts;
    (void)data;
    g_receiver_calls++;
    return -1;
}

static int
fake_blaster(const dsd_opts* opts, dsd_state* state, size_t nsam, const void* data) {
    (void)opts;
    (void)state;
    (void)nsam;
    (void)data;
    g_blaster_calls++;
    return 0;
}

static int
start_counted(dsd_opts* opts, dsd_state* state, void* context) {
    (void)opts;
    (void)state;
    (void)context;
    g_start_calls++;
    return 0;
}

static int
start_stopped(dsd_opts* opts, dsd_state* state, void* context) {
    (void)opts;
    (void)state;
    (void)context;
    g_start_calls++;
    dsd_exitflag_store(1);
    return 0;
}

static int
start_refused(dsd_opts* opts, dsd_state* state, void* context) {
    (void)opts;
    (void)state;
    (void)context;
    g_start_calls++;
    return -1;
}

/* What the run logged (the tap, installed once). */
static char g_log[8192];

static void
log_tap(dsd_neo_log_level_t level, const char* text, void* ctx) {
    (void)level;
    (void)ctx;
    const size_t used = strlen(g_log);
    DSD_SNPRINTF(g_log + used, sizeof(g_log) - used, "%s", text);
}

typedef enum { MODE_STR = 0, MODE_BRT = 1, MODE_PKT = 2, MODE_IP = 3 } m17_mode;

typedef struct {
    char dir[DSD_TEST_PATH_MAX];
    char capture[DSD_TEST_PATH_MAX];
    char wav[DSD_TEST_PATH_MAX];
    dsd_opts* opts;
    dsd_state* state;
} m17_run;

static void run_close(m17_run* run);

/* A session of @p mode on fresh options, M17 UDP/IP output on, the RF it sends written to a symbol capture. */
static int
run_open(m17_run* run, m17_mode mode) {
    DSD_MEMSET(run, 0, sizeof(*run));
    if (!dsd_test_mkdtemp(run->dir, sizeof run->dir, "dsdneo_m17_prepare")
        || dsd_test_path_join(run->capture, sizeof run->capture, run->dir, "rf.bin") != 0
        || dsd_test_path_join(run->wav, sizeof run->wav, run->dir, "input.wav") != 0) {
        return 1;
    }
    run->opts = (dsd_opts*)calloc(1, sizeof(*run->opts));
    run->state = (dsd_state*)calloc(1, sizeof(*run->state));
    if (!run->opts || !run->state) {
        /* Neither was initialised: free them as they are, so run_close() has nothing of them to release. */
        free(run->opts);
        free(run->state);
        run->opts = NULL;
        run->state = NULL;
        return 1;
    }
    initOpts(run->opts);
    initState(run->state);
    if (run->state->init_failed) {
        /* A partly initialized state must not reach the engine (core/init.h). */
        run_close(run);
        return 1;
    }
    run->opts->audio_out_type = 9;
    DSD_SNPRINTF(run->opts->audio_out_dev, sizeof run->opts->audio_out_dev, "%s", "null");
    DSD_SNPRINTF(run->opts->audio_in_dev, sizeof run->opts->audio_in_dev, "%s", "-");
    run->opts->m17encoder = mode == MODE_STR ? 1 : 0;
    run->opts->m17encoderbrt = mode == MODE_BRT ? 1 : 0;
    run->opts->m17encoderpkt = mode == MODE_PKT ? 1 : 0;
    run->opts->m17decoderip = mode == MODE_IP ? 1 : 0;
    run->opts->m17_use_ip = mode == MODE_IP ? 0 : 1;
    run->opts->symbol_out_f = dsd_fopen_private(run->capture, "w+b");
    run->state->config_autosave_enabled = 0;
    g_start_calls = 0;
    g_connect_calls = 0;
    g_bind_calls = 0;
    g_receiver_calls = 0;
    g_blaster_calls = 0;
    g_connect_result = 0;
    g_opened = DSD_INVALID_SOCKET;
    g_backend_closes = 0;
    g_opened_closes = 0;
    g_refuse_timeout = 0;
    g_timeout_sock = DSD_INVALID_SOCKET;
    g_timeout_sock_closes = 0;
    g_log[0] = '\0';
    g_fakes = (dsd_m17_udp_hooks){
        .udp_bind = fake_bind,
        .connect = fake_connect,
        .receiver = fake_receiver,
        .blaster = fake_blaster,
        .close = fake_close,
    };
    g_fakes_on = 1;
    return run->opts->symbol_out_f != NULL ? 0 : 1;
}

static void run_close(m17_run* run);

/* run_open() for the case @p tag: on a failed set-up, says so, releases what it had and returns nonzero, so the case
   stops before it uses the fixture. */
static int
run_open_case(m17_run* run, m17_mode mode, const char* tag) {
    if (run_open(run, mode) == 0) {
        return 0;
    }
    DSD_FPRINTF(stderr, "FAIL: %s: set up\n", tag);
    run_close(run);
    return 1;
}

/* The bytes the session sent over RF (its symbol capture). */
static long
run_rf_bytes(const m17_run* run) {
    FILE* f = dsd_fopen_existing_regular_file(run->capture, "rb");
    if (!f) {
        return -1L;
    }
    long n = -1L;
    if (fseek(f, 0L, SEEK_END) == 0) {
        n = ftell(f);
    }
    (void)fclose(f);
    return n;
}

static void
run_close(m17_run* run) {
    if (run->state) {
        freeState(run->state);
        free(run->state);
    }
    if (run->opts) {
        if (run->opts->symbol_out_f) {
            (void)fclose(run->opts->symbol_out_f);
        }
        free(run->opts);
    }
    if (run->dir[0] != '\0') {
        (void)dsd_remove_file(run->capture);
        (void)dsd_remove_file(run->wav);
        (void)dsd_test_rmdir(run->dir);
    }
    run->opts = NULL;
    run->state = NULL;
    g_fakes_on = 0;
    g_refuse_timeout = 0;
    dsd_exitflag_store(0);
}

/* A refused preparation: the run fails, the start hook never runs, nothing was sent over RF or UDP, and whatever the
   preparation had opened was closed. */
static int
expect_refused(const char* tag, const m17_run* run, int result) {
    char what[200];
    int rc = 0;
    DSD_SNPRINTF(what, sizeof what, "%s: the run fails", tag);
    rc |= expect_true(what, result != 0);
    DSD_SNPRINTF(what, sizeof what, "%s: no start", tag);
    rc |= expect_true(what, g_start_calls == 0);
    DSD_SNPRINTF(what, sizeof what, "%s: nothing sent over RF", tag);
    rc |= expect_true(what, run_rf_bytes(run) == 0L);
    DSD_SNPRINTF(what, sizeof what, "%s: nothing sent over UDP", tag);
    rc |= expect_true(what, g_blaster_calls == 0);
    return rc;
}

static int
test_refused_preparations(void) {
    static m17_run run;
    int rc = 0;

    /* STR: the M17 UDP/IP output refused. */
    if (run_open_case(&run, MODE_STR, "STR UDP refused") != 0) {
        return 1;
    }
    g_connect_result = -1;
    const dsd_engine_lifecycle_hooks counted = {.start = start_counted};
    int result = dsd_engine_run_with_lifecycle(run.opts, run.state, &counted);
    rc |= expect_refused("STR UDP refused", &run, result);
    rc |= expect_true("STR UDP refused: the connect was tried", g_connect_calls == 1);
    run_close(&run);

#ifdef USE_CODEC2
    /* STR: no Codec2 3200 encoder (an earlier session's cleanup destroyed it). The UDP output, opened last, is never
       opened. */
    if (run_open_case(&run, MODE_STR, "STR bad codec") != 0) {
        return 1;
    }
    if (run.state->codec2_3200 != NULL) {
        codec2_destroy(run.state->codec2_3200);
    }
    run.state->codec2_3200 = NULL;
    result = dsd_engine_run_with_lifecycle(run.opts, run.state, &counted);
    rc |= expect_refused("STR bad codec", &run, result);
    rc |= expect_true("STR bad codec: no UDP output opened", g_connect_calls == 0);
    rc |= expect_true("STR bad codec: says why", strstr(g_log, "no Codec2 3200 encoder") != NULL);
    run_close(&run);
#endif

    /* B9: STR on an input it cannot read (a WAV file): said before anything else, nothing opened or sent. */
    if (run_open_case(&run, MODE_STR, "STR WAV input") != 0) {
        return 1;
    }
    {
        FILE* wav = dsd_fopen_private(run.wav, "wb");
        static const unsigned char header[44] = {'R', 'I', 'F', 'F', 36, 0, 0,   0,   'W', 'A', 'V', 'E', 'f', 'm', 't',
                                                 ' ', 16,  0,   0,   0,  1, 0,   1,   0,   64,  31,  0,   0,   128, 62,
                                                 0,   0,   2,   0,   16, 0, 'd', 'a', 't', 'a', 0,   0,   0,   0};
        rc |= expect_true("STR WAV input: the WAV",
                          wav != NULL && fwrite(header, 1U, sizeof header, wav) == sizeof header);
        if (wav) {
            (void)fclose(wav);
        }
    }
    DSD_SNPRINTF(run.opts->audio_in_dev, sizeof run.opts->audio_in_dev, "%s", run.wav);
    result = dsd_engine_run_with_lifecycle(run.opts, run.state, &counted);
    rc |= expect_refused("STR WAV input", &run, result);
    rc |= expect_true("STR WAV input: no UDP output opened", g_connect_calls == 0);
    rc |= expect_true("STR WAV input: says why", strstr(g_log, "M17 stream encoder cannot read the input") != NULL);
    run_close(&run);

    /* PKT: the M17 UDP/IP output refused. */
    if (run_open_case(&run, MODE_PKT, "PKT UDP refused") != 0) {
        return 1;
    }
    g_connect_result = 9;
    result = dsd_engine_run_with_lifecycle(run.opts, run.state, &counted);
    rc |= expect_refused("PKT UDP refused", &run, result);
    rc |= expect_true("PKT UDP refused: the connect was tried", g_connect_calls == 1);
    run_close(&run);
    return rc;
}

/* The receiver's refusals, and a refused start after a preparation that succeeded. */
static int
test_refused_receiver_and_start(void) {
    static m17_run run;
    const dsd_engine_lifecycle_hooks counted = {.start = start_counted};
    const dsd_engine_lifecycle_hooks refused = {.start = start_refused};
    int rc = 0;

    /* IP: the bind refused. */
    if (run_open_case(&run, MODE_IP, "IP bind refused") != 0) {
        return 1;
    }
    g_fakes.udp_bind = fake_bind_refused;
    int result = dsd_engine_run_with_lifecycle(run.opts, run.state, &counted);
    rc |= expect_refused("IP bind refused", &run, result);
    rc |= expect_true("IP bind refused: the bind was tried", g_bind_calls == 1);
    rc |= expect_true("IP bind refused: nothing received", g_receiver_calls == 0);
    run_close(&run);

    /* IP: the real bind, its receive timeout refused: the bound socket is closed at once and the start refused. Should
       the bind keep the socket anyway, the start hook refuses, so the run ends there instead of waiting in a receive
       with no sender; the "no start" check still reports it. */
    if (run_open_case(&run, MODE_IP, "IP timeout refused") != 0) {
        return 1;
    }
    g_fakes_on = 0;
    g_refuse_timeout = 1;
    DSD_SNPRINTF(run.opts->m17_hostname, sizeof run.opts->m17_hostname, "%s", "127.0.0.1");
    run.opts->m17_portno = 0;
    result = dsd_engine_run_with_lifecycle(run.opts, run.state, &refused);
    rc |= expect_refused("IP timeout refused", &run, result);
    rc |= expect_true("IP timeout refused: the timeout was asked for", g_timeout_sock != DSD_INVALID_SOCKET);
    rc |= expect_true("IP timeout refused: its socket closed once", g_timeout_sock_closes == 1);
    rc |= expect_true("IP timeout refused: no receiver socket kept", run.opts->m17_ip_rx_sock == DSD_INVALID_SOCKET);
    run_close(&run);

    /* A preparation that succeeded, then a refused start: the socket is the engine's, closed once by its cleanup. */
    if (run_open_case(&run, MODE_STR, "STR start refused") != 0) {
        return 1;
    }
    result = dsd_engine_run_with_lifecycle(run.opts, run.state, &refused);
    rc |= expect_true("STR start refused: the run fails", result != 0);
    rc |= expect_true("STR start refused: nothing sent over RF", run_rf_bytes(&run) == 0L);
    rc |= expect_true("STR start refused: the UDP output closed once, through its backend",
                      g_backend_closes == 1 && g_opened_closes == 1);
    rc |= expect_true("STR start refused: marked closed", run.opts->m17_udp_sock == DSD_INVALID_SOCKET);
    run_close(&run);
    return rc;
}

/* B10: a Stop during the start (the Android app's Stop pressed while it starts) ends each mode before it sends
   anything; what the preparation opened is closed once by the engine's cleanup. */
static int
test_stop_during_the_start(void) {
    static m17_run run;
    const dsd_engine_lifecycle_hooks stopped = {.start = start_stopped};

    static const struct {
        const char* tag;
        m17_mode mode;
        int opens_socket;
    } modes[] = {
        {"STR stopped at the start", MODE_STR, 1},
        {"BRT stopped at the start", MODE_BRT, 0},
        {"PKT stopped at the start", MODE_PKT, 1},
        {"IP stopped at the start", MODE_IP, 1},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof modes / sizeof modes[0]; i++) {
        char what[200];
        if (run_open_case(&run, modes[i].mode, modes[i].tag) != 0) {
            rc = 1;
            continue;
        }
        const int result = dsd_engine_run_with_lifecycle(run.opts, run.state, &stopped);
        DSD_SNPRINTF(what, sizeof what, "%s: the run ends cleanly", modes[i].tag);
        rc |= expect_true(what, result == 0);
        DSD_SNPRINTF(what, sizeof what, "%s: started once", modes[i].tag);
        rc |= expect_true(what, g_start_calls == 1);
        DSD_SNPRINTF(what, sizeof what, "%s: no dead air, preamble or packet over RF", modes[i].tag);
        rc |= expect_true(what, run_rf_bytes(&run) == 0L);
        DSD_SNPRINTF(what, sizeof what, "%s: nothing sent or received over UDP", modes[i].tag);
        rc |= expect_true(what, g_blaster_calls == 0 && g_receiver_calls == 0);
        if (modes[i].opens_socket) {
            DSD_SNPRINTF(what, sizeof what, "%s: the prepared socket closed once, through its backend", modes[i].tag);
            rc |= expect_true(what, g_opened != DSD_INVALID_SOCKET && g_backend_closes == 1 && g_opened_closes == 1);
        }
        DSD_SNPRINTF(what, sizeof what, "%s: the M17 sockets are marked closed", modes[i].tag);
        rc |= expect_true(what, run.opts->m17_udp_sock == DSD_INVALID_SOCKET
                                    && run.opts->m17_ip_rx_sock == DSD_INVALID_SOCKET);
        run_close(&run);
    }
    return rc;
}

#endif /* DSD_TEST_M17_PREPARE_WRAP */

int
main(void) {
    int rc = test_receiver_keeps_the_udp_audio_output();
#ifdef DSD_TEST_M17_PREPARE_WRAP
    dsd_neo_log_set_tap(log_tap, NULL);
    rc |= test_refused_preparations();
    rc |= test_refused_receiver_and_start();
    rc |= test_stop_during_the_start();
#endif
    if (rc == 0) {
        DSD_FPRINTF(stderr, "ENGINE_M17_PREPARE: OK\n");
    }
    return rc;
}
