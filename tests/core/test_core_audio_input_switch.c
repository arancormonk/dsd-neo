// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * The runtime input switch (issue #634): the new input opens before the old one closes, a switch that cannot open its
 * input changes nothing, and one that does names the input, resets the PCM stream and follows its rate. Files are real,
 * written into a temporary working directory; UDP and TCP run through fake network-audio hooks that record what the
 * switch asks of them.
 */

#include <dsd-neo/core/audio.h>
#include <dsd-neo/core/audio_input_switch.h>
#include <dsd-neo/core/input_level.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/dsp/frame_sync.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/platform/sockets.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/input_failure.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/net_audio_input_hooks.h>
#include <errno.h>
#include <sndfile.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#if !DSD_PLATFORM_WIN_NATIVE
#include <sys/socket.h>
#include <sys/stat.h>
#endif

#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "test_support.h"

static int
expect_true(const char* label, int cond) {
    if (!cond) {
        DSD_FPRINTF(stderr, "FAIL: %s\n", label);
        return 1;
    }
    return 0;
}

static int
expect_int_eq(const char* label, int got, int want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "FAIL: %s (got %d want %d)\n", label, got, want);
        return 1;
    }
    return 0;
}

static int
expect_str_eq(const char* label, const char* got, const char* want) {
    if (strcmp(got, want) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s (got \"%s\" want \"%s\")\n", label, got, want);
        return 1;
    }
    return 0;
}

/* --- Fake network-audio hooks: what the switch asks of the UDP and TCP backends. --- */

static int g_udp_ctx_token;
static int g_tcp_ctx_tokens[4];
static char g_udp_log[256];
static int g_udp_fail_port = -1;
static int g_udp_fail_all;
static int g_udp_last_rate;
static int g_tcp_open_fail;
static int g_tcp_opens;
static int g_tcp_closes;

static void
udp_log(const char* entry) {
    const size_t used = strlen(g_udp_log);
    DSD_SNPRINTF(g_udp_log + used, sizeof g_udp_log - used, "%s%s", used ? " " : "", entry);
}

static int
fake_udp_start(dsd_opts* opts, const char* bindaddr, int port, int samplerate) {
    char entry[64];
    DSD_SNPRINTF(entry, sizeof entry, "start:%s:%d", bindaddr, port);
    udp_log(entry);
    g_udp_last_rate = samplerate;
    if (opts->udp_in_ctx || g_udp_fail_all || port == g_udp_fail_port) {
        return -1;
    }
    opts->udp_in_ctx = &g_udp_ctx_token;
    /* As udp_input_start() does: a new stream. */
    dsd_opts_note_pcm_stream(opts);
    return 0;
}

static void
fake_udp_stop(dsd_opts* opts) {
    udp_log("stop");
    opts->udp_in_ctx = NULL;
}

static tcp_input_ctx*
fake_tcp_open(dsd_socket_t sockfd, int samplerate) {
    (void)sockfd;
    (void)samplerate;
    if (g_tcp_open_fail) {
        return NULL;
    }
    g_tcp_opens++;
    return (tcp_input_ctx*)&g_tcp_ctx_tokens[g_tcp_opens % 4];
}

static void
fake_tcp_close(tcp_input_ctx* ctx) {
    (void)ctx;
    g_tcp_closes++;
}

static void
install_fake_hooks(void) {
    dsd_net_audio_input_hooks hooks;
    DSD_MEMSET(&hooks, 0, sizeof hooks);
    hooks.udp_start = fake_udp_start;
    hooks.udp_stop = fake_udp_stop;
    hooks.tcp_open = fake_tcp_open;
    hooks.tcp_close = fake_tcp_close;
    dsd_net_audio_input_hooks_set(&hooks);
    g_udp_log[0] = '\0';
    g_udp_fail_port = -1;
    g_udp_fail_all = 0;
    g_udp_last_rate = 0;
    g_tcp_open_fail = 0;
    g_tcp_opens = 0;
    g_tcp_closes = 0;
}

/* --- Files and session. --- */

static int
write_wav(const char* path, int rate_hz, int samples) {
    SF_INFO info;
    DSD_MEMSET(&info, 0, sizeof info);
    info.samplerate = rate_hz;
    info.channels = 1;
    info.format = SF_FORMAT_WAV | SF_FORMAT_PCM_16;
    SNDFILE* f = sf_open(path, SFM_WRITE, &info);
    if (!f) {
        return 1;
    }
    short buf[64] = {0};
    const int ok = samples <= 64 && sf_write_short(f, buf, samples) == samples;
    sf_close(f);
    return ok ? 0 : 1;
}

/* A WAV for libsndfile to write at @p path, described by @p info: the file created private, then opened by its name (a
   descriptor handed to libsndfile is the CRT's on Windows, which its Win32 backend does not release). NULL on failure. */
static SNDFILE*
create_private_wav(const char* path, SF_INFO* info) {
    FILE* created = dsd_fopen_private(path, "wb");
    if (!created || fclose(created) != 0) {
        return NULL;
    }
    return sf_open(path, SFM_WRITE, info);
}

static int
write_bytes(const char* path, size_t n) {
    FILE* f = dsd_fopen_private(path, "wb");
    if (!f) {
        return 1;
    }
    unsigned char zero[64] = {0};
    const int ok = n <= sizeof zero && fwrite(zero, 1U, n, f) == n;
    return (fclose(f) == 0 && ok) ? 0 : 1;
}

/* The error records logged since the last reset, each as written (a refusal logs one record a line). */
static char g_error_lines[4][1024];
static int g_error_count;

static void
note_error_line(dsd_neo_log_level_t level, const char* text, void* ctx) {
    (void)ctx;
    if (level == LOG_LEVEL_ERROR && text && g_error_count < 4) {
        DSD_SNPRINTF(g_error_lines[g_error_count], sizeof g_error_lines[0], "%s", text);
        g_error_count++;
    }
}

/* A session on Pulse input at 48 kHz, 10 samples a symbol, with no stream open. */
static void
session_init(dsd_opts* opts, dsd_state* state) {
    DSD_MEMSET(opts, 0, sizeof *opts);
    DSD_MEMSET(state, 0, sizeof *state);
    opts->audio_in_type = AUDIO_IN_PULSE;
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "pulse");
    opts->wav_sample_rate = 48000;
    opts->wav_decimator = 48000;
    opts->wav_interpolator = 1;
    opts->pulse_digi_rate_in = 48000;
    opts->tcp_sockfd = DSD_INVALID_SOCKET;
    opts->udp_in_sockfd = DSD_INVALID_SOCKET;
    state->samplesPerSymbol = 10;
    state->symbolCenter = 4;
    state->sps_hunt_idx = DSD_FRAME_SYNC_SPS_PROFILE_4800_4;
}

static int
switch_to(dsd_opts* opts, dsd_state* state, dsd_audio_input_kind kind, const char* path) {
    dsd_audio_input_request req;
    DSD_MEMSET(&req, 0, sizeof req);
    req.kind = kind;
    req.path = path;
    req.tcp_sockfd = DSD_INVALID_SOCKET;
    return dsd_audio_switch_input(opts, state, &req);
}

static int
switch_to_udp(dsd_opts* opts, dsd_state* state, const char* bindaddr, int port) {
    dsd_audio_input_request req;
    DSD_MEMSET(&req, 0, sizeof req);
    req.kind = DSD_AUDIO_INPUT_UDP;
    req.host = bindaddr;
    req.port = port;
    req.tcp_sockfd = DSD_INVALID_SOCKET;
    return dsd_audio_switch_input(opts, state, &req);
}

static int
switch_to_tcp(dsd_opts* opts, dsd_state* state, const char* host, int port, dsd_socket_t sockfd) {
    dsd_audio_input_request req;
    DSD_MEMSET(&req, 0, sizeof req);
    req.kind = DSD_AUDIO_INPUT_TCP;
    req.host = host;
    req.port = port;
    req.tcp_sockfd = sockfd;
    return dsd_audio_switch_input(opts, state, &req);
}

static dsd_opts g_opts;
static dsd_state g_state;

/* The issue's switch: to a WAV, then to another at a higher rate, which its header sets. */
static int
test_wav_switch_replaces_the_file_and_rescales_timing(void) {
    int rc = 0;
    session_init(&g_opts, &g_state);
    g_state.symbol_timing_symbol_rate_hz = 1234; /* a rescale keeps the symbol rate, whatever it is */
    rc |= expect_int_eq("to a wav", switch_to(&g_opts, &g_state, DSD_AUDIO_INPUT_PCM_FILE, "a.wav"),
                        DSD_AUDIO_INPUT_SWITCHED);
    rc |= expect_int_eq("wav input type", g_opts.audio_in_type, AUDIO_IN_WAV);
    rc |= expect_true("wav file open", g_opts.audio_in_file != NULL && g_opts.audio_in_file_info != NULL);
    rc |= expect_str_eq("wav named", g_opts.audio_in_dev, "a.wav");
    rc |= expect_int_eq("48 kHz wav keeps the rate", g_opts.wav_sample_rate, 48000);
    rc |= expect_int_eq("48 kHz wav keeps the timing", g_state.samplesPerSymbol, 10);
    rc |= expect_int_eq("no header rate replaced", g_opts.wav_header_replaced_rate, 0);

    SNDFILE* const first = g_opts.audio_in_file;
    const uint32_t stream = g_opts.pcm_input_generation;
    rc |= expect_int_eq("to a 96 kHz wav", switch_to(&g_opts, &g_state, DSD_AUDIO_INPUT_PCM_FILE, "b.wav"),
                        DSD_AUDIO_INPUT_SWITCHED);
    rc |= expect_true("another file", g_opts.audio_in_file != NULL && g_opts.audio_in_file != first);
    rc |= expect_str_eq("second wav named", g_opts.audio_in_dev, "b.wav");
    rc |= expect_int_eq("header rate", g_opts.wav_sample_rate, 96000);
    rc |= expect_int_eq("raw rate kept aside", g_opts.wav_header_replaced_rate, 48000);
    rc |= expect_int_eq("timing follows the header rate", g_state.samplesPerSymbol, 20);
    rc |= expect_int_eq("the rescales keep the symbol rate", g_state.symbol_timing_symbol_rate_hz, 1234);
    rc |= expect_true("a new stream", g_opts.pcm_input_generation != stream);
    return rc;
}

/* A switch that cannot open its input leaves everything as it was, the failure latch included. */
static int
test_failed_open_changes_nothing(void) {
    int rc = 0;
    SNDFILE* const file = g_opts.audio_in_file;
    SF_INFO* const info = g_opts.audio_in_file_info;
    const uint32_t stream = g_opts.pcm_input_generation;
    const unsigned int latch = dsd_input_failure_generation();
    static const char* const missing[] = {"missing.wav", "missing.bin", "missing.sym", "subdir"};
    static const dsd_audio_input_kind kinds[] = {DSD_AUDIO_INPUT_PCM_FILE, DSD_AUDIO_INPUT_SYMBOL_BIN,
                                                 DSD_AUDIO_INPUT_SYMBOL_FLT, DSD_AUDIO_INPUT_PCM_FILE};
    for (size_t i = 0; i < sizeof kinds / sizeof kinds[0]; i++) {
        rc |= expect_int_eq(missing[i], switch_to(&g_opts, &g_state, kinds[i], missing[i]), DSD_AUDIO_INPUT_KEPT);
        rc |= expect_true("the file stays", g_opts.audio_in_file == file && g_opts.audio_in_file_info == info);
        rc |= expect_true("no symbol file", g_opts.symbolfile == NULL);
        rc |= expect_int_eq("the type stays", g_opts.audio_in_type, AUDIO_IN_WAV);
        rc |= expect_str_eq("the name stays", g_opts.audio_in_dev, "b.wav");
        rc |= expect_int_eq("the rate stays", g_opts.wav_sample_rate, 96000);
        rc |= expect_int_eq("the raw rate stays aside", g_opts.wav_header_replaced_rate, 48000);
        rc |= expect_int_eq("the timing stays", g_state.samplesPerSymbol, 20);
        rc |= expect_true("no new stream", g_opts.pcm_input_generation == stream);
        rc |= expect_true("the failure latch is not written", dsd_input_failure_generation() == latch);
    }
    /* A file whose name reads as another input (a saved config and the radio rows read the input's name as that
       spec, so a file named `airspy` came back as an Airspy) is refused before anything closes; `./airspy` opens it.
       A known scheme before a ':' in any case too, and `ifaudio` alone in any case, as -i and a config's file_path read
       them (issue #947): `IFAUDIO` would be saved as a file_path the next start refuses. */
    static const char* const spec_names[] = {"airspy",       "rtl",     "pulse",   "udp",   "iqreplay",
                                             "-capture.wav", "IFAUDIO", "IfAudio", "Rtl:0", "AIRSPY:1"};
    for (size_t i = 0; i < sizeof spec_names / sizeof spec_names[0]; i++) {
        /* On Windows a ':' in a name names a stream of the file before it ("Rtl:0" is stream "0" of "Rtl"), so no file
           there has that name, and removing the stream would leave "Rtl" behind: the name alone is refused. */
        const int as_file = !DSD_PLATFORM_WIN_NATIVE || strchr(spec_names[i], ':') == NULL;
        if (as_file) {
            rc |= write_bytes(spec_names[i], 64U);
        }
        g_error_count = 0;
        rc |= expect_int_eq(spec_names[i], switch_to(&g_opts, &g_state, DSD_AUDIO_INPUT_PCM_FILE, spec_names[i]),
                            DSD_AUDIO_INPUT_KEPT);
        rc |= expect_true("refused for its name",
                          g_error_count == 1 && strstr(g_error_lines[0], "reads as an input type") != NULL);
        rc |= expect_true("the file stays for a spec name", g_opts.audio_in_file == file);
        rc |= expect_str_eq("the name stays for a spec name", g_opts.audio_in_dev, "b.wav");
        if (as_file) {
            rc |= expect_int_eq("spec-named file removed", remove(spec_names[i]), 0);
        }
    }
#if !DSD_PLATFORM_WIN_NATIVE
    /* A named pipe would block the decoder thread in its open until a writer turns up: refused at runtime. */
    if (mkfifo("pipe.wav", 0600) == 0) {
        rc |= expect_int_eq("a named pipe is refused",
                            switch_to(&g_opts, &g_state, DSD_AUDIO_INPUT_PCM_FILE, "pipe.wav"), DSD_AUDIO_INPUT_KEPT);
        rc |= expect_true("the file stays after a pipe", g_opts.audio_in_file == file);
        (void)remove("pipe.wav");
    } else {
        rc |= expect_true("fifo created", 0);
    }
#endif
    return rc;
}

/* Issue #947: a bare name in another case (`PULSE`, `RTL`, `Airspy`) reads as a file at startup, where only `ifaudio`
   alone is read in any case (dsd_input_spec_normalize_scheme()), so a file of that name opens here too. */
static int
test_bare_names_in_another_case_are_files(void) {
    static const char* const names[] = {"PULSE", "RTL", "Airspy"};
    int rc = 0;
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        rc |= write_wav(names[i], 48000, 32);
        rc |= expect_int_eq(names[i], switch_to(&g_opts, &g_state, DSD_AUDIO_INPUT_PCM_FILE, names[i]),
                            DSD_AUDIO_INPUT_SWITCHED);
        rc |= expect_str_eq("the file is the input", g_opts.audio_in_dev, names[i]);
        /* Closed first: Windows removes no file that is open. */
        closeAudioInDevice(&g_opts);
        rc |= expect_int_eq("bare-named file removed", remove(names[i]), 0);
    }
    return rc;
}

/* Issue #947 B2: a switch to a stereo WAV is refused with the reason, and the input that runs stays: the switch said
   only "couldn't open". The replay suggestions follow what the replay's reader takes (CORE_AUDIO_INPUT_RATE has every
   case); none in a build without radio support. */
static int
test_a_stereo_wav_is_refused_with_the_reason(void) {
    int rc = 0;
    SF_INFO info;
    DSD_MEMSET(&info, 0, sizeof info);
    info.samplerate = 48000;
    info.channels = 2;
    info.format = SF_FORMAT_WAV | SF_FORMAT_PCM_16;
    SNDFILE* f = create_private_wav("st.wav", &info);
    static short frames[2 * 960];
    rc |= expect_true("stereo wav written", f != NULL && sf_writef_short(f, frames, 960) == 960);
    if (f) {
        sf_close(f);
    }
    SNDFILE* const file = g_opts.audio_in_file;
    g_error_count = 0;
    rc |= expect_int_eq("a stereo wav is refused", switch_to(&g_opts, &g_state, DSD_AUDIO_INPUT_PCM_FILE, "st.wav"),
                        DSD_AUDIO_INPUT_KEPT);
    rc |= expect_true("the file stays for a stereo wav", g_opts.audio_in_file == file);
    static const char* const want[] = {
        "Input switch: WAV 'st.wav' has 2 channels: -i reads one-channel audio.\n",
#ifdef USE_RADIO
        "Input switch: As I/Q: --iq-replay FILE\n",
        "Input switch: As a receiver's IF: --iq-replay FILE --iq-replay-if\n",
#endif
    };
    const int n = (int)(sizeof want / sizeof want[0]);
    rc |= expect_int_eq("one record a line", g_error_count, n);
    for (int i = 0; i < n && i < g_error_count; i++) {
        rc |= expect_str_eq("the switch says why", g_error_lines[i], want[i]);
    }
    (void)remove("st.wav");
    return rc;
}

/* Issue #947: a switch to a regular file that cannot be read says the system's reason: the checked open fails before
   libsndfile is called, and the switch printed libsndfile's last error ("No Error.", or an earlier file's). Skipped
   where the file reads anyway (run as root), and on native Windows, where clearing the mode bits sets the read-only
   attribute and denies no read (the live config load's test skips it the same way). */
static int
test_an_unreadable_file_says_why(void) {
#if DSD_PLATFORM_WIN_NATIVE
    return 0;
#else
    int rc = write_wav("locked.wav", 48000, 32);
    rc |= expect_int_eq("locked fixture", chmod("locked.wav", 0), 0);
    FILE* probe = dsd_fopen_existing_regular_file("locked.wav", "rb");
    if (probe) {
        fclose(probe);
        DSD_FPRINTF(stderr, "SKIP: an unreadable file reads here\n");
    } else if (rc == 0) {
        SNDFILE* const file = g_opts.audio_in_file;
        g_error_count = 0;
        rc |= expect_int_eq("an unreadable file is refused",
                            switch_to(&g_opts, &g_state, DSD_AUDIO_INPUT_PCM_FILE, "locked.wav"), DSD_AUDIO_INPUT_KEPT);
        rc |= expect_true("the file stays for an unreadable one", g_opts.audio_in_file == file);
        char want[256];
        DSD_SNPRINTF(want, sizeof want, "Input switch: couldn't open locked.wav: %s\n", strerror(EACCES));
        rc |= expect_int_eq("one record", g_error_count, 1);
        rc |= expect_str_eq("the switch says the system's reason", g_error_lines[0], want);
    }
    (void)chmod("locked.wav", 0600);
    (void)remove("locked.wav");
    return rc;
#endif
}

/* Issue #947: an M17 .rrc file is headerless audio whatever its first bytes, as `-i` reads it: a switch to one that
   starts with a stereo WAV header opens it raw at 48 kHz, the header read as samples. The switch probed it, refusing a
   stereo header and taking a mono one's rate, so a switch and a restart read the same file two ways. */
static int
test_an_rrc_file_is_never_probed(void) {
    int rc = 0;
    SF_INFO info;
    DSD_MEMSET(&info, 0, sizeof info);
    info.samplerate = 24000;
    info.channels = 2;
    info.format = SF_FORMAT_WAV | SF_FORMAT_PCM_16;
    SNDFILE* f = create_private_wav("hdr.rrc", &info);
    static short frames[2 * 64];
    rc |= expect_true("header-shaped rrc written", f != NULL && sf_writef_short(f, frames, 64) == 64);
    if (f) {
        sf_close(f);
    }
    closeAudioInDevice(&g_opts);
    session_init(&g_opts, &g_state);
    rc |= expect_int_eq("a header-shaped rrc opens", switch_to(&g_opts, &g_state, DSD_AUDIO_INPUT_PCM_FILE, "hdr.rrc"),
                        DSD_AUDIO_INPUT_SWITCHED);
    rc |= expect_int_eq("at the rrc's 48 kHz", g_opts.wav_sample_rate, 48000);
    short first = 0;
    rc |= expect_true("read raw", g_opts.audio_in_file != NULL && sf_read_short(g_opts.audio_in_file, &first, 1) == 1);
    rc |= expect_int_eq("its header read as a sample", (unsigned short)first, (unsigned)('R' | ('I' << 8)));
    closeAudioInDevice(&g_opts);
    (void)remove("hdr.rrc");
    return rc;
}

/* A header's rate holds for its file only: the next PCM input opens at the raw rate again. */
static int
test_leaving_a_header_rate_returns_to_the_raw_rate(void) {
    int rc = 0;
    closeAudioInDevice(&g_opts);
    session_init(&g_opts, &g_state);
    rc |= expect_int_eq("a 96 kHz wav", switch_to(&g_opts, &g_state, DSD_AUDIO_INPUT_PCM_FILE, "b.wav"),
                        DSD_AUDIO_INPUT_SWITCHED);
    rc |= expect_int_eq("its header's rate runs", g_opts.wav_sample_rate, 96000);
    rc |= expect_int_eq("the raw rate kept aside", g_opts.wav_header_replaced_rate, 48000);
    rc |= expect_int_eq("to a headerless file", switch_to(&g_opts, &g_state, DSD_AUDIO_INPUT_PCM_FILE, "c.pcm"),
                        DSD_AUDIO_INPUT_SWITCHED);
    rc |= expect_int_eq("raw rate again", g_opts.wav_sample_rate, 48000);
    rc |= expect_int_eq("nothing kept aside", g_opts.wav_header_replaced_rate, 0);
    rc |= expect_int_eq("timing back at the raw rate", g_state.samplesPerSymbol, 10);

    rc |= expect_int_eq("back to the 96 kHz wav", switch_to(&g_opts, &g_state, DSD_AUDIO_INPUT_PCM_FILE, "b.wav"),
                        DSD_AUDIO_INPUT_SWITCHED);
    install_fake_hooks();
    rc |= expect_int_eq("to udp", switch_to_udp(&g_opts, &g_state, "127.0.0.1", 7000), DSD_AUDIO_INPUT_SWITCHED);
    rc |= expect_int_eq("udp starts at the raw rate", g_udp_last_rate, 48000);
    rc |= expect_int_eq("udp runs at the raw rate", g_opts.wav_sample_rate, 48000);
    rc |= expect_int_eq("udp timing at the raw rate", g_state.samplesPerSymbol, 10);
    rc |= expect_true("the wav closed", g_opts.audio_in_file == NULL && g_opts.audio_in_file_info == NULL);
    fake_udp_stop(&g_opts);

    /* An M17 .rrc file is 48 kHz whatever the raw rate, as -i opens it. */
    session_init(&g_opts, &g_state);
    g_opts.wav_sample_rate = 96000;
    g_opts.wav_interpolator = 2;
    rc |= expect_int_eq("a headerless file at a 96 kHz raw rate",
                        switch_to(&g_opts, &g_state, DSD_AUDIO_INPUT_PCM_FILE, "c.pcm"), DSD_AUDIO_INPUT_SWITCHED);
    rc |= expect_int_eq("timing from pulse's 48 kHz to the raw rate", g_state.samplesPerSymbol, 20);
    rc |= expect_int_eq("to an rrc file", switch_to(&g_opts, &g_state, DSD_AUDIO_INPUT_PCM_FILE, "d.rrc"),
                        DSD_AUDIO_INPUT_SWITCHED);
    rc |= expect_int_eq("rrc runs at 48 kHz", g_opts.wav_sample_rate, 48000);
    rc |= expect_int_eq("raw rate kept aside for the rrc", g_opts.wav_header_replaced_rate, 96000);
    rc |= expect_int_eq("rrc timing", g_state.samplesPerSymbol, 10);
    closeAudioInDevice(&g_opts);
    return rc;
}

/* A file rate a config staged while another input ran (staged_file_sample_rate) is the rate every later file opens at,
   as at startup: a WAV whose header overrides it does not use it up. */
static int
test_a_staged_file_rate_outlives_a_wav_header(void) {
    int rc = 0;
    session_init(&g_opts, &g_state);
    g_opts.staged_file_sample_rate = 96000;
    rc |= expect_int_eq("to a 48 kHz wav", switch_to(&g_opts, &g_state, DSD_AUDIO_INPUT_PCM_FILE, "a.wav"),
                        DSD_AUDIO_INPUT_SWITCHED);
    rc |= expect_int_eq("the header's rate runs", g_opts.wav_sample_rate, 48000);
    rc |= expect_int_eq("the staged file rate stays", g_opts.staged_file_sample_rate, 96000);
    rc |= expect_int_eq("to a headerless file", switch_to(&g_opts, &g_state, DSD_AUDIO_INPUT_PCM_FILE, "c.pcm"),
                        DSD_AUDIO_INPUT_SWITCHED);
    rc |= expect_int_eq("it opens at the staged file rate", g_opts.wav_sample_rate, 96000);
    rc |= expect_int_eq("timing at that rate", g_state.samplesPerSymbol, 20);
    closeAudioInDevice(&g_opts);
    return rc;
}

static int
test_symbol_inputs(void) {
    int rc = 0;
    session_init(&g_opts, &g_state);
    rc |= expect_int_eq("a wav first", switch_to(&g_opts, &g_state, DSD_AUDIO_INPUT_PCM_FILE, "a.wav"),
                        DSD_AUDIO_INPUT_SWITCHED);
    rc |= expect_int_eq("to a capture", switch_to(&g_opts, &g_state, DSD_AUDIO_INPUT_SYMBOL_BIN, "e.bin"),
                        DSD_AUDIO_INPUT_SWITCHED);
    rc |= expect_int_eq("capture type", g_opts.audio_in_type, AUDIO_IN_SYMBOL_BIN);
    rc |= expect_true("capture open, wav closed", g_opts.symbolfile != NULL && g_opts.audio_in_file == NULL);
    rc |= expect_int_eq("a capture replays at symbol pace", g_state.use_throttle, 1);
    rc |= expect_str_eq("capture named", g_opts.audio_in_dev, "e.bin");
    FILE* const capture = g_opts.symbolfile;
    rc |= expect_int_eq("to a symbol stream", switch_to(&g_opts, &g_state, DSD_AUDIO_INPUT_SYMBOL_FLT, "f.sym"),
                        DSD_AUDIO_INPUT_SWITCHED);
    rc |= expect_int_eq("symbol stream type", g_opts.audio_in_type, AUDIO_IN_SYMBOL_FLT);
    rc |= expect_true("another symbol file", g_opts.symbolfile != NULL && g_opts.symbolfile != capture);
    rc |= expect_int_eq("a symbol stream is not paced", g_state.use_throttle, 0);
    closeAudioInDevice(&g_opts);

    /* -i's rules, read from the last '.' of the whole path. */
    rc |= expect_int_eq("raw is a symbol stream", (int)dsd_audio_path_input_kind("x.raw"), DSD_AUDIO_INPUT_SYMBOL_FLT);
    rc |= expect_int_eq("sym is a symbol stream", (int)dsd_audio_path_input_kind("x.sym"), DSD_AUDIO_INPUT_SYMBOL_FLT);
    rc |= expect_int_eq("bin is a capture", (int)dsd_audio_path_input_kind("x.bin"), DSD_AUDIO_INPUT_SYMBOL_BIN);
    rc |= expect_int_eq("wav is pcm", (int)dsd_audio_path_input_kind("x.wav"), DSD_AUDIO_INPUT_PCM_FILE);
    rc |= expect_int_eq("no extension is pcm", (int)dsd_audio_path_input_kind("x"), DSD_AUDIO_INPUT_PCM_FILE);
    rc |= expect_int_eq("rrc is pcm", (int)dsd_audio_path_input_kind("x.rrc"), DSD_AUDIO_INPUT_PCM_FILE);
    rc |= expect_int_eq("as startup reads a dotted directory", (int)dsd_audio_path_input_kind("d.raw/x"),
                        DSD_AUDIO_INPUT_SYMBOL_FLT);
    return rc;
}

/* A switch to UDP stops the running UDP input first, since it may hold the port, and starts it again on its own
   endpoint when the new one does not bind: a new stream on the old input. */
static int
test_udp_switch_stops_old_first_and_restarts_it_on_failure(void) {
    int rc = 0;
    session_init(&g_opts, &g_state);
    install_fake_hooks();
    rc |= expect_int_eq("to udp", switch_to_udp(&g_opts, &g_state, NULL, 7000), DSD_AUDIO_INPUT_SWITCHED);
    rc |= expect_str_eq("udp named", g_opts.audio_in_dev, "udp:127.0.0.1:7000");
    rc |= expect_str_eq("udp bind", g_opts.udp_in_bindaddr, "127.0.0.1");
    rc |= expect_int_eq("udp port", g_opts.udp_in_portno, 7000);

    g_udp_log[0] = '\0';
    g_udp_fail_port = 7001;
    const uint32_t stream = g_opts.pcm_input_generation;
    rc |= expect_int_eq("a refused bind restarts the old udp", switch_to_udp(&g_opts, &g_state, "0.0.0.0", 7001),
                        DSD_AUDIO_INPUT_RESTARTED);
    rc |= expect_str_eq("stop first, then the new bind, then the old one again", g_udp_log,
                        "stop start:0.0.0.0:7001 start:127.0.0.1:7000");
    rc |= expect_true("the old udp runs", g_opts.udp_in_ctx != NULL && g_opts.audio_in_type == AUDIO_IN_UDP);
    rc |= expect_str_eq("the old udp keeps its name", g_opts.audio_in_dev, "udp:127.0.0.1:7000");
    rc |= expect_int_eq("the old udp keeps its port", g_opts.udp_in_portno, 7000);
    rc |= expect_true("the restart is a new stream", g_opts.pcm_input_generation != stream);

    g_udp_log[0] = '\0';
    g_udp_fail_all = 1;
    rc |= expect_int_eq("neither binds: lost", switch_to_udp(&g_opts, &g_state, "0.0.0.0", 7001), DSD_AUDIO_INPUT_LOST);
    rc |= expect_true("no udp input runs", g_opts.udp_in_ctx == NULL);
    g_udp_fail_all = 0;
    return rc;
}

/* A switch away from UDP stops it only once the new input opened. */
static int
test_switch_away_from_udp_stops_it_only_on_success(void) {
    int rc = 0;
    session_init(&g_opts, &g_state);
    install_fake_hooks();
    rc |= expect_int_eq("to udp", switch_to_udp(&g_opts, &g_state, "127.0.0.1", 7002), DSD_AUDIO_INPUT_SWITCHED);
    g_udp_log[0] = '\0';
    rc |= expect_int_eq("a missing file", switch_to(&g_opts, &g_state, DSD_AUDIO_INPUT_PCM_FILE, "missing.wav"),
                        DSD_AUDIO_INPUT_KEPT);
    rc |= expect_str_eq("udp untouched", g_udp_log, "");
    rc |= expect_true("udp runs on", g_opts.udp_in_ctx != NULL && g_opts.audio_in_type == AUDIO_IN_UDP);
    rc |= expect_int_eq("to a wav", switch_to(&g_opts, &g_state, DSD_AUDIO_INPUT_PCM_FILE, "a.wav"),
                        DSD_AUDIO_INPUT_SWITCHED);
    rc |= expect_str_eq("udp stopped once", g_udp_log, "stop");
    rc |= expect_true("no udp input", g_opts.udp_in_ctx == NULL);
    closeAudioInDevice(&g_opts);
    return rc;
}

/* A TCP switch takes the socket the caller connected; one whose input does not open leaves it to the caller. */
static int
test_tcp_switch_takes_the_socket(void) {
    int rc = 0;
    session_init(&g_opts, &g_state);
    install_fake_hooks();
    rc |= expect_int_eq("a wav first", switch_to(&g_opts, &g_state, DSD_AUDIO_INPUT_PCM_FILE, "a.wav"),
                        DSD_AUDIO_INPUT_SWITCHED);
    const dsd_socket_t first = dsd_socket_create(AF_INET, SOCK_STREAM, 0);
    rc |= expect_true("socket", first != DSD_INVALID_SOCKET);
    rc |= expect_int_eq("to tcp", switch_to_tcp(&g_opts, &g_state, "audio.example", 7355, first),
                        DSD_AUDIO_INPUT_SWITCHED);
    rc |= expect_int_eq("tcp type", g_opts.audio_in_type, AUDIO_IN_TCP);
    rc |= expect_true("tcp takes the socket", g_opts.tcp_sockfd == first && g_opts.tcp_in_ctx != NULL);
    rc |= expect_true("the wav closed", g_opts.audio_in_file == NULL);
    rc |= expect_str_eq("tcp named", g_opts.audio_in_dev, "tcp:audio.example:7355");
    rc |= expect_str_eq("tcp host", g_opts.tcp_hostname, "audio.example");
    rc |= expect_int_eq("tcp port", g_opts.tcp_portno, 7355);

    const dsd_socket_t second = dsd_socket_create(AF_INET, SOCK_STREAM, 0);
    g_tcp_open_fail = 1;
    rc |= expect_int_eq("a tcp input that does not open", switch_to_tcp(&g_opts, &g_state, "other.example", 1, second),
                        DSD_AUDIO_INPUT_KEPT);
    rc |= expect_true("the running tcp stays", g_opts.tcp_sockfd == first && g_opts.tcp_in_ctx != NULL);
    rc |= expect_int_eq("nothing closed", g_tcp_closes, 0);
    dsd_socket_close(second);

    g_tcp_open_fail = 0;
    const dsd_socket_t third = dsd_socket_create(AF_INET, SOCK_STREAM, 0);
    rc |= expect_int_eq("tcp to tcp", switch_to_tcp(&g_opts, &g_state, "third.example", 2, third),
                        DSD_AUDIO_INPUT_SWITCHED);
    rc |= expect_true("the new socket", g_opts.tcp_sockfd == third);
    rc |= expect_int_eq("the old context closed", g_tcp_closes, 1);
    closeAudioInDevice(&g_opts);
    return rc;
}

/* Leaving a radio input: its timing is in no PCM rate's units, so it is set afresh from the profile the hunt is on, and
   the radio spec is kept for the RTL-SDR row. */
static int
test_leaving_rtl_rederives_timing_and_keeps_the_spec(void) {
    int rc = 0;
    session_init(&g_opts, &g_state);
    g_opts.audio_in_type = AUDIO_IN_RTL;
    DSD_SNPRINTF(g_opts.audio_in_dev, sizeof g_opts.audio_in_dev, "%s", "rtl:0:851.0125M:22:0:24");
    g_state.samplesPerSymbol = 1; /* symbol-rate output */
    g_state.symbolCenter = 0;
    g_state.symbol_timing_symbol_rate_hz = 1234;
    rc |= expect_int_eq("rtl to a wav", switch_to(&g_opts, &g_state, DSD_AUDIO_INPUT_PCM_FILE, "a.wav"),
                        DSD_AUDIO_INPUT_SWITCHED);
    rc |= expect_int_eq("timing set from the 4800 profile", g_state.samplesPerSymbol, 10);
    rc |= expect_int_eq("it records the 4800 symbols/s", g_state.symbol_timing_symbol_rate_hz, 4800);
    rc |= expect_str_eq("the radio spec kept", g_opts.radio_in_dev, "rtl:0:851.0125M:22:0:24");
    rc |= expect_int_eq("a pcm switch keeps the kept spec",
                        switch_to(&g_opts, &g_state, DSD_AUDIO_INPUT_PCM_FILE, "b.wav"), DSD_AUDIO_INPUT_SWITCHED);
    rc |= expect_str_eq("the radio spec still kept", g_opts.radio_in_dev, "rtl:0:851.0125M:22:0:24");
    closeAudioInDevice(&g_opts);
    return rc;
}

/* A level reading of @p source with @p status, as the decoder last published it, and its warning just printed. */
static void
hold_level(dsd_state* state, dsd_input_level_source source, dsd_input_level_status status) {
    DSD_MEMSET(&state->input_level, 0, sizeof state->input_level);
    state->input_level.source = source;
    state->input_level.status = status;
    state->input_level.rms_dbfs = -3.0;
    state->input_level.peak_dbfs = 0.0;
    state->input_level.clip_pct = 12.5;
    state->input_level.sample_count = 65536U;
    state->input_level.updated_ms = 1234U;
    state->input_level_last_toast_time = dsd_decode_time();
    state->input_level_last_toast_status = status;
    state->input_level_last_toast_source = source;
}

static int
level_forgotten(const dsd_state* state) {
    return state->input_level.status == DSD_INPUT_LEVEL_UNKNOWN
           && state->input_level.source == DSD_INPUT_LEVEL_SOURCE_UNKNOWN && state->input_level.sample_count == 0U
           && state->input_level_last_toast_time == 0 && state->input_level_last_toast_status == DSD_INPUT_LEVEL_UNKNOWN
           && state->input_level_last_toast_source == DSD_INPUT_LEVEL_SOURCE_UNKNOWN;
}

/* The decoder's level reading and its warning's cooldown describe the input that measured them. A switch that runs
   drops both: the terminal's level row shows a PCM input's reading from the decoder's copy, so a switch from a radio to
   an input that has not measured a block yet would show the radio's readings and RF advice under it, and the new
   input's first warning would wait out the cooldown of the old input's last one. A switch that does not run keeps
   them. */
static int
test_a_switch_forgets_the_input_level(void) {
    int rc = 0;
    session_init(&g_opts, &g_state);
    g_opts.audio_in_type = AUDIO_IN_RTL;
    DSD_SNPRINTF(g_opts.audio_in_dev, sizeof g_opts.audio_in_dev, "%s", "rtl:0:450.5M:22:0:24");
    g_state.samplesPerSymbol = 1;
    hold_level(&g_state, DSD_INPUT_LEVEL_SOURCE_RTL_CU8, DSD_INPUT_LEVEL_CLIPPING);
    rc |= expect_int_eq("rtl to a wav", switch_to(&g_opts, &g_state, DSD_AUDIO_INPUT_PCM_FILE, "a.wav"),
                        DSD_AUDIO_INPUT_SWITCHED);
    rc |= expect_true("the radio's level is gone", level_forgotten(&g_state));

    /* The new input's first clipping block warns at once. */
    dsd_input_level_snapshot clip;
    DSD_MEMSET(&clip, 0, sizeof clip);
    clip.source = DSD_INPUT_LEVEL_SOURCE_PCM;
    clip.rms_dbfs = -3.0;
    clip.peak_dbfs = 0.0;
    clip.clip_pct = 12.5;
    clip.sample_count = 960U;
    clip.updated_ms = dsd_realtime_mono_ms();
    g_state.ui_msg[0] = '\0';
    dsd_input_level_publish(&g_opts, &g_state, &clip, DSD_INPUT_LEVEL_NOTIFY_ALL);
    rc |= expect_true("the wav's clipping warns at once",
                      g_state.input_level_last_toast_source == DSD_INPUT_LEVEL_SOURCE_PCM
                          && g_state.input_level_last_toast_status == DSD_INPUT_LEVEL_CLIPPING
                          && strstr(g_state.ui_msg, "volume") != NULL);

    hold_level(&g_state, DSD_INPUT_LEVEL_SOURCE_PCM, DSD_INPUT_LEVEL_LOW);
    rc |= expect_int_eq("a wav to another", switch_to(&g_opts, &g_state, DSD_AUDIO_INPUT_PCM_FILE, "b.wav"),
                        DSD_AUDIO_INPUT_SWITCHED);
    rc |= expect_true("the first wav's level is gone", level_forgotten(&g_state));

    hold_level(&g_state, DSD_INPUT_LEVEL_SOURCE_PCM, DSD_INPUT_LEVEL_HOT);
    rc |= expect_int_eq("a missing file", switch_to(&g_opts, &g_state, DSD_AUDIO_INPUT_PCM_FILE, "missing.wav"),
                        DSD_AUDIO_INPUT_KEPT);
    rc |= expect_true("a switch that did not run keeps the level",
                      g_state.input_level.status == DSD_INPUT_LEVEL_HOT
                          && g_state.input_level.source == DSD_INPUT_LEVEL_SOURCE_PCM
                          && g_state.input_level.sample_count == 65536U && g_state.input_level_last_toast_time != 0
                          && g_state.input_level_last_toast_status == DSD_INPUT_LEVEL_HOT);
    closeAudioInDevice(&g_opts);
    return rc;
}

static int
test_invalid_requests_change_nothing(void) {
    int rc = 0;
    session_init(&g_opts, &g_state);
    install_fake_hooks();
    rc |= expect_int_eq("no path", switch_to(&g_opts, &g_state, DSD_AUDIO_INPUT_PCM_FILE, NULL), DSD_AUDIO_INPUT_KEPT);
    rc |= expect_int_eq("empty path", switch_to(&g_opts, &g_state, DSD_AUDIO_INPUT_PCM_FILE, ""), DSD_AUDIO_INPUT_KEPT);
    rc |= expect_int_eq("udp port 0", switch_to_udp(&g_opts, &g_state, NULL, 0), DSD_AUDIO_INPUT_KEPT);
    rc |= expect_int_eq("udp port 65536", switch_to_udp(&g_opts, &g_state, NULL, 65536), DSD_AUDIO_INPUT_KEPT);
    rc |= expect_int_eq("tcp without a socket", switch_to_tcp(&g_opts, &g_state, "h", 1, DSD_INVALID_SOCKET),
                        DSD_AUDIO_INPUT_KEPT);
    rc |= expect_int_eq("tcp without a host", switch_to_tcp(&g_opts, &g_state, "", 1, (dsd_socket_t)5),
                        DSD_AUDIO_INPUT_KEPT);
    static char longest[sizeof(((dsd_opts*)0)->audio_in_dev) + 8];
    DSD_MEMSET(longest, 'p', sizeof longest - 1U);
    longest[sizeof longest - 1U] = '\0';
    rc |= expect_int_eq("a path longer than the name holds",
                        switch_to(&g_opts, &g_state, DSD_AUDIO_INPUT_PCM_FILE, longest), DSD_AUDIO_INPUT_KEPT);
    rc |= expect_int_eq("no options", switch_to(NULL, &g_state, DSD_AUDIO_INPUT_PULSE, NULL), DSD_AUDIO_INPUT_KEPT);
    rc |= expect_int_eq("no state", switch_to(&g_opts, NULL, DSD_AUDIO_INPUT_PULSE, NULL), DSD_AUDIO_INPUT_KEPT);
    rc |= expect_int_eq("nothing asked of udp", (int)strlen(g_udp_log), 0);
    rc |= expect_int_eq("still on pulse", g_opts.audio_in_type, AUDIO_IN_PULSE);
    rc |= expect_str_eq("still named pulse", g_opts.audio_in_dev, "pulse");
    return rc;
}

/* Only a file request's path is checked for a name that reads as another input: a network request names its input by
   host and port, so a stray path left in the request does not stop it. */
static int
test_network_switch_ignores_its_path(void) {
    session_init(&g_opts, &g_state);
    install_fake_hooks();
    dsd_audio_input_request req;
    DSD_MEMSET(&req, 0, sizeof req);
    req.kind = DSD_AUDIO_INPUT_UDP;
    req.path = "rtl";
    req.host = "127.0.0.1";
    req.port = 7010;
    req.tcp_sockfd = DSD_INVALID_SOCKET;
    int rc = expect_int_eq("udp with a stray path", dsd_audio_switch_input(&g_opts, &g_state, &req),
                           DSD_AUDIO_INPUT_SWITCHED);
    rc |= expect_str_eq("named by its endpoint", g_opts.audio_in_dev, "udp:127.0.0.1:7010");
    /* Not even its length: a path past what a name holds is not read either. */
    static char longest[sizeof(((dsd_opts*)0)->audio_in_dev) + 8];
    DSD_MEMSET(longest, 'p', sizeof longest - 1U);
    longest[sizeof longest - 1U] = '\0';
    req.path = longest;
    req.port = 7011;
    rc |= expect_int_eq("udp with an overlong stray path", dsd_audio_switch_input(&g_opts, &g_state, &req),
                        DSD_AUDIO_INPUT_SWITCHED);
    rc |= expect_str_eq("named by its new endpoint", g_opts.audio_in_dev, "udp:127.0.0.1:7011");
    return rc;
}

int
main(void) {
    if (dsd_socket_init() != 0) {
        DSD_FPRINTF(stderr, "FAIL: dsd_socket_init\n");
        return 1;
    }
    dsd_neo_log_set_tap(note_error_line, NULL);
    dsd_test_temp_cwd cwd;
    if (dsd_test_temp_cwd_enter(&cwd, "dsdneo_input_switch") != 0) {
        DSD_FPRINTF(stderr, "FAIL: temp working directory\n");
        return 1;
    }
    int rc = 0;
    rc |= write_wav("a.wav", 48000, 32);
    rc |= write_wav("b.wav", 96000, 32);
    rc |= write_bytes("c.pcm", 64U);
    rc |= write_bytes("d.rrc", 64U);
    rc |= write_bytes("e.bin", 16U);
    rc |= write_bytes("f.sym", 16U);
    rc |= expect_int_eq("subdir", dsd_mkdir("subdir", 0700), 0);

    rc |= test_wav_switch_replaces_the_file_and_rescales_timing();
    rc |= test_failed_open_changes_nothing();
    rc |= test_a_stereo_wav_is_refused_with_the_reason();
    rc |= test_an_unreadable_file_says_why();
    rc |= test_an_rrc_file_is_never_probed();
    rc |= test_leaving_a_header_rate_returns_to_the_raw_rate();
    rc |= test_a_staged_file_rate_outlives_a_wav_header();
    rc |= test_symbol_inputs();
    rc |= test_udp_switch_stops_old_first_and_restarts_it_on_failure();
    rc |= test_switch_away_from_udp_stops_it_only_on_success();
    rc |= test_tcp_switch_takes_the_socket();
    rc |= test_leaving_rtl_rederives_timing_and_keeps_the_spec();
    rc |= test_a_switch_forgets_the_input_level();
    rc |= test_invalid_requests_change_nothing();
    rc |= test_network_switch_ignores_its_path();
    rc |= test_bare_names_in_another_case_are_files();
    closeAudioInDevice(&g_opts);

    static const char* const files[] = {"a.wav", "b.wav", "c.pcm", "d.rrc", "e.bin", "f.sym"};
    for (size_t i = 0; i < sizeof files / sizeof files[0]; i++) {
        (void)remove(files[i]);
    }
    (void)dsd_test_rmdir("subdir");
    rc |= expect_int_eq("temp working directory removed", dsd_test_temp_cwd_leave(&cwd), 0);
    dsd_socket_cleanup();
    if (rc == 0) {
        printf("CORE_AUDIO_INPUT_SWITCH: OK\n");
    }
    return rc;
}
