// SPDX-License-Identifier: GPL-3.0-or-later
// Coverage fixtures intentionally use private-source inclusion, synthetic sentinels,
// invalid-value negative vectors, or wrapper symbols to exercise guarded behavior.
// NOLINTBEGIN(bugprone-unsafe-functions,cert-msc24-c,cert-msc33-c)
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <assert.h>
#include <dsd-neo/core/analog_tone.h>
#include <dsd-neo/core/audio.h>
#include <dsd-neo/core/audio_activity.h>
#include <dsd-neo/core/audio_sink.h>
#include <dsd-neo/core/dibit.h>
#include <dsd-neo/core/frontend_types.h>
#include <dsd-neo/core/input_level.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/power.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/dsp/analog_audio.h>
#include <dsd-neo/dsp/analog_rx.h>
#include <dsd-neo/dsp/analog_sink.h>
#include <dsd-neo/dsp/frame_sync.h>
#include <dsd-neo/dsp/rate_converter.h>
#include <dsd-neo/dsp/resampler.h>
#include <dsd-neo/dsp/speech_agc.h>
#include <dsd-neo/dsp/sps_filters.h>
#include <dsd-neo/dsp/symbol.h>
#include <dsd-neo/dsp/symbol_levels.h>
#include <dsd-neo/io/rtl_stream_c.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/platform/sockets.h>
#include <dsd-neo/runtime/analog_channel.h>
#include <dsd-neo/runtime/analog_tones.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/exitflag.h>
#include <dsd-neo/runtime/frame_sync_hooks.h>
#include <dsd-neo/runtime/input_failure.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/net_audio_input_hooks.h>
#include <dsd-neo/runtime/rigctl_query_hooks.h>
#include <dsd-neo/runtime/rtl_stream_metrics_hooks.h>
#include <dsd-neo/runtime/shutdown.h>
#include <dsd-neo/runtime/squelch.h>
#include <dsd-neo/runtime/trunk_tuning_hooks.h>
#include <dsd-neo/runtime/udp_audio_hooks.h>
#include <errno.h>
#include <math.h>
#include <sndfile.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if !DSD_PLATFORM_WIN_NATIVE
#include <sys/socket.h>
#endif

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#include "analog_rx_internal.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "m17_rrc_taps.h"
#include "pcm_tap_synth.h"
#include "speech_synth.h"
#include "symbol_test_support.h"
#include "test_support.h"

static int g_cleanup_calls = 0;
/* What the TCP reconnect's connect (the net-audio tcp_connect hook) returns: a failed connection unless a test hands it
   a socket. */
static dsd_socket_t g_connect_socket = DSD_INVALID_SOCKET;

static int
symbol_level_matches(float got, uint8_t dibit) {
    return fabsf(got - dsd_symbol_level_from_dibit(dibit)) <= 1e-6f;
}

static dsd_socket_t
fake_tcp_connect(const char* host, int port, int resolve, dsd_socket_cancel_fn cancelled, void* context) {
    (void)host;
    (void)port;
    (void)resolve;
    (void)cancelled;
    (void)context;
    return g_connect_socket;
}

int
// NOLINTNEXTLINE(misc-use-internal-linkage)
openAudioInput(dsd_opts* opts) {
    (void)opts;
    return -1;
}

int
// NOLINTNEXTLINE(misc-use-internal-linkage)
dsd_audio_reconfigure_output_for_input_policy(dsd_opts* opts) {
    (void)opts;
    return 0;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
dsd_request_shutdown(dsd_opts* opts, dsd_state* state) {
    (void)opts;
    (void)state;
    g_cleanup_calls++;
    exitflag = 1;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
dsd_audio_rescale_symbol_timing(dsd_state* state, int old_rate_hz, int new_rate_hz) {
    (void)state;
    (void)old_rate_hz;
    (void)new_rate_hz;
}

double
// NOLINTNEXTLINE(misc-use-internal-linkage)
pwr_to_dB(double mean_power) {
    (void)mean_power;
    return 0.0;
}

/* The monitor's audio chain (voice band-pass and gain stage), stubbed to do to a sub-audible tone what the real
   band-pass does: take it out. It records what reached it first, so a test can prove the received-tone tap read the
   block before this chain and left it untouched, and the flags and source each block arrived with. */
static float g_chain_seen[960];
static int g_chain_seen_len = 0;
static int g_chain_removes_tone = 0;
static int g_chain_calls = 0;
/* The last call's flags, with DSD_ANALOG_AUDIO_LEARN when any of its samples learned. */
static unsigned int g_chain_last_flags = 0U;
/* Every run of samples that learn, or do not, since the last clear: its length and flags (DSD_ANALOG_AUDIO_LEARN for a
   run that learns). */
static size_t g_chain_run_len[64];
static unsigned int g_chain_run_flags[64];
static int g_chain_runs = 0;
static int g_chain_last_source = -1;
static int g_chain_last_rate_hz = 0;
/* When set, the real speech AGC runs over each call's samples with their learn flags, as the gain stage does (issues
   #518, #668). */
static dsd_speech_agc* g_chain_agc = NULL;

static void
chain_stub_note_run(size_t len, unsigned int flags) {
    if (g_chain_runs < 64) {
        g_chain_run_len[g_chain_runs] = len;
        g_chain_run_flags[g_chain_runs] = flags;
        g_chain_runs++;
    }
}

/* The runs of @p learn (NULL: one run of @p flags), each noted with its own DSD_ANALOG_AUDIO_LEARN. */
static unsigned int
chain_stub_note_runs(size_t n, unsigned int flags, const uint8_t* learn) {
    if (!learn) {
        chain_stub_note_run(n, flags);
        return flags;
    }
    const unsigned int base = flags & ~DSD_ANALOG_AUDIO_LEARN;
    unsigned int any = 0U;
    size_t start = 0;
    while (start < n) {
        const int on = learn[start] != 0U;
        size_t end = start + 1U;
        while (end < n && (learn[end] != 0U) == on) {
            end++;
        }
        chain_stub_note_run(end - start, base | (on ? DSD_ANALOG_AUDIO_LEARN : 0U));
        any |= on ? DSD_ANALOG_AUDIO_LEARN : 0U;
        start = end;
    }
    return base | any;
}

int
// NOLINTNEXTLINE(misc-use-internal-linkage)
dsd_analog_audio_process_runs_f(const dsd_opts* opts, dsd_state* state, dsd_analog_audio_chain chain, float* buf,
                                size_t n, dsd_analog_audio_source source, int rate_hz, unsigned int flags,
                                const uint8_t* learn) {
    (void)opts;
    (void)state;
    (void)chain;
    g_chain_calls++;
    g_chain_last_flags = chain_stub_note_runs(n, flags, learn);
    g_chain_last_source = (int)source;
    g_chain_last_rate_hz = rate_hz;
    g_chain_seen_len = 0;
    if (!buf || n == 0U) {
        return 0;
    }
    const size_t cap = sizeof(g_chain_seen) / sizeof(g_chain_seen[0]);
    const size_t keep = n < cap ? n : cap;
    DSD_MEMCPY(g_chain_seen, buf, keep * sizeof(float));
    g_chain_seen_len = (int)keep;
    if (g_chain_removes_tone) {
        DSD_MEMSET(buf, 0, n * sizeof(float));
    }
    if (g_chain_agc && (flags & DSD_ANALOG_AUDIO_DISCARD) == 0U) {
        if (learn) {
            dsd_speech_agc_process_runs(g_chain_agc, buf, n, learn);
        } else {
            dsd_speech_agc_process(g_chain_agc, buf, n, (flags & DSD_ANALOG_AUDIO_LEARN) != 0U, 1, 0);
        }
    }
    return 0;
}

int
// NOLINTNEXTLINE(misc-use-internal-linkage)
dsd_analog_audio_process_f(const dsd_opts* opts, dsd_state* state, dsd_analog_audio_chain chain, float* buf, size_t n,
                           dsd_analog_audio_source source, int rate_hz, unsigned int flags) {
    return dsd_analog_audio_process_runs_f(opts, state, chain, buf, n, source, rate_hz, flags, NULL);
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
dsd_analog_audio_block_begin(const dsd_opts* opts, dsd_state* state, dsd_analog_audio_chain chain) {
    (void)opts;
    (void)state;
    (void)chain;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
dsd_analog_audio_note_reception(const dsd_state* state) {
    (void)state;
}

static void
init_symbol_replay_fixture(dsd_opts* opts, dsd_state* state) {
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    opts->audio_in_type = AUDIO_IN_SYMBOL_BIN;
    opts->input_volume_multiplier = 1;
    state->samplesPerSymbol = 1;
    state->symbolCenter = 0;
    state->rf_mod = 0;
    state->jitter = -1;
}

static void
put_le_i16(unsigned char* out, int16_t value) {
    uint16_t u = (uint16_t)value;
    out[0] = (unsigned char)(u & 0xFFU);
    out[1] = (unsigned char)((u >> 8) & 0xFFU);
}

static void
put_le_u32(unsigned char* out, uint32_t value) {
    out[0] = (unsigned char)(value & 0xFFU);
    out[1] = (unsigned char)((value >> 8) & 0xFFU);
    out[2] = (unsigned char)((value >> 16) & 0xFFU);
    out[3] = (unsigned char)((value >> 24) & 0xFFU);
}

static void
write_soft_header(FILE* file) {
    unsigned char header[DSD_SYMBOL_CAPTURE_SOFT_HEADER_SIZE] = {
        'D', 'S', 'D', 'N', 'S', 'Y', 'M', '2', 2, DSD_SYMBOL_CAPTURE_SOFT_RECORD_SIZE, 0, 0, 0, 0, 0, 0,
    };
    assert(fwrite(header, 1, sizeof(header), file) == sizeof(header));
}

/* A soft record whose symbol is @p raw_symbol, the float's bits. */
static void
fill_soft_record(unsigned char* record, uint8_t dibit, uint8_t reliability, int16_t llr0, int16_t llr1,
                 uint32_t raw_symbol) {
    DSD_MEMSET(record, 0, DSD_SYMBOL_CAPTURE_SOFT_RECORD_SIZE);
    record[0] = dibit;
    record[1] = reliability;
    put_le_i16(record + 2, llr0);
    put_le_i16(record + 4, llr1);
    put_le_u32(record + 6, raw_symbol);
}

static void
write_soft_record_bits(FILE* file, uint8_t dibit, uint8_t reliability, int16_t llr0, int16_t llr1,
                       uint32_t raw_symbol) {
    unsigned char record[DSD_SYMBOL_CAPTURE_SOFT_RECORD_SIZE];
    fill_soft_record(record, dibit, reliability, llr0, llr1, raw_symbol);
    assert(fwrite(record, 1, sizeof(record), file) == sizeof(record));
}

static void
write_soft_record(FILE* file, uint8_t dibit, uint8_t reliability, int16_t llr0, int16_t llr1, float symbol) {
    uint32_t raw_symbol = 0;
    DSD_MEMCPY(&raw_symbol, &symbol, sizeof(raw_symbol));
    write_soft_record_bits(file, dibit, reliability, llr0, llr1, raw_symbol);
}

static void
test_soft_symbol_replay_record(void) {
    static dsd_opts opts;
    static dsd_state state;
    init_symbol_replay_fixture(&opts, &state);

    opts.symbolfile = tmpfile();
    assert(opts.symbolfile != NULL);
    write_soft_header(opts.symbolfile);
    write_soft_record(opts.symbolfile, 3, 77, -1234, 2345, 2.5f);
    rewind(opts.symbolfile);

    float symbol = getSymbol(&opts, &state, 0);
    assert(fabsf(symbol - 2.5f) < 0.0001f);
    assert(state.symbolc == 3);
    assert(state.symbol_replay_format == DSD_SYMBOL_REPLAY_FORMAT_SOFT);
    assert(state.symbol_replay_header_checked == 1);
    assert(state.symbol_replay_has_soft == 1);
    assert(state.symbol_replay_soft.reliability == 77);
    assert(state.symbol_replay_soft.llr[0] == -1234);
    assert(state.symbol_replay_soft.llr[1] == 2345);
    assert(fabsf(state.symbol_replay_soft_symbol - 2.5f) < 0.0001f);
    assert(state.symbol_replay_soft_records == 1U);
    assert(state.symbolcnt == 1);
    assert(g_cleanup_calls == 0);
    /* The dibit reader takes the record's dibit and metric in place of digitize()'s. */
    assert(state.symbol_replay_fixup == 1U);

    fclose(opts.symbolfile);
    opts.symbolfile = NULL;
}

static void
test_short_file_falls_back_to_legacy_replay(void) {
    static dsd_opts opts;
    static dsd_state state;
    init_symbol_replay_fixture(&opts, &state);

    opts.symbolfile = tmpfile();
    assert(opts.symbolfile != NULL);
    assert(fputc(2, opts.symbolfile) != EOF);
    assert(fputc(1, opts.symbolfile) != EOF);
    rewind(opts.symbolfile);

    assert(symbol_level_matches(getSymbol(&opts, &state, 0), 2U));
    assert(state.symbol_replay_format == DSD_SYMBOL_REPLAY_FORMAT_LEGACY);
    assert(state.symbol_replay_header_checked == 1);
    assert(state.symbol_replay_has_soft == 0);
    assert(state.symbolc == 2);

    assert(symbol_level_matches(getSymbol(&opts, &state, 0), 1U));
    assert(state.symbolc == 1);
    assert(state.symbolcnt == 2);
    assert(g_cleanup_calls == 0);

    fclose(opts.symbolfile);
    opts.symbolfile = NULL;
}

/*
 * Issue #634: a legacy capture that ends mid-frame in a terminal session finishes the frame on erasures until the
 * engine switches to Pulse. The two-level readers (D-STAR, ProVoice) take a legacy capture's bit at full confidence, so
 * the symbol after the end is marked unusable, which dsd_two_level_symbol_reliability() turns into no confidence
 * (DIBIT_TWO_LEVEL_RELIABILITY), rather than the capture's last bit repeated.
 */
static void
test_ended_legacy_capture_reads_unusable_symbols(void) {
    static dsd_opts opts;
    static dsd_state state;
    init_symbol_replay_fixture(&opts, &state);
    opts.audio_out_type = 0;
    opts.frontend_kind = DSD_FRONTEND_TERMINAL;
    g_cleanup_calls = 0;

    opts.symbolfile = tmpfile();
    assert(opts.symbolfile != NULL);
    assert(fputc(3, opts.symbolfile) != EOF);
    rewind(opts.symbolfile);

    assert(symbol_level_matches(getSymbol(&opts, &state, 1), 3U));
    assert(state.symbol_replay_symbol_unusable == 0);

    for (int i = 0; i < 3; i++) {
        assert(getSymbol(&opts, &state, 1) == 0.0f);
        assert(opts.symbolfile == NULL);
        assert(state.input_fallback_pending == 1);
        assert(state.symbol_replay_symbol_unusable == 1);
    }
    assert(g_cleanup_calls == 0);
    state.input_fallback_pending = 0;
    state.symbol_replay_symbol_unusable = 0;
}

/*
 * dsd_state::symbolcnt free-runs for the life of the process, so it reaches its type's limit
 * after about 5.2 days at 4800 symbols/s. As a signed int that increment was undefined
 * behaviour and aborted the asan-ubsan build (issue #395); unsigned, it wraps to zero and
 * decoding continues. Every reader differences it modulo 2^32, so the wrap costs nothing.
 *
 * This case is a UBSan tripwire, and which preset runs it decides what a revert looks like.
 * Only `ctest --preset asan-ubsan-debug` sets UBSAN_OPTIONS=halt_on_error=1 (in
 * CMakePresets.json), so only there does the signed increment abort and fail the test; under
 * UBSan's default options the "signed integer overflow" diagnostic prints and the binary
 * still exits 0, which ctest reports as Passed. What catches a revert under dev-debug is the
 * build instead: the assertions below compare the field against uint32_t values, which is a
 * -Werror=sign-compare break once it is signed again. Do not read a dev-debug pass as having
 * exercised the overflow.
 */
static void
test_symbol_count_wraps_instead_of_overflowing(void) {
    static dsd_opts opts;
    static dsd_state state;
    init_symbol_replay_fixture(&opts, &state);
    g_cleanup_calls = 0;

    opts.symbolfile = tmpfile();
    assert(opts.symbolfile != NULL);
    assert(fputc(2, opts.symbolfile) != EOF);
    assert(fputc(1, opts.symbolfile) != EOF);
    rewind(opts.symbolfile);

    /* The value that used to trap: one past INT32_MAX is where the signed increment was
     * undefined. Unsigned, it is just another symbol. */
    state.symbolcnt = (uint32_t)INT32_MAX;
    assert(symbol_level_matches(getSymbol(&opts, &state, 0), 2U));
    assert(state.symbolcnt == (uint32_t)INT32_MAX + 1U);

    /* And the type's own limit rolls over to zero rather than trapping in turn. */
    state.symbolcnt = UINT32_MAX;
    assert(symbol_level_matches(getSymbol(&opts, &state, 0), 1U));
    assert(state.symbolcnt == 0U);
    assert(g_cleanup_calls == 0);

    fclose(opts.symbolfile);
    opts.symbolfile = NULL;
}

static void
test_debug_replay_reopens_and_reprobes(void) {
    char path[DSD_TEST_PATH_MAX];
    int fd = dsd_test_mkstemp(path, sizeof(path), "dsdneo_symbol_replay");
    assert(fd >= 0);
    FILE* file = dsd_test_fdopen(fd, "wb");
    assert(file != NULL);
    write_soft_header(file);
    write_soft_record(file, 0, 31, 100, -100, -3.0f);
    assert(fclose(file) == 0);

    static dsd_opts opts;
    static dsd_state state;
    init_symbol_replay_fixture(&opts, &state);
    state.debug_mode = 1;
    DSD_SNPRINTF(opts.audio_in_dev, sizeof(opts.audio_in_dev), "%s", path);
    opts.symbolfile = dsd_fopen_existing_regular_file(path, "rb");
    assert(opts.symbolfile != NULL);

    assert(getSymbol(&opts, &state, 0) == -3.0f);
    assert(state.symbol_replay_soft_records == 1U);
    assert(state.symbol_replay_format == DSD_SYMBOL_REPLAY_FORMAT_SOFT);
    const uint32_t first_pass_epoch = state.symbol_clock_epoch;

    state.symbol_replay_format = DSD_SYMBOL_REPLAY_FORMAT_LEGACY;
    state.symbol_replay_header_checked = 1;
    state.symbol_replay_has_soft = 1;
    assert(getSymbol(&opts, &state, 0) == -3.0f);
    assert(opts.symbolfile != NULL);
    assert(opts.audio_in_type == AUDIO_IN_SYMBOL_BIN);
    assert(state.symbol_replay_format == DSD_SYMBOL_REPLAY_FORMAT_SOFT);
    assert(state.symbol_replay_header_checked == 1);
    assert(state.symbol_replay_has_soft == 1);
    assert(state.symbol_replay_soft_records == 2U);
    assert(g_cleanup_calls == 0);
    /* The capture starting over is no continuation of the last pass on the symbol clock (issue #729). */
    assert(state.symbol_clock_epoch != first_pass_epoch);

    fclose(opts.symbolfile);
    opts.symbolfile = NULL;
    remove(path);
}

/* A looped replay (-~) whose capture cannot be opened again (removed while it played) ends the session, as the end of a
   capture does without the loop. It went on without a file, the last dibit standing in for every symbol. */
static void
test_debug_replay_that_cannot_reopen_ends_the_session(void) {
    char path[DSD_TEST_PATH_MAX];
    int fd = dsd_test_mkstemp(path, sizeof(path), "dsdneo_symbol_replay");
    assert(fd >= 0);
    FILE* file = dsd_test_fdopen(fd, "wb");
    assert(file != NULL);
    write_soft_header(file);
    write_soft_record(file, 0, 31, 100, -100, -3.0f);
    assert(fclose(file) == 0);

    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts != NULL && state != NULL);
    init_symbol_replay_fixture(opts, state);
    state->debug_mode = 1;
    g_cleanup_calls = 0;
    exitflag = 0;
    opts->symbolfile = dsd_fopen_existing_regular_file(path, "rb");
    assert(opts->symbolfile != NULL);
    assert(symbol_level_matches(getSymbol(opts, state, 0), 3U));
    assert(exitflag == 0);
    dsd_input_failure_clear();

    /* The name the reopen uses finds nothing (an open file cannot be removed on Windows). */
    DSD_SNPRINTF(opts->audio_in_dev, sizeof(opts->audio_in_dev), "%s", "missing-symbol.bin");
    (void)getSymbol(opts, state, 0);
    assert(opts->symbolfile == NULL);
    assert(g_cleanup_calls == 1);
    assert(exitflag == 1);
    /* The run says why it ended. */
    dsd_input_failure failure;
    dsd_input_failure_get(&failure);
    assert(failure.kind == DSD_INPUT_FAILURE_FILE);
    dsd_input_failure_clear();

    exitflag = 0;
    g_cleanup_calls = 0;
    remove(path);
    free(state);
    free(opts);
}

static void
test_missing_symbol_file_returns_error_symbol(void) {
    static dsd_opts opts;
    static dsd_state state;
    init_symbol_replay_fixture(&opts, &state);
    DSD_SNPRINTF(opts.audio_in_dev, sizeof(opts.audio_in_dev), "%s", "missing-symbol.bin");
    g_cleanup_calls = 0;
    exitflag = 0;

    float symbol = getSymbol(&opts, &state, 0);
    assert(symbol == -1.0f);
    assert(state.symbolcnt == 1);
    assert(state.symbol_replay_header_checked == 0);
    assert(state.symbol_replay_has_soft == 0);
    assert(g_cleanup_calls == 0);
    assert(exitflag == 0);
}

static void
assert_unsupported_soft_header_is_rejected(uint8_t version, uint8_t record_size) {
    static dsd_opts opts;
    static dsd_state state;
    init_symbol_replay_fixture(&opts, &state);
    opts.symbolfile = tmpfile();
    assert(opts.symbolfile != NULL);

    unsigned char header[DSD_SYMBOL_CAPTURE_SOFT_HEADER_SIZE] = {
        'D', 'S', 'D', 'N', 'S', 'Y', 'M', '2', version, record_size, 0, 0, 0, 0, 0, 0,
    };
    assert(fwrite(header, 1, sizeof(header), opts.symbolfile) == sizeof(header));
    rewind(opts.symbolfile);
    g_cleanup_calls = 0;
    exitflag = 0;

    float symbol = getSymbol(&opts, &state, 0);
    assert(symbol == 0.0f);
    assert(opts.symbolfile == NULL);
    assert(state.symbol_replay_format == DSD_SYMBOL_REPLAY_FORMAT_UNKNOWN);
    assert(state.symbol_replay_header_checked == 1);
    assert(state.symbol_replay_has_soft == 0);
    assert(g_cleanup_calls == 1);
    assert(exitflag == 1);
}

static void
test_unsupported_soft_headers_are_rejected(void) {
    assert_unsupported_soft_header_is_rejected(3U, DSD_SYMBOL_CAPTURE_SOFT_RECORD_SIZE);
    assert_unsupported_soft_header_is_rejected(2U, DSD_SYMBOL_CAPTURE_SOFT_RECORD_SIZE + 1U);
}

/*
 * The file-backed header-check cases below count their failures instead of aborting, so a failing check still closes
 * and removes the files it made (the temporary-file audit counts what a failed test leaves); main() fails at the end
 * when any did.
 */
static int g_probe_check_failures = 0;

static int
probe_check(int ok, const char* what) {
    if (!ok) {
        DSD_FPRINTF(stderr, "FAIL: %s\n", what);
        g_probe_check_failures++;
    }
    return ok;
}

/* A symbol capture fixture: a file the test helpers create, removed by remove_capture_fixture(). */
typedef struct {
    char path[DSD_TEST_PATH_MAX];
} capture_fixture;

/* The fixture's file, opened with @p mode: "w+b" for a capture that reads, "wb" for a stream whose reads fail. NULL,
   counted, when it cannot be made; nothing is left then. */
static FILE*
open_capture_fixture(capture_fixture* fixture, const char* mode) {
    const int fd = dsd_test_mkstemp(fixture->path, sizeof(fixture->path), "dsdneo_symbol_probe");
    if (fd < 0) {
        (void)probe_check(0, "capture fixture: create");
        return NULL;
    }
    FILE* file = dsd_test_fdopen(fd, mode);
    if (!probe_check(file != NULL, "capture fixture: open")) {
        (void)dsd_close(fd);
        (void)remove(fixture->path);
    }
    return file;
}

/* Closes the capture when the code under test left it open, then removes the fixture's file. */
static void
remove_capture_fixture(dsd_opts* opts, capture_fixture* fixture) {
    if (opts->symbolfile != NULL) {
        fclose(opts->symbolfile);
        opts->symbolfile = NULL;
    }
    (void)probe_check(remove(fixture->path) == 0, "capture fixture: remove");
}

/* A capture of @p count dibits 1, 2, 3, 0, ... with no header, at its start, opened with @p mode; NULL, counted and
   with nothing left, when it cannot be written. */
static FILE*
legacy_capture(capture_fixture* fixture, int count, const char* mode) {
    FILE* file = open_capture_fixture(fixture, mode);
    if (file == NULL) {
        return NULL;
    }
    int written = 1;
    for (int i = 0; i < count && written; i++) {
        written = fputc((i + 1) & 3, file) != EOF;
    }
    if (!probe_check(written && fflush(file) == 0, "capture fixture: write")) {
        fclose(file);
        (void)remove(fixture->path);
        return NULL;
    }
    rewind(file);
    return file;
}

/* A test double for the probe's rewind on a stream that cannot seek (a pipe, for one). */
static int
refused_seek(FILE* file, long offset, int whence) {
    (void)file;
    (void)offset;
    (void)whence;
    errno = ESPIPE;
    return -1;
}

/* The soft header and the two records the kept-answer case reads; 0 when a write fails (the caller counts it and still
   removes the fixture). */
static int
write_kept_soft_capture(FILE* file) {
    static const unsigned char k_header[DSD_SYMBOL_CAPTURE_SOFT_HEADER_SIZE] = {
        'D', 'S', 'D', 'N', 'S', 'Y', 'M', '2', 2, DSD_SYMBOL_CAPTURE_SOFT_RECORD_SIZE, 0, 0, 0, 0, 0, 0,
    };
    const float symbols[2] = {-1.0f, 3.0f};
    const uint8_t dibits[2] = {2, 1};
    if (fwrite(k_header, 1, sizeof k_header, file) != sizeof k_header) {
        return 0;
    }
    for (int i = 0; i < 2; i++) {
        uint32_t raw_symbol = 0;
        DSD_MEMCPY(&raw_symbol, &symbols[i], sizeof(raw_symbol));
        unsigned char record[DSD_SYMBOL_CAPTURE_SOFT_RECORD_SIZE];
        fill_soft_record(record, dibits[i], (uint8_t)(90 + i), (int16_t)(11 + i), (int16_t)(-11 - i), raw_symbol);
        if (fwrite(record, 1, sizeof record, file) != sizeof record) {
            return 0;
        }
    }
    return fflush(file) == 0;
}

/* A decoder options/state pair on the heap, set up for symbol capture replay. */
static void
alloc_symbol_replay_fixture(dsd_opts** opts, dsd_state** state) {
    *opts = (dsd_opts*)calloc(1, sizeof(**opts));
    *state = (dsd_state*)calloc(1, sizeof(**state));
    assert(*opts != NULL && *state != NULL);
    init_symbol_replay_fixture(*opts, *state);
}

/*
 * Issue #1023: the header check the engine's setup runs (dsd_symbol_replay_check_header()) leaves a capture where its
 * first symbol is, keeps its answer for the stream, and the first read takes that answer without probing again: a
 * second probe of a soft capture would read its first record as a header, and of a headerless one would rewind it.
 */
static void
test_replay_header_check_result_is_kept_for_the_stream(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    alloc_symbol_replay_fixture(&opts, &state);
    capture_fixture fixture;
    g_cleanup_calls = 0;
    exitflag = 0;

    opts->symbolfile = legacy_capture(&fixture, 20, "w+b");
    if (opts->symbolfile != NULL) {
        probe_check(dsd_symbol_replay_check_header(opts, state) == 0, "kept: legacy check");
        probe_check(state->symbol_replay_format == DSD_SYMBOL_REPLAY_FORMAT_LEGACY, "kept: legacy format");
        probe_check(state->symbol_replay_header_checked == 1, "kept: legacy checked");
        probe_check(opts->symbolfile != NULL && ftell(opts->symbolfile) == 0L, "kept: legacy at its first dibit");
        /* Kept: a second probe would read the first 16 dibits as a header and meet the refused rewind. */
        dsd_symbol_test_set_replay_probe_seek(refused_seek);
        probe_check(dsd_symbol_replay_check_header(opts, state) == 0, "kept: second check answers from the stream");
        probe_check(opts->symbolfile != NULL && symbol_level_matches(getSymbol(opts, state, 0), 1U),
                    "kept: first dibit");
        probe_check(opts->symbolfile != NULL && symbol_level_matches(getSymbol(opts, state, 0), 2U),
                    "kept: second dibit");
        dsd_symbol_test_set_replay_probe_seek(NULL);
        probe_check(opts->symbolfile != NULL, "kept: legacy capture still open");
        remove_capture_fixture(opts, &fixture);
    }

    init_symbol_replay_fixture(opts, state);
    opts->symbolfile = open_capture_fixture(&fixture, "w+b");
    if (opts->symbolfile != NULL) {
        if (probe_check(write_kept_soft_capture(opts->symbolfile), "kept: soft capture write")) {
            rewind(opts->symbolfile);
            probe_check(dsd_symbol_replay_check_header(opts, state) == 0, "kept: soft check");
            probe_check(state->symbol_replay_format == DSD_SYMBOL_REPLAY_FORMAT_SOFT, "kept: soft format");
            probe_check(opts->symbolfile != NULL
                            && ftell(opts->symbolfile) == (long)DSD_SYMBOL_CAPTURE_SOFT_HEADER_SIZE,
                        "kept: soft at its record");
            probe_check(opts->symbolfile != NULL && fabsf(getSymbol(opts, state, 0) + 1.0f) < 0.0001f
                            && state->symbolc == 2,
                        "kept: first record");
            probe_check(opts->symbolfile != NULL && fabsf(getSymbol(opts, state, 0) - 3.0f) < 0.0001f
                            && state->symbolc == 1,
                        "kept: second record");
            probe_check(state->symbol_replay_soft_records == 2U, "kept: records counted");
            probe_check(g_cleanup_calls == 0 && exitflag == 0, "kept: the session goes on");
        }
        remove_capture_fixture(opts, &fixture);
    }

    /* No open capture: nothing to check. */
    init_symbol_replay_fixture(opts, state);
    probe_check(dsd_symbol_replay_check_header(opts, state) == -1, "no capture: refused");
    probe_check(dsd_symbol_replay_check_header(NULL, state) == -1, "no options: refused");
    free(state);
    free(opts);
}

/* What one header check that must refuse did: its result, the diagnostic it logged and printed and the failure it
   reported, with @p failure_code as its errno value (0: any nonzero value, for a read error whose errno value the C
   library picks). The stderr capture is always read, which removes its file. */
static void
expect_replay_header_check_refuses(dsd_opts* opts, dsd_state* state, const char* diagnostic, int failure_code) {
    dsd_input_failure_clear();
    /* Logged as an error, which the terminal UI keeps while it hides stderr. */
    char logged[512];
    dsd_neo_log_capture_error(logged, sizeof logged);
    dsd_test_capture_stderr cap;
    if (!probe_check(dsd_test_capture_stderr_begin(&cap, "dsdneo_symbol_probe_err") == 0, "refusal: capture stderr")) {
        dsd_neo_log_capture_error(NULL, 0);
        return;
    }
    const int rc = dsd_symbol_replay_check_header(opts, state);
    const int ended = dsd_test_capture_stderr_end(&cap) == 0;
    dsd_neo_log_capture_error(NULL, 0);
    char err[1024];
    err[0] = '\0';
    const int read = dsd_test_capture_stderr_read(&cap, err, sizeof(err)) == 0;
    probe_check(ended && read, "refusal: stderr captured");
    probe_check(rc == -1, "refusal: the check refuses");
    probe_check(strstr(logged, diagnostic) == logged, "refusal: logged as an error");
    if (!probe_check(strstr(err, diagnostic) != NULL, "refusal: printed")) {
        DSD_FPRINTF(stderr, "  printed \"%s\", not \"%s\"\n", err, diagnostic);
    }
    probe_check(opts->symbolfile == NULL, "refusal: capture closed");
    probe_check(state->symbol_replay_format == DSD_SYMBOL_REPLAY_FORMAT_UNKNOWN, "refusal: format unknown");
    probe_check(state->symbol_replay_header_checked == 1, "refusal: checked");
    dsd_input_failure failure;
    dsd_input_failure_get(&failure);
    probe_check(failure.kind == DSD_INPUT_FAILURE_FILE, "refusal: a file input failure");
    probe_check(failure_code != 0 ? failure.native_code == failure_code : failure.native_code != 0,
                "refusal: its errno value");
    dsd_input_failure_clear();
}

/* A headerless capture of 40 dibits the probe cannot use: @p unreadable for a stream whose reads fail, else one whose
   rewind is refused (the seek test double stays set until the caller clears it). 0 when it could not be made. */
static int
open_unusable_capture(dsd_opts* opts, dsd_state* state, capture_fixture* fixture, int unreadable) {
    init_symbol_replay_fixture(opts, state);
    DSD_SNPRINTF(opts->audio_in_dev, sizeof(opts->audio_in_dev), "%s", "unreadable.bin");
    opts->symbolfile = legacy_capture(fixture, 40, unreadable ? "wb" : "w+b");
    dsd_symbol_test_set_replay_probe_seek(unreadable ? NULL : refused_seek);
    return opts->symbolfile != NULL;
}

/* A recognized header the reader cannot use, written as @p len bytes of @p header: the same refusal the engine's setup
   makes, with its own words. */
static void
expect_bad_header_refused(dsd_opts* opts, dsd_state* state, const unsigned char* header, size_t len) {
    capture_fixture fixture;
    init_symbol_replay_fixture(opts, state);
    DSD_SNPRINTF(opts->audio_in_dev, sizeof(opts->audio_in_dev), "%s", "unsupported.bin");
    opts->symbolfile = open_capture_fixture(&fixture, "w+b");
    if (opts->symbolfile == NULL) {
        return;
    }
    if (probe_check(fwrite(header, 1, len, opts->symbolfile) == len, "bad header: write")) {
        rewind(opts->symbolfile);
        expect_replay_header_check_refuses(opts, state, "Unsupported symbol capture header in unsupported.bin", EINVAL);
    }
    remove_capture_fixture(opts, &fixture);
}

/*
 * Issue #1023: a header read that fails, or a headerless capture the probe cannot put back at its first dibit, is a
 * capture that cannot be read, not a headerless one: the check refuses it with a read error, reports a file input
 * failure and closes it. A refused header reports the same failure. The read used to be taken as a short headerless
 * file and the failed rewind ignored, which dropped the capture's first 16 dibits. The failing read is a real stream
 * error (a stream opened for writing only), so the probe's own ferror() check is what refuses it.
 */
static void
test_replay_header_check_refuses_read_and_rewind_failures(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    alloc_symbol_replay_fixture(&opts, &state);
    capture_fixture fixture;
    for (int unreadable = 1; unreadable >= 0; unreadable--) {
        if (open_unusable_capture(opts, state, &fixture, unreadable)) {
            expect_replay_header_check_refuses(
                opts, state, "Error reading symbol capture unreadable.bin: ", unreadable ? 0 : ESPIPE);
            remove_capture_fixture(opts, &fixture);
        }
        dsd_symbol_test_set_replay_probe_seek(NULL);
    }

    /* The reader's own check (a capture a debug pass reopened or a switch installed) ends the session on it. */
    for (int unreadable = 1; unreadable >= 0; unreadable--) {
        if (open_unusable_capture(opts, state, &fixture, unreadable)) {
            g_cleanup_calls = 0;
            exitflag = 0;
            probe_check(fabsf(getSymbol(opts, state, 0)) < 0.0001f, "reader: no symbol");
            probe_check(opts->symbolfile == NULL, "reader: capture closed");
            probe_check(state->symbol_replay_format == DSD_SYMBOL_REPLAY_FORMAT_UNKNOWN, "reader: format unknown");
            probe_check(g_cleanup_calls == 1 && exitflag == 1, "reader: the session ends");
            dsd_input_failure_clear();
            remove_capture_fixture(opts, &fixture);
        }
        dsd_symbol_test_set_replay_probe_seek(NULL);
    }
    exitflag = 0;

    static const unsigned char kBadHeaders[][DSD_SYMBOL_CAPTURE_SOFT_HEADER_SIZE] = {
        {'D', 'S', 'D', 'N', 'S', 'Y', 'M', '2', 3, DSD_SYMBOL_CAPTURE_SOFT_RECORD_SIZE, 0, 0, 0, 0, 0, 0},
        {'D', 'S', 'D', 'N', 'S', 'Y', 'M', '2', 2, DSD_SYMBOL_CAPTURE_SOFT_RECORD_SIZE + 1, 0, 0, 0, 0, 0, 0},
        {'D', 'S', 'D', 'N', 'S', 'Y', 'M', '2', 2, DSD_SYMBOL_CAPTURE_SOFT_RECORD_SIZE, 0, 0, 0, 0, 0, 0},
    };
    expect_bad_header_refused(opts, state, kBadHeaders[0], sizeof(kBadHeaders[0]));
    expect_bad_header_refused(opts, state, kBadHeaders[1], sizeof(kBadHeaders[1]));
    expect_bad_header_refused(opts, state, kBadHeaders[2], 8U);
    expect_bad_header_refused(opts, state, kBadHeaders[2], sizeof(kBadHeaders[2]) - 1U);

    /* A short headerless capture and an empty one end without an error: headerless, as before. */
    for (int count = 0; count < 2; count++) {
        init_symbol_replay_fixture(opts, state);
        opts->symbolfile = legacy_capture(&fixture, count * 5, "w+b");
        if (opts->symbolfile != NULL) {
            probe_check(dsd_symbol_replay_check_header(opts, state) == 0, "short legacy: accepted");
            probe_check(state->symbol_replay_format == DSD_SYMBOL_REPLAY_FORMAT_LEGACY, "short legacy: format");
            probe_check(opts->symbolfile != NULL && ftell(opts->symbolfile) == 0L, "short legacy: at its first dibit");
            remove_capture_fixture(opts, &fixture);
        }
    }
    free(state);
    free(opts);
}

static void
test_soft_header_without_record_cleans_up_at_eof(void) {
    static dsd_opts opts;
    static dsd_state state;
    init_symbol_replay_fixture(&opts, &state);
    DSD_SNPRINTF(opts.audio_in_dev, sizeof(opts.audio_in_dev), "%s", "soft-header-only.bin");
    opts.symbolfile = tmpfile();
    assert(opts.symbolfile != NULL);
    write_soft_header(opts.symbolfile);
    rewind(opts.symbolfile);
    g_cleanup_calls = 0;
    exitflag = 0;

    float symbol = getSymbol(&opts, &state, 0);
    assert(symbol == 0.0f);
    assert(opts.symbolfile == NULL);
    assert(state.symbol_replay_format == DSD_SYMBOL_REPLAY_FORMAT_SOFT);
    assert(state.symbol_replay_header_checked == 1);
    assert(state.symbol_replay_has_soft == 0);
    assert(state.symbol_replay_soft_records == 0U);
    assert(g_cleanup_calls == 1);
    assert(exitflag == 1);
}

static void
test_float_symbol_replay_scales_values(void) {
    static dsd_opts opts;
    static dsd_state state;
    init_symbol_replay_fixture(&opts, &state);
    opts.audio_in_type = AUDIO_IN_SYMBOL_FLT;
    opts.symbolfile = tmpfile();
    assert(opts.symbolfile != NULL);
    float value = 0.25f;
    assert(fwrite(&value, sizeof(value), 1, opts.symbolfile) == 1);
    rewind(opts.symbolfile);
    g_cleanup_calls = 0;
    exitflag = 0;

    float symbol = getSymbol(&opts, &state, 0);
    assert(fabsf(symbol - 2500.0f) < 0.0001f);
    assert(state.symbolcnt == 1);
    assert(g_cleanup_calls == 0);
    assert(exitflag == 0);

    fclose(opts.symbolfile);
    opts.symbolfile = NULL;
}

/* A TETRA session reads a float symbol file's symbols as they are: the file holds the symbols an I/Q input's CQPSK
 * demodulator recovered (outer levels +-3, inner +-1), and TETRA's frame-sync slicer cuts them at the fixed thresholds
 * 0 and +-2 of that domain, as it cuts the RTL front end's symbols and a soft capture's. Scaled by 10000 like the other
 * modes' symbols, both inner levels sliced as outer ones and no training sequence matched. */
static void
test_float_symbol_replay_keeps_tetra_symbols(void) {
    static dsd_opts opts;
    static dsd_state state;
    init_symbol_replay_fixture(&opts, &state);
    opts.audio_in_type = AUDIO_IN_SYMBOL_FLT;
    opts.frame_tetra = 1;
    state.rf_mod = 1;
    opts.symbolfile = tmpfile();
    assert(opts.symbolfile != NULL);
    const float levels[] = {1.0f, 3.0f, -1.0f, -3.0f, 0.75f};
    assert(fwrite(levels, sizeof(levels[0]), sizeof(levels) / sizeof(levels[0]), opts.symbolfile)
           == sizeof(levels) / sizeof(levels[0]));
    rewind(opts.symbolfile);
    g_cleanup_calls = 0;
    exitflag = 0;

    for (size_t i = 0; i < sizeof(levels) / sizeof(levels[0]); i++) {
        float symbol = getSymbol(&opts, &state, 0);
        if (fabsf(symbol - levels[i]) > 0.0001f) {
            DSD_FPRINTF(stderr, "FAIL: TETRA float symbol %zu read as %f, stored %f\n", i, (double)symbol,
                        (double)levels[i]);
            assert(0);
        }
    }
    assert(state.symbolcnt == 5);
    assert(g_cleanup_calls == 0);

    fclose(opts.symbolfile);
    opts.symbolfile = NULL;
}

static void
test_float_symbol_replay_eof_sets_exitflag(void) {
    static dsd_opts opts;
    static dsd_state state;
    init_symbol_replay_fixture(&opts, &state);
    opts.audio_in_type = AUDIO_IN_SYMBOL_FLT;
    opts.symbolfile = tmpfile();
    assert(opts.symbolfile != NULL);
    g_cleanup_calls = 0;
    exitflag = 0;

    float symbol = getSymbol(&opts, &state, 0);
    assert(symbol == 0.0f);
    assert(state.symbolcnt == 1);
    assert(g_cleanup_calls == 0);
    assert(exitflag == 1);
    /* No symbol was read: the 0 given in its place is an erasure, not a level the readers may measure. */
    assert(state.symbol_replay_fixup == 1U);

    fclose(opts.symbolfile);
    opts.symbolfile = NULL;
}

/* The bits of the float at @p value. The symbol checks below compare bits: the fast-math build folds isfinite(). */
static uint32_t
stored_float_bits(const float* value) {
    uint32_t bits = 0;
    DSD_MEMCPY(&bits, value, sizeof(bits));
    return bits;
}

/* Stored symbols a file can hold that the reader must not hand on: NaNs, infinities and magnitudes past its bound. */
static const uint32_t kUnusableSymbolBits[] = {
    0x7FC00000u, /* NaN */
    0xFFC00001u, /* a negative NaN with a payload */
    0x7F800000u, /* +Inf */
    0xFF800000u, /* -Inf */
    0x7149F2CAu, /* 1e30 */
    0xF149F2CAu, /* -1e30 */
};

/*
 * A symbol file is external data. A soft record whose stored symbol is Inf, NaN or 2^31 or more in magnitude still
 * decides its dibit, with the record's soft metrics, and its symbol reads as 0, marked unusable: an amplitude with no
 * information must add no confidence of its own, and 0 alone is a confident bit against off-centre thresholds. The symbol used to go on as stored, into the level statistics and the (int)lrintf() of
 * get_dibit_and_analog_signal(), which has no defined result for such a value. The records around it read as written.
 */
static void
test_soft_symbol_replay_bounds_stored_symbols(void) {
    static dsd_opts opts;
    static dsd_state state;
    init_symbol_replay_fixture(&opts, &state);
    opts.symbolfile = tmpfile();
    assert(opts.symbolfile != NULL);
    write_soft_header(opts.symbolfile);

    const size_t bad_count = sizeof(kUnusableSymbolBits) / sizeof(kUnusableSymbolBits[0]);
    const uint32_t past_bound[] = {0x4F000000u, 0xCF000000u}; /* +-2^31 */
    const uint32_t below_bound = 0x4EFFFFFFu;                 /* the largest float below 2^31 */
    for (size_t i = 0; i < bad_count; i++) {
        write_soft_record_bits(opts.symbolfile, (uint8_t)(i & 3U), (uint8_t)(10U + i), (int16_t)(100 + (int)i),
                               (int16_t)(-100 - (int)i), kUnusableSymbolBits[i]);
        write_soft_record(opts.symbolfile, (uint8_t)((i + 1U) & 3U), 200, 7, -7, 2.5f);
    }
    write_soft_record_bits(opts.symbolfile, 1, 30, 1, -1, past_bound[0]);
    write_soft_record_bits(opts.symbolfile, 2, 31, 2, -2, past_bound[1]);
    write_soft_record_bits(opts.symbolfile, 3, 32, 3, -3, below_bound);
    rewind(opts.symbolfile);
    g_cleanup_calls = 0;
    exitflag = 0;

    for (size_t i = 0; i < bad_count + 1U; i++) {
        const int unusable = i < bad_count;
        for (int pass = 0; pass < (unusable ? 2 : 3); pass++) {
            float symbol = getSymbol(&opts, &state, 0);
            uint8_t dibit = 0;
            uint32_t want = 0;
            if (unusable && pass == 0) {
                dibit = (uint8_t)(i & 3U);
                want = 0x00000000u; /* +0.0 */
                assert(state.symbol_replay_soft.reliability == (uint8_t)(10U + i));
                assert(state.symbol_replay_soft.llr[0] == (int16_t)(100 + (int)i));
                assert(state.symbol_replay_soft.llr[1] == (int16_t)(-100 - (int)i));
            } else if (unusable) {
                dibit = (uint8_t)((i + 1U) & 3U);
                float written = 2.5f;
                want = stored_float_bits(&written);
            } else if (pass < 2) {
                dibit = (uint8_t)(pass + 1);
                want = 0x00000000u; /* +0.0: past the bound */
            } else {
                dibit = 3;
                want = below_bound;
            }
            if (stored_float_bits(&symbol) != want || stored_float_bits(&state.symbol_replay_soft_symbol) != want) {
                DSD_FPRINTF(stderr, "FAIL: soft record %zu/%d read as 0x%08X (stored 0x%08X), not 0x%08X\n", i, pass,
                            (unsigned)stored_float_bits(&symbol),
                            (unsigned)stored_float_bits(&state.symbol_replay_soft_symbol), (unsigned)want);
                assert(0);
            }
            assert(state.symbolc == dibit);
            assert(state.symbol_replay_has_soft == 1);
            const int marked = (unusable && pass == 0) || (!unusable && pass < 2);
            assert(state.symbol_replay_symbol_unusable == marked);
        }
    }
    assert(state.symbol_replay_soft_records == 2U * bad_count + 3U);
    assert(g_cleanup_calls == 0);

    fclose(opts.symbolfile);
    opts.symbolfile = NULL;
}

/* A float symbol file's unusable symbol (Inf, NaN, or 2^17 or more, which the reader's x10000 would carry past 2^31)
 * reads as 0, in its place, marked unusable; the symbols around it read scaled as written. It used to go on as Inf or
 * NaN. */
static void
test_float_symbol_replay_bounds_stored_symbols(void) {
    static dsd_opts opts;
    static dsd_state state;
    init_symbol_replay_fixture(&opts, &state);
    opts.audio_in_type = AUDIO_IN_SYMBOL_FLT;
    opts.symbolfile = tmpfile();
    assert(opts.symbolfile != NULL);

    const size_t bad_count = sizeof(kUnusableSymbolBits) / sizeof(kUnusableSymbolBits[0]);
    const float quarter = 0.25f;
    uint32_t quarter_bits = stored_float_bits(&quarter);
    for (size_t i = 0; i < bad_count; i++) {
        assert(fwrite(&kUnusableSymbolBits[i], sizeof(uint32_t), 1, opts.symbolfile) == 1);
        assert(fwrite(&quarter_bits, sizeof(uint32_t), 1, opts.symbolfile) == 1);
    }
    const uint32_t edges[] = {0x48000000u, 0xC8000000u, 0x47FFFFFFu}; /* +-2^17, the largest float below 2^17 */
    assert(fwrite(edges, sizeof(edges[0]), sizeof(edges) / sizeof(edges[0]), opts.symbolfile)
           == sizeof(edges) / sizeof(edges[0]));
    rewind(opts.symbolfile);
    g_cleanup_calls = 0;
    exitflag = 0;

    const float scaled_quarter = 0.25f * 10000.0f;
    const float edge_scaled = 131071.9921875f * 10000.0f;
    for (size_t i = 0; i < 2U * bad_count + 3U; i++) {
        float symbol = getSymbol(&opts, &state, 0);
        uint32_t want = 0U; /* every unusable symbol reads as +0 */
        int marked = 1;
        if (i < 2U * bad_count && (i & 1U)) {
            want = stored_float_bits(&scaled_quarter);
            marked = 0;
        } else if (i == 2U * bad_count + 2U) {
            want = stored_float_bits(&edge_scaled);
            marked = 0;
        }
        if (stored_float_bits(&symbol) != want || state.symbol_replay_symbol_unusable != marked) {
            DSD_FPRINTF(stderr, "FAIL: float symbol %zu read as 0x%08X (unusable %d), not 0x%08X (unusable %d)\n", i,
                        (unsigned)stored_float_bits(&symbol), state.symbol_replay_symbol_unusable, (unsigned)want,
                        marked);
            assert(0);
        }
        /* The dibit reader erases an unusable symbol's dibit. */
        assert(state.symbol_replay_fixup == (uint8_t)marked);
    }
    assert(state.symbolcnt == 2U * bad_count + 3U);
    assert(g_cleanup_calls == 0);

    fclose(opts.symbolfile);
    opts.symbolfile = NULL;
    exitflag = 0;
}

/* The 2400 sym/s grid rules hold the same instants of a symbol at every span they run at. At 20 samples per symbol
   (48 kHz) a crossing at index 7..10 slips the grid back a sample and 11..14 forward, so a grid walking back stops with
   its crossing at 6/20 of a symbol and one walking forward at 14/20; the averaging window is samples 7..13. At 30 and
   40 samples per symbol (72 and 96 kHz) the grid stops at the same 6/20 and 14/20, and the window holds the samples
   whose instants lie in 7/20..13/20. At 40 the rule once parked the grid at 13 (6.5/20), and a 96 kHz dPMR stream lost
   2 of its 29 headers at every timing phase. At an odd span the band edges fall between samples, and a crossing index
   goes with its endpoint: at 15 (36 kHz) index 5, (4, 5], across the edge at 4.5, slips back, and index 8, (7, 8],
   across the middle at 7.5, slips forward. Reading those intervals as across an edge instead was measured no better on
   real NXDN48 at 36 kHz and lost dPMR headers (dsd_symbol.c, symbol_adjust_timing_nxdn()). 4800 sym/s keeps its GFSK
   rule at 40. */
static void
test_2400_grid_rules_scale_by_time(void) {
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(state != NULL);
    static const int kSpans[] = {20, 30, 40, 60};
    for (size_t k = 0; k < sizeof(kSpans) / sizeof(kSpans[0]); k++) {
        const int sps = kSpans[k];
        const int back_stop = (6 * sps) / 20;
        const int forward_stop = (14 * sps) / 20;
        assert(dsd_symbol_test_2400_grid(state, sps, 2400, back_stop, 0, NULL) == 0);
        assert(dsd_symbol_test_2400_grid(state, sps, 2400, back_stop + 1, 0, NULL) == -1);
        assert(dsd_symbol_test_2400_grid(state, sps, 2400, (10 * sps) / 20, 0, NULL) == -1);
        assert(dsd_symbol_test_2400_grid(state, sps, 2400, (10 * sps) / 20 + 1, 0, NULL) == 1);
        assert(dsd_symbol_test_2400_grid(state, sps, 2400, forward_stop, 0, NULL) == 1);
        assert(dsd_symbol_test_2400_grid(state, sps, 2400, forward_stop + 1, 0, NULL) == 0);
        for (int i = 0; i < sps; i++) {
            int in_window = -1;
            (void)dsd_symbol_test_2400_grid(state, sps, 2400, -1, i, &in_window);
            assert(in_window == (20 * i >= 7 * sps && 20 * i <= 13 * sps));
        }
    }
    /* 36 kHz, index by index: back 5..7, forward 8..10; the grid stops at 4 and 11. */
    static const int k15[] = {0, 0, 0, 0, 0, -1, -1, -1, 1, 1, 1, 0, 0, 0, 0, 0};
    for (int j = 0; j <= 15; j++) {
        assert(dsd_symbol_test_2400_grid(state, 15, 2400, j, 0, NULL) == k15[j]);
    }
    int in_window = -1;
    (void)dsd_symbol_test_2400_grid(state, 20, 2400, -1, 7, &in_window);
    assert(in_window == 1);
    (void)dsd_symbol_test_2400_grid(state, 20, 2400, -1, 13, &in_window);
    assert(in_window == 1);
    (void)dsd_symbol_test_2400_grid(state, 20, 2400, -1, 14, &in_window);
    assert(in_window == 0);
    /* 4800 sym/s at 40 samples per symbol: the GFSK rule (centre 19), no 2400 sym/s window. */
    assert(dsd_symbol_test_2400_grid(state, 40, 4800, 13, 0, NULL) == 0);
    assert(dsd_symbol_test_2400_grid(state, 40, 4800, 19, 0, NULL) == -1);
    (void)dsd_symbol_test_2400_grid(state, 40, 4800, -1, 20, &in_window);
    assert(in_window == 0);
    /* The hook times the state for the symbol rate it is given and records it (issue #1027). */
    state->symbol_timing_symbol_rate_hz = 1234;
    (void)dsd_symbol_test_2400_grid(state, 20, 2400, -1, 0, NULL);
    assert(state->samplesPerSymbol == 20 && state->symbol_timing_symbol_rate_hz == 2400);
    state->symbol_timing_symbol_rate_hz = 1234;
    (void)dsd_symbol_test_2400_grid(state, 40, 4800, -1, 0, NULL);
    assert(state->samplesPerSymbol == 40 && state->symbol_timing_symbol_rate_hz == 4800);
    free(state);
}

static void
test_symbol_helper_window_sync_and_timing_contracts(void) {
    int l_edge = 0;
    int r_edge = 0;
    dsd_symbol_test_select_window(0, DSD_SYNC_YSF_POS, DSD_SYNC_NONE, 0, &l_edge, &r_edge);
    assert(l_edge == 1);
    assert(r_edge == 2);

    dsd_symbol_test_select_window(0, DSD_SYNC_NONE, DSD_SYNC_NONE, 0, &l_edge, &r_edge);
    assert(l_edge == 2);
    assert(r_edge == 2);

    dsd_symbol_test_select_window(0, DSD_SYNC_YSF_POS, DSD_SYNC_NONE, 1, &l_edge, &r_edge);
    assert(l_edge == 2);
    assert(r_edge == 2);

    dsd_symbol_test_select_window(1, DSD_SYNC_NONE, DSD_SYNC_NONE, 0, &l_edge, &r_edge);
    assert(l_edge == 1);
    assert(r_edge == 2);

    dsd_symbol_test_select_window(2, DSD_SYNC_NONE, DSD_SYNC_NONE, 0, &l_edge, &r_edge);
    assert(l_edge == 1);
    assert(r_edge == 1);

    int jitter_after = 99;
    assert(dsd_symbol_test_adjust_timing_index(20, 9, 0, 8, 0, 20, 0, &jitter_after) == -1);
    assert(jitter_after == -1);
    assert(dsd_symbol_test_adjust_timing_index(20, 9, 0, 12, 0, 20, 0, &jitter_after) == 1);
    assert(jitter_after == -1);

    assert(dsd_symbol_test_adjust_timing_index(10, 4, 1, 3, 0, 10, 0, &jitter_after) == 1);
    assert(dsd_symbol_test_adjust_timing_index(10, 4, 1, 7, 0, 10, 0, &jitter_after) == -1);
    assert(dsd_symbol_test_adjust_timing_index(10, 4, 2, 4, 0, 10, 0, &jitter_after) == -1);
    assert(dsd_symbol_test_adjust_timing_index(10, 4, 2, 6, 0, 10, 0, &jitter_after) == 1);
    assert(dsd_symbol_test_adjust_timing_index(10, 4, 0, 4, 0, 10, 0, &jitter_after) == -1);
    assert(dsd_symbol_test_adjust_timing_index(10, 4, 0, 6, 0, 10, 0, &jitter_after) == 1);

    jitter_after = 99;
    assert(dsd_symbol_test_adjust_timing_index(10, 4, 0, 4, 1, 10, 0, &jitter_after) == 0);
    assert(jitter_after == 4);
    assert(dsd_symbol_test_adjust_timing_index(10, 4, 0, 4, 0, 1, 0, &jitter_after) == 0);
    assert(jitter_after == 4);
    assert(dsd_symbol_test_adjust_timing_index(10, 4, 0, 4, 0, 10, 1, &jitter_after) == 1);
    assert(jitter_after == 4);
}

static void
test_symbol_helper_analog_i16_conversion_contract(void) {
    const float input[] = {40000.0f, -40000.0f, 123.6f, -123.4f, 0.49f, -0.51f};
    short output[sizeof(input) / sizeof(input[0])] = {0};

    assert(dsd_symbol_test_convert_analog_block_to_i16(NULL, output, 1U) == 0U);
    assert(dsd_symbol_test_convert_analog_block_to_i16(input, NULL, 1U) == 0U);
    assert(dsd_symbol_test_convert_analog_block_to_i16(input, output, (unsigned int)(sizeof(input) / sizeof(input[0])))
           == (unsigned int)(sizeof(input) / sizeof(input[0])));
    assert(output[0] == 32767);
    assert(output[1] == -32768);
    assert(output[2] == 124);
    assert(output[3] == -123);
    assert(output[4] == 0);
    assert(output[5] == -1);
}

/* The symbolizer's filter for this sync reads, sample for sample, as @p wrapper's impulse response. */
static void
expect_matched_filter_is(const dsd_opts* opts, const dsd_state* state, float (*wrapper)(float, int), const char* what) {
    enum { kImpulseSamples = 160 };

    static float want[kImpulseSamples];
    init_rrc_filter_memory();
    for (int n = 0; n < kImpulseSamples; n++) {
        want[n] = wrapper(n == 0 ? 1.0f : 0.0f, state->samplesPerSymbol);
    }
    init_rrc_filter_memory();
    for (int n = 0; n < kImpulseSamples; n++) {
        const float got = dsd_symbol_test_apply_matched_filter(opts, state, n == 0 ? 1.0f : 0.0f, 0, 0);
        if (fabsf(got - want[n]) > 1e-6f) {
            DSD_FPRINTF(stderr, "%s: impulse response sample %d is %.6f, want %.6f\n", what, n, (double)got,
                        (double)want[n]);
            assert(0);
        }
    }
}

/* NXDN96 and NXDN48 run one receive pulse in symbols (NXDN TS 1-A 3.5), NXDN96's at 4800 symbol/s; dPMR runs the same
   pulse under its own kind (issue #834: NXDN96 ran DMR's root raised cosine). */
static void
test_symbol_matched_filter_uses_active_nxdn_variant(void) {
    static dsd_opts opts;
    static dsd_state state;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.use_cosine_filter = 1;
    opts.frame_nxdn48 = 1;
    opts.frame_nxdn96 = 1;
    state.lastsynctype = DSD_SYNC_NXDN_POS;
    state.samplesPerSymbol = 10;
    state.sps_hunt_idx = DSD_FRAME_SYNC_SPS_PROFILE_4800_4;
    expect_matched_filter_is(&opts, &state, nxdn_filter, "NXDN96");

    state.samplesPerSymbol = 20;
    state.sps_hunt_idx = DSD_FRAME_SYNC_SPS_PROFILE_2400_4;
    expect_matched_filter_is(&opts, &state, nxdn_filter, "NXDN48");

    opts.frame_dpmr = 1;
    state.lastsynctype = DSD_SYNC_DPMR_FS1_POS;
    expect_matched_filter_is(&opts, &state, dpmr_filter, "dPMR");

    state.samplesPerSymbol = 10;
    state.lastsynctype = DSD_SYNC_DMR_BS_DATA_POS;
    expect_matched_filter_is(&opts, &state, dmr_filter, "DMR");
    state.lastsynctype = DSD_SYNC_YSF_POS;
    expect_matched_filter_is(&opts, &state, dmr_filter, "YSF");
}

/* Every M17 sync hands the stream to the receive half of M17's own pulse, the encoder's root-raised-cosine taps at
   unity DC gain, as each other mode's sync hands it to that mode's filter; the hunt stays unfiltered (issue #834). */
static void
test_symbol_matched_filter_runs_m17_rrc_after_an_m17_sync(void) {
    static dsd_opts opts;
    static dsd_state state;
    static const int syncs[] = {DSD_SYNC_M17_LSF_POS, DSD_SYNC_M17_LSF_NEG, DSD_SYNC_M17_STR_POS, DSD_SYNC_M17_STR_NEG,
                                DSD_SYNC_M17_PKT_POS, DSD_SYNC_M17_PKT_NEG, DSD_SYNC_M17_BRT_POS, DSD_SYNC_M17_BRT_NEG,
                                DSD_SYNC_M17_PRE_POS, DSD_SYNC_M17_PRE_NEG, DSD_SYNC_M17_EOT_POS, DSD_SYNC_M17_EOT_NEG};
    double tap_sum = 0.0;
    for (int n = 0; n < DSD_M17_RRC_48KHZ_TAP_COUNT; n++) {
        tap_sum += dsd_m17_rrc_48khz_taps[n];
    }

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.use_cosine_filter = 1;
    opts.frame_m17 = 1;
    state.samplesPerSymbol = 10;
    for (size_t s = 0; s < sizeof(syncs) / sizeof(syncs[0]); s++) {
        state.lastsynctype = syncs[s];
        init_rrc_filter_memory();
        for (int n = 0; n < DSD_M17_RRC_48KHZ_TAP_COUNT; n++) {
            const float got = dsd_symbol_test_apply_matched_filter(&opts, &state, n == 0 ? 1.0f : 0.0f, 0, 0);
            const float want = (float)(dsd_m17_rrc_48khz_taps[n] / tap_sum);
            if (fabsf(got - want) > 1e-6f) {
                DSD_FPRINTF(stderr, "M17 sync %d: impulse response tap %d is %.6f, want %.6f\n", syncs[s], n,
                            (double)got, (double)want);
                assert(0);
            }
        }
    }

    state.lastsynctype = DSD_SYNC_NONE;
    init_rrc_filter_memory();
    assert(fabsf(dsd_symbol_test_apply_matched_filter(&opts, &state, 1.0f, 0, 0) - 1.0f) < 1e-6f);
}

static void
test_symbol_helper_rtl_cache_and_center_contract(void) {
#ifdef USE_RADIO
    int values[10] = {0};
    int run_dir = 7;
    int run_len = 3;
    int dir_out = 99;

    assert(dsd_symbol_test_rtl_cache_and_center_contract(NULL) == 0);
    assert(dsd_symbol_test_rtl_cache_and_center_contract(values) == 10);
    /* A stream flush the profile refresh meets ahead of any take still breaks the symbol clock's epoch (issue #729). */
    unsigned int epochs[3] = {0U, 0U, 0U};
    assert(dsd_symbol_test_rtl_flush_epochs(epochs) == 3);
    assert(epochs[1] == epochs[0]);
    assert(epochs[2] != epochs[1]);
    assert(values[0] == 1);
    assert(values[1] == 8);
    assert(values[2] == 1);
    assert(values[3] == 0);
    assert(values[4] == 2);
    assert(values[5] == 4800);
    assert(values[6] == 1);
    assert(values[7] == 125);
    assert(values[8] == 1);
    assert(values[9] == 0);

    assert(dsd_symbol_test_auto_center_step_direction(5, 10, NULL, &run_len, &dir_out) == 0);
    assert(dsd_symbol_test_auto_center_step_direction(5, 10, &run_dir, NULL, &dir_out) == 0);
    assert(dsd_symbol_test_auto_center_step_direction(5, 10, &run_dir, &run_len, NULL) == 0);

    assert(dsd_symbol_test_auto_center_step_direction(5, 10, &run_dir, &run_len, &dir_out) == 0);
    assert(run_dir == 0);
    assert(run_len == 0);
    assert(dir_out == 99);

    assert(dsd_symbol_test_auto_center_step_direction(11, 10, &run_dir, &run_len, &dir_out) == 1);
    assert(run_dir == 1);
    assert(run_len == 1);
    assert(dir_out == 1);

    assert(dsd_symbol_test_auto_center_step_direction(12, 10, &run_dir, &run_len, &dir_out) == 1);
    assert(run_dir == 1);
    assert(run_len == 2);
    assert(dir_out == 1);

    assert(dsd_symbol_test_auto_center_step_direction(-12, 10, &run_dir, &run_len, &dir_out) == 1);
    assert(run_dir == -1);
    assert(run_len == 1);
    assert(dir_out == -1);
#endif
}

/* ---- Received-tone tap (issue #522) ----------------------------------------------------- */

static uint32_t g_fake_rtl_generation = 1U;

/* The fake stream's output rate: 48 kHz unless a case overrides the demod resampler (issue #633). */
static unsigned int g_fake_rtl_rate_hz = 48000U;

static unsigned int
fake_rtl_output_rate_hz(void) {
    return g_fake_rtl_rate_hz;
}

static int
fake_rtl_output_kind(void) {
    return RTL_STREAM_OUTPUT_AUDIO_MONITOR;
}

static uint32_t
fake_rtl_stream_generation(void) {
    return g_fake_rtl_generation;
}

/* The analog receive profile the fake stream publishes: this kind (NFM unless a case says otherwise) at this width,
   with the channel filter on or not. */
static int g_fake_rtl_analog_kind = DSD_ANALOG_DEMOD_FM;
static int g_fake_rtl_analog_width_hz = 12500;
static int g_fake_rtl_analog_lpf_on = 1;

static int
fake_rtl_analog_profile(int* out_kind, int* out_width_hz, int* out_lpf_on) {
    if (out_kind) {
        *out_kind = g_fake_rtl_analog_kind;
    }
    if (out_width_hz) {
        *out_width_hz = g_fake_rtl_analog_width_hz;
    }
    if (out_lpf_on) {
        *out_lpf_on = g_fake_rtl_analog_lpf_on;
    }
    return 1;
}

static void
install_fake_rtl_hooks(int installed) {
    dsd_rtl_stream_metrics_hooks hooks;
    DSD_MEMSET(&hooks, 0, sizeof(hooks));
    if (installed) {
        hooks.output_rate_hz = fake_rtl_output_rate_hz;
        hooks.output_kind = fake_rtl_output_kind;
        hooks.stream_generation = fake_rtl_stream_generation;
        hooks.analog_profile = fake_rtl_analog_profile;
    }
    dsd_rtl_stream_metrics_hooks_set(&hooks);
}

/* The analog FM monitor on 48 kHz PCM input, with the block power above the squelch. */
static void
init_analog_monitor_fixture(dsd_opts* opts, dsd_state* state) {
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    opts->audio_in_type = AUDIO_IN_WAV;
    opts->wav_sample_rate = 48000;
    opts->input_volume_multiplier = 1;
    opts->analog_only = 1;
    opts->monitor_input_audio = 1;
    opts->use_hpf = 1;
    opts->rtl_pwr = 1.0;
    opts->rtl_squelch_level = 0.0;
    opts->audio_gainA = 1.0f;
    g_chain_removes_tone = 1;
}

static double g_tone_phase = 0.0;
/* The rate the generated tone is sampled at; tests that change the input rate change it too. */
static double g_tone_fs = 48000.0;

static void
fill_tone_block(float* block, unsigned int count, double hz, double amp) {
    for (unsigned int i = 0; i < count; i++) {
        block[i] = (float)(amp * cos(g_tone_phase));
        g_tone_phase += 2.0 * M_PI * hz / g_tone_fs;
        if (g_tone_phase > 2.0 * M_PI) {
            g_tone_phase -= 2.0 * M_PI;
        }
    }
}

/* Bit-for-bit equality of two sample blocks: the tap must hand the voice filters the very
   samples it was given, so no tolerance applies. */
static int
same_sample_bits(const float* a, const float* b, int count) {
    for (int i = 0; i < count; i++) {
        uint32_t a_bits = 0U;
        uint32_t b_bits = 0U;
        DSD_MEMCPY(&a_bits, &a[i], sizeof(a_bits));
        DSD_MEMCPY(&b_bits, &b[i], sizeof(b_bits));
        if (a_bits != b_bits) {
            return 0;
        }
    }
    return 1;
}

/* Feed @p blocks 20 ms blocks of a 100 Hz tone through the whole unsynced finalize step and
   check each one reached the voice filters exactly as it went in. */
static void
feed_tone_blocks(dsd_opts* opts, dsd_state* state, int blocks) {
    float block[960];
    for (int b = 0; b < blocks; b++) {
        fill_tone_block(block, 960U, 100.0, 3000.0);
        assert(dsd_symbol_test_finalize_unsynced_analog_block(opts, state, block, 960U) == 960U);
        assert(g_chain_seen_len == 960);
        assert(same_sample_bits(g_chain_seen, block, 960));
    }
}

static int
rx_tone_locked_on_100(const dsd_state* state) {
    return state->analog_rx.tone_state == DSD_ANALOG_TONE_STATE_LOCKED
           && state->analog_rx.tone_kind == DSD_ANALOG_TONE_KIND_CTCSS && state->analog_rx.ctcss_tenths_hz == 1000;
}

static void
test_rx_tone_tap_reads_raw_block_before_voice_filters(void) {
    static dsd_opts opts;
    static dsd_state state;
    install_fake_rtl_hooks(0);
    init_analog_monitor_fixture(&opts, &state);

    /* 600 ms of a 100 Hz tone. The stubbed voice high-pass removes all of it from everything
       after it in the block's path, so the lock can only have come from the tap reading the
       raw block before that filter -- and feed_tone_blocks() checked every block reached the
       filter exactly as it went in. */
    feed_tone_blocks(&opts, &state, 30);
    assert(rx_tone_locked_on_100(&state));
    assert(state.analog_rx.carrier_open == 1);
    assert(state.analog_rx.gate == DSD_ANALOG_TONE_GATE_OFF);

    /* Detection off (a digital mode): the same blocks reach the filters byte for byte, so
       the tap's presence changes nothing about the audio either way. */
    opts.analog_only = 0;
    feed_tone_blocks(&opts, &state, 2);
    assert(state.analog_rx.tone_state == DSD_ANALOG_TONE_STATE_INACTIVE);
    dsd_state_ext_free_all(&state);
}

/* No tone published: the tap never listened for one (the AM monitor), or forgot what it heard. */
static int
rx_tone_publishes_no_tone(const dsd_state* state) {
    return state->analog_rx.tone_state == DSD_ANALOG_TONE_STATE_INACTIVE
           && state->analog_rx.tone_kind == DSD_ANALOG_TONE_KIND_NONE && state->analog_rx.ctcss_tenths_hz == 0
           && state->analog_rx.dcs_code == 0 && state->analog_rx.dcs_inverted == 0;
}

/* Nothing of a reception published, the carrier included. */
static int
rx_tone_publishes_nothing(const dsd_state* state) {
    return rx_tone_publishes_no_tone(state) && state->analog_rx.carrier_open == 0;
}

/* Put the monitor on @p kind, as the -fM or -fA preset and the front end's published profile do together. */
static void
set_monitor_kind(dsd_opts* opts, int kind) {
    opts->analog_demod = kind;
    g_fake_rtl_analog_kind = kind;
}

/* CTCSS and DCS are FM signalling, so received-tone detection runs on the FM monitor only (issue #524). The same
   CTCSS-bearing monitor blocks that lock on the FM monitor publish no tone on the AM monitor, only its carrier, and
   reach the voice filters unchanged either way (feed_tone_blocks()). A live switch to AM forgets the FM lock at the
   next block, and a switch back finds the tone again from scratch. */
static void
test_rx_tone_tap_is_fm_only(void) {
    static dsd_opts opts;
    static dsd_state state;
    install_fake_rtl_hooks(1);
    init_analog_monitor_fixture(&opts, &state);
    opts.audio_in_type = AUDIO_IN_RTL;

    set_monitor_kind(&opts, DSD_ANALOG_DEMOD_AM);
    assert(dsd_analog_monitor_tap_active(&opts) && !dsd_analog_tone_detection_active(&opts));
    feed_tone_blocks(&opts, &state, 30);
    assert(rx_tone_publishes_no_tone(&state) && state.analog_rx.carrier_open == 1);

    set_monitor_kind(&opts, DSD_ANALOG_DEMOD_FM);
    feed_tone_blocks(&opts, &state, 30);
    assert(rx_tone_locked_on_100(&state));
    assert(state.analog_rx.carrier_open == 1);

    /* The block that sees the switch (a new published profile) starts a new reception; the next ones keep the AM
       carrier and still no tone. */
    set_monitor_kind(&opts, DSD_ANALOG_DEMOD_AM);
    feed_tone_blocks(&opts, &state, 1);
    assert(rx_tone_publishes_nothing(&state));
    feed_tone_blocks(&opts, &state, 30);
    assert(rx_tone_publishes_no_tone(&state) && state.analog_rx.carrier_open == 1);

    set_monitor_kind(&opts, DSD_ANALOG_DEMOD_FM);
    feed_tone_blocks(&opts, &state, 30);
    assert(rx_tone_locked_on_100(&state));

    /* A switch the decoder makes before the front end publishes it (the profile still FM) forgets the lock at the
       next read too, and one back to FM finds the tone from scratch rather than keep the lock from before AM. */
    opts.analog_demod = DSD_ANALOG_DEMOD_AM;
    feed_tone_blocks(&opts, &state, 1);
    assert(rx_tone_publishes_no_tone(&state));
    opts.analog_demod = DSD_ANALOG_DEMOD_FM;
    feed_tone_blocks(&opts, &state, 1);
    assert(!rx_tone_locked_on_100(&state));
    feed_tone_blocks(&opts, &state, 30);
    assert(rx_tone_locked_on_100(&state));

    install_fake_rtl_hooks(0);
    dsd_state_ext_free_all(&state);
}

static void
test_rx_tone_clears_on_unannounced_retune(void) {
    static dsd_opts opts;
    static dsd_state state;
    float block[960];

    /* RTL input: a manual or UDP-driven retune shows up only as a new stream generation. */
    install_fake_rtl_hooks(1);
    init_analog_monitor_fixture(&opts, &state);
    opts.audio_in_type = AUDIO_IN_RTL;
    feed_tone_blocks(&opts, &state, 30);
    assert(rx_tone_locked_on_100(&state));
    uint32_t generation = state.analog_rx.generation;
    g_fake_rtl_generation++;
    fill_tone_block(block, 960U, 100.0, 3000.0);
    (void)dsd_symbol_test_finalize_unsynced_analog_block(&opts, &state, block, 960U);
    assert(state.analog_rx.tone_state == DSD_ANALOG_TONE_STATE_IDLE);
    assert(state.analog_rx.tone_kind == DSD_ANALOG_TONE_KIND_NONE);
    assert(state.analog_rx.ctcss_tenths_hz == 0);
    assert(state.analog_rx.generation != generation);
    /* The new channel's own tone locks again from scratch. */
    feed_tone_blocks(&opts, &state, 30);
    assert(rx_tone_locked_on_100(&state));

    /* PCM input under rigctl: no stream generation exists, the trunk-tuning one moves. */
    install_fake_rtl_hooks(0);
    opts.audio_in_type = AUDIO_IN_WAV;
    feed_tone_blocks(&opts, &state, 30);
    assert(rx_tone_locked_on_100(&state));
    generation = state.analog_rx.generation;
    dsd_trunk_tuning_generation_advance();
    fill_tone_block(block, 960U, 100.0, 3000.0);
    (void)dsd_symbol_test_finalize_unsynced_analog_block(&opts, &state, block, 960U);
    assert(state.analog_rx.tone_state == DSD_ANALOG_TONE_STATE_IDLE);
    assert(state.analog_rx.ctcss_tenths_hz == 0);
    assert(state.analog_rx.generation != generation);
    feed_tone_blocks(&opts, &state, 30);
    assert(rx_tone_locked_on_100(&state));

    /* An announced reset (scan row, target, mode change, stop) clears it at once. */
    generation = state.analog_rx.generation;
    dsd_analog_rx_reset(&state);
    assert(state.analog_rx.tone_state == DSD_ANALOG_TONE_STATE_INACTIVE);
    assert(state.analog_rx.carrier_open == 0);
    assert(state.analog_rx.ctcss_tenths_hz == 0);
    assert(state.analog_rx.generation != generation);
    dsd_state_ext_free_all(&state);
}

/* Feed one block of the 100 Hz tone after a change of the published analog profile and check the
   tap dropped it and started a new reception, then that the tone locks again from scratch. */
static void
expect_rx_tone_reset_on_profile_change(dsd_opts* opts, dsd_state* state) {
    float block[960];
    const uint32_t generation = state->analog_rx.generation;
    const uint32_t rtl_generation = g_fake_rtl_generation;
    fill_tone_block(block, 960U, 100.0, 3000.0);
    (void)dsd_symbol_test_finalize_unsynced_analog_block(opts, state, block, 960U);
    assert(g_fake_rtl_generation == rtl_generation);
    assert(state->analog_rx.tone_state == DSD_ANALOG_TONE_STATE_IDLE);
    assert(state->analog_rx.tone_kind == DSD_ANALOG_TONE_KIND_NONE);
    assert(state->analog_rx.ctcss_tenths_hz == 0);
    assert(state->analog_rx.generation != generation);
    feed_tone_blocks(opts, state, 30);
    assert(rx_tone_locked_on_100(state));
}

/* An analog profile the RTL stream applies on a running monitor without a family switch (a
   width-only change, or the channel filter turning on or off at the same width) keeps the
   stream's generation and its output ring and publishes the new profile
   (IO_RTL_ANALOG_FAMILY_SWITCH pins all three), so the tap tells that boundary by the profile
   the stream publishes. */
static void
test_rx_tone_clears_on_applied_analog_profile_change(void) {
    static dsd_opts opts;
    static dsd_state state;

    install_fake_rtl_hooks(1);
    init_analog_monitor_fixture(&opts, &state);
    opts.audio_in_type = AUDIO_IN_RTL;
    g_fake_rtl_analog_width_hz = 12500;
    g_fake_rtl_analog_lpf_on = 1;
    feed_tone_blocks(&opts, &state, 30);
    assert(rx_tone_locked_on_100(&state));
    /* The same profile published block after block is no boundary: the lock and its reception hold. */
    const uint32_t generation = state.analog_rx.generation;
    feed_tone_blocks(&opts, &state, 10);
    assert(rx_tone_locked_on_100(&state));
    assert(state.analog_rx.generation == generation);

    /* Width only. */
    g_fake_rtl_analog_width_hz = 8000;
    expect_rx_tone_reset_on_profile_change(&opts, &state);
    /* The channel filter only, at the width already published. */
    g_fake_rtl_analog_lpf_on = 0;
    expect_rx_tone_reset_on_profile_change(&opts, &state);

    g_fake_rtl_analog_width_hz = 12500;
    g_fake_rtl_analog_lpf_on = 1;
    install_fake_rtl_hooks(0);
    dsd_state_ext_free_all(&state);
}

/* Samples of the reset test's WAV: two blocks and all but two samples of a third of a 100 Hz
   tone on the old channel, then a block of seeded noise -- a carrier with no tone -- on the
   new one. The mid-block start test also leaves all but one sample of the third block pending,
   so the next sample completes it. */
enum {
    RESET_WAV_RATE = 2500,
    RESET_WAV_BLOCK = 960,
    RESET_WAV_PENDING = RESET_WAV_BLOCK - 2,
    RESET_WAV_PENDING_MAX = RESET_WAV_BLOCK - 1,
    RESET_WAV_TOTAL_MAX = (3 * RESET_WAV_BLOCK) + RESET_WAV_PENDING_MAX,
};

/* Write @p count samples as a mono 16-bit WAV at @p rate into a new private temp file. */
static int
write_mono_wav(char* path, size_t path_size, const char* prefix, int rate, const short* samples, int count) {
    int fd = dsd_test_mkstemp(path, path_size, prefix);
    if (fd < 0) {
        return -1;
    }
    dsd_close(fd);
    SF_INFO info;
    DSD_MEMSET(&info, 0, sizeof(info));
    info.samplerate = rate;
    info.channels = 1;
    info.format = SF_FORMAT_WAV | SF_FORMAT_PCM_16;
    SNDFILE* wav = sf_open(path, SFM_WRITE, &info);
    if (wav == NULL) {
        return -1;
    }
    const int ok = sf_write_short(wav, samples, count) == count;
    sf_close(wav);
    return ok ? 0 : -1;
}

/* A 100 Hz tone at 3000 peak on sample @p n of a @p rate input. */
static short
tone_100_sample(int n, int rate) {
    return (short)lround(3000.0 * cos(2.0 * M_PI * 100.0 * (double)n / (double)rate));
}

/* Seeded noise within +/-2048: a carrier with no tone. */
static short
noise_sample(uint32_t* rng) {
    *rng = (*rng * 1664525U) + 1013904223U;
    return (short)((int)(*rng >> 20) - 2048);
}

/* The reset tests' input: the old channel's 100 Hz tone, then the new channel's noise. */
static short g_reset_wav_samples[RESET_WAV_TOTAL_MAX];

/* Write the reset tests' input with @p pending samples of the old channel's third block, which
   the new channel's block then follows. */
static int
write_reset_wav_pending(char* path, size_t path_size, int pending) {
    assert(pending > 0 && pending <= RESET_WAV_PENDING_MAX);
    const int tone = (2 * RESET_WAV_BLOCK) + pending;
    const int total = tone + RESET_WAV_BLOCK;
    uint32_t rng = 0x2500U;
    for (int n = 0; n < total; n++) {
        g_reset_wav_samples[n] = n < tone ? tone_100_sample(n, RESET_WAV_RATE) : noise_sample(&rng);
    }
    return write_mono_wav(path, path_size, "dsdneo_rx_tone_reset", RESET_WAV_RATE, g_reset_wav_samples, total);
}

static int
write_reset_wav(char* path, size_t path_size) {
    return write_reset_wav_pending(path, path_size, RESET_WAV_PENDING);
}

/* Open a new private temp file for the raw WAV the symbol path writes, mono 16-bit at @p rate. */
static SNDFILE*
open_raw_wav_out(char* path, size_t path_size, int rate) {
    int fd = dsd_test_mkstemp(path, path_size, "dsdneo_rx_tone_raw");
    if (fd < 0) {
        return NULL;
    }
    dsd_close(fd);
    SF_INFO info;
    DSD_MEMSET(&info, 0, sizeof(info));
    info.samplerate = rate;
    info.channels = 1;
    info.format = SF_FORMAT_WAV | SF_FORMAT_PCM_16;
    return sf_open(path, SFM_WRITE, &info);
}

/* The raw WAV's rate: the analog sink rate, which the 2500 Hz input is converted to (issue #633). */
enum { RAW_WAV_SINK_RATE = 48000, RAW_WAV_SINK_MAX = (RESET_WAV_TOTAL_MAX * (RAW_WAV_SINK_RATE / 500)) / 5 + 64 };

/* Whether the WAV at @p path holds exactly the first @p count samples of the reset tests' input, converted from 2500 Hz
   to the 48 kHz sink rate in one unbroken stream: no sample lost, none added. */
static int
raw_wav_holds_reset_input(const char* path, int count) {
    static float in[RESET_WAV_TOTAL_MAX];
    static float want_f[RAW_WAV_SINK_MAX];
    static short got[RAW_WAV_SINK_MAX];
    for (int i = 0; i < count; i++) {
        in[i] = (float)g_reset_wav_samples[i];
    }
    dsd_rate_converter conv;
    dsd_rate_converter_init(&conv);
    assert(dsd_rate_converter_configure(&conv, RESET_WAV_RATE, RAW_WAV_SINK_RATE) == DSD_RATE_CONVERTER_CONVERTING);
    size_t consumed = 0;
    const int want = dsd_rate_converter_process(&conv, in, (size_t)count, want_f, RAW_WAV_SINK_MAX, &consumed);
    dsd_rate_converter_free(&conv);
    assert(want > 0 && consumed == (size_t)count);

    SF_INFO info;
    DSD_MEMSET(&info, 0, sizeof(info));
    SNDFILE* wav = sf_open(path, SFM_READ, &info);
    if (wav == NULL) {
        return 0;
    }
    const sf_count_t n = sf_read_short(wav, got, RAW_WAV_SINK_MAX);
    sf_close(wav);
    if (info.samplerate != RAW_WAV_SINK_RATE || info.frames != (sf_count_t)want || n != (sf_count_t)want) {
        DSD_FPRINTF(stderr, "raw WAV: %d Hz, %lld frames; want %d Hz, %d frames\n", info.samplerate,
                    (long long)info.frames, RAW_WAV_SINK_RATE, want);
        return 0;
    }
    for (int i = 0; i < want; i++) {
        float v = want_f[i];
        v = v > 32767.0f ? 32767.0f : (v < -32768.0f ? -32768.0f : v);
        if (got[i] != (short)lrintf(v)) {
            DSD_FPRINTF(stderr, "raw WAV: frame %d is %d, want %d\n", i, got[i], (int)lrintf(v));
            return 0;
        }
    }
    return 1;
}

/* The analog monitor reading @p path, a WAV at @p rate, one getSymbol() per sample. */
static void
open_monitor_wav(dsd_opts* opts, dsd_state* state, const char* path, int rate) {
    install_fake_rtl_hooks(0);
    init_analog_monitor_fixture(opts, state);
    opts->wav_sample_rate = rate;
    opts->rtl_squelch_level = -100.0;
    DSD_SNPRINTF(opts->audio_in_dev, sizeof(opts->audio_in_dev), "%s", path);
    opts->audio_in_file_info = (SF_INFO*)calloc(1, sizeof(*opts->audio_in_file_info));
    assert(opts->audio_in_file_info != NULL);
    opts->audio_in_file = sf_open(path, SFM_READ, opts->audio_in_file_info);
    assert(opts->audio_in_file != NULL);
    state->samplesPerSymbol = 1;
    state->symbolCenter = 0;
    state->jitter = -1;
    exitflag = 0;
}

static void
close_monitor_wav(dsd_opts* opts, dsd_state* state, const char* path) {
    sf_close(opts->audio_in_file);
    opts->audio_in_file = NULL;
    free(opts->audio_in_file_info);
    opts->audio_in_file_info = NULL;
    (void)remove(path);
    dsd_state_ext_free_all(state);
}

/*
 * A reset sets aside the part of the monitor block the symbol path has already assembled,
 * driven through getSymbol() on a 2500 Hz WAV, where one 960-sample block is 384 ms: long
 * enough to lock a tone on its own. The old channel's 100 Hz tone locks, 958 more of its
 * samples wait in the block, the receiver moves, and the new channel -- a carrier with no tone
 * -- completes that block and fills the next. Read as the new reception's opening audio, those
 * 958 samples would lock 100.0 Hz again from the old channel alone; the tap must not read them.
 * The audio must not lose them either: resets run in digital sessions too, at every acquisition
 * reset and lost TCP connection, and the raw WAV has to hold every sample of the input, converted
 * to the 48 kHz sink rate in one unbroken stream (issue #633).
 */
static void
test_rx_tone_reset_sets_the_pending_block_aside(void) {
    char wav_path[DSD_TEST_PATH_MAX];
    char raw_path[DSD_TEST_PATH_MAX];
    assert(write_reset_wav(wav_path, sizeof(wav_path)) == 0);
    static dsd_opts opts;
    static dsd_state state;
    open_monitor_wav(&opts, &state, wav_path, RESET_WAV_RATE);
    opts.wav_out_raw = open_raw_wav_out(raw_path, sizeof(raw_path), RAW_WAV_SINK_RATE);
    assert(opts.wav_out_raw != NULL);

    for (int n = 0; n < 2 * RESET_WAV_BLOCK; n++) {
        (void)getSymbol(&opts, &state, 0);
    }
    assert(rx_tone_locked_on_100(&state));
    for (int n = 0; n < RESET_WAV_PENDING; n++) {
        (void)getSymbol(&opts, &state, 0);
    }
    assert(state.analog_sample_counter == RESET_WAV_PENDING);
    assert(rx_tone_locked_on_100(&state));

    dsd_analog_rx_reset(&state);
    assert(state.analog_sample_counter == RESET_WAV_PENDING);
    assert(state.analog_rx.tone_state == DSD_ANALOG_TONE_STATE_INACTIVE);

    for (int n = 0; n < RESET_WAV_BLOCK; n++) {
        (void)getSymbol(&opts, &state, 0);
        assert(state.analog_rx.ctcss_tenths_hz != 1000);
    }
    assert(exitflag == 0 && state.analog_sample_counter == RESET_WAV_PENDING);
    /* The new channel was heard -- a carrier, still being evaluated -- and holds no tone, the
       old one's least of all. */
    assert(state.analog_rx.carrier_open == 1);
    assert(state.analog_rx.tone_state == DSD_ANALOG_TONE_STATE_ACQUIRING);
    assert(state.analog_rx.tone_kind == DSD_ANALOG_TONE_KIND_NONE && state.analog_rx.ctcss_tenths_hz == 0);

    /* Three whole blocks went out, the one the reset fell in with the old channel's 958
       samples in place. */
    sf_close(opts.wav_out_raw);
    opts.wav_out_raw = NULL;
    assert(raw_wav_holds_reset_input(raw_path, 3 * RESET_WAV_BLOCK));
    (void)remove(raw_path);
    close_monitor_wav(&opts, &state, wav_path);
}

enum { MID_BLOCK_START_AFTER_RESET = 1, MID_BLOCK_START_UNANNOUNCED = 0 };

/*
 * The same block pending when detection starts, in a digital mode where it has not run and so
 * has no session to set the samples aside with: after a reset there (@p reset_first), or with
 * no boundary announced at all. The raw WAV keeps every sample across the reset, as it does at
 * each acquisition reset of a digital session, and the tap starts listening when the analog
 * monitor does, at the sample it starts on, never at the start of a block that began before
 * it. Read from there, the @p pending samples of the old channel waiting in the block would
 * lock 100.0 Hz on the new one. With all but one sample of the block pending, the first sample
 * detection hears completes the block, so the tap is handed the whole block at once.
 */
static void
run_detection_starting_mid_block(int pending, int reset_first) {
    char wav_path[DSD_TEST_PATH_MAX];
    char raw_path[DSD_TEST_PATH_MAX];
    assert(write_reset_wav_pending(wav_path, sizeof(wav_path), pending) == 0);
    static dsd_opts opts;
    static dsd_state state;
    open_monitor_wav(&opts, &state, wav_path, RESET_WAV_RATE);
    opts.wav_out_raw = open_raw_wav_out(raw_path, sizeof(raw_path), RAW_WAV_SINK_RATE);
    assert(opts.wav_out_raw != NULL);
    opts.analog_only = 0;

    for (int n = 0; n < (2 * RESET_WAV_BLOCK) + pending; n++) {
        (void)getSymbol(&opts, &state, 0);
    }
    assert(dsd_state_ext_get(&state, DSD_STATE_EXT_DSP_ANALOG_RX) == NULL);
    assert(state.analog_sample_counter == pending);
    assert(state.analog_rx.tone_state == DSD_ANALOG_TONE_STATE_INACTIVE);

    /* A retune, or none, then the switch to the analog monitor. */
    if (reset_first == MID_BLOCK_START_AFTER_RESET) {
        dsd_analog_rx_reset(&state);
        assert(state.analog_sample_counter == pending);
    }
    opts.analog_only = 1;
    for (int n = 0; n < RESET_WAV_BLOCK; n++) {
        (void)getSymbol(&opts, &state, 0);
        assert(state.analog_rx.ctcss_tenths_hz != 1000);
    }
    assert(exitflag == 0 && state.analog_sample_counter == pending);
    assert(state.analog_rx.carrier_open == 1);
    assert(state.analog_rx.tone_state == DSD_ANALOG_TONE_STATE_ACQUIRING);
    assert(state.analog_rx.tone_kind == DSD_ANALOG_TONE_KIND_NONE && state.analog_rx.ctcss_tenths_hz == 0);

    sf_close(opts.wav_out_raw);
    opts.wav_out_raw = NULL;
    assert(raw_wav_holds_reset_input(raw_path, 3 * RESET_WAV_BLOCK));
    (void)remove(raw_path);
    close_monitor_wav(&opts, &state, wav_path);
}

static void
test_rx_tone_detection_starting_mid_block_skips_older_samples(void) {
    static const int pendings[] = {RESET_WAV_PENDING, RESET_WAV_PENDING_MAX};
    for (size_t i = 0; i < sizeof(pendings) / sizeof(pendings[0]); i++) {
        run_detection_starting_mid_block(pendings[i], MID_BLOCK_START_AFTER_RESET);
        run_detection_starting_mid_block(pendings[i], MID_BLOCK_START_UNANNOUNCED);
    }
}

/* The pacing test's 2500 Hz WAV: digital silence (no carrier), then 800 ms of a 100 Hz tone
   starting half-way through the first 960-sample block, then digital silence again, starting
   part-way through another block. */
enum {
    PACE_WAV_RATE = 2500,
    PACE_LEAD = 480,
    PACE_TONE = 2000,
    PACE_TONE_END = PACE_LEAD + PACE_TONE,
    PACE_TOTAL = PACE_TONE_END + 1500,
};

static int
pace_ms_to_samples(int ms) {
    return (ms * PACE_WAV_RATE) / 1000;
}

/*
 * The publication keeps pace with the input however long the monitor block is. On PCM input
 * the symbol path assembles 960-sample blocks whatever the rate, and at 2500 Hz one is 384 ms:
 * read only at block ends, a tone that starts mid-block and locks inside the next one is shown
 * a block late (576 ms after its start here), and a carrier that drops mid-block is forgotten a
 * block or two late (544 ms here). Driven through getSymbol(), sample by sample: the tone must
 * lock within the 400 ms p95 target of its start, and the carrier drop must be forgotten within
 * the hangover and two reads of the tap -- the read the carrier drops in still counts as
 * carrier, and the hangover runs out part-way through the read that ends it.
 */
static void
test_rx_tone_keeps_pace_with_a_long_pcm_block(void) {
    static short samples[PACE_TOTAL];
    for (int n = 0; n < PACE_TOTAL; n++) {
        samples[n] = (n >= PACE_LEAD && n < PACE_TONE_END) ? tone_100_sample(n - PACE_LEAD, PACE_WAV_RATE) : 0;
    }
    char wav_path[DSD_TEST_PATH_MAX];
    assert(write_mono_wav(wav_path, sizeof(wav_path), "dsdneo_rx_tone_pace", PACE_WAV_RATE, samples, PACE_TOTAL) == 0);
    static dsd_opts opts;
    static dsd_state state;
    open_monitor_wav(&opts, &state, wav_path, PACE_WAV_RATE);

    int locked_at = -1;
    int forgotten_at = -1;
    for (int n = 1; n <= PACE_TOTAL; n++) {
        (void)getSymbol(&opts, &state, 0);
        assert(exitflag == 0);
        assert(state.analog_rx.ctcss_tenths_hz == 0 || state.analog_rx.ctcss_tenths_hz == 1000);
        if (locked_at < 0 && rx_tone_locked_on_100(&state)) {
            locked_at = n;
        }
        if (forgotten_at < 0 && n > PACE_TONE_END && state.analog_rx.carrier_open == 0
            && state.analog_rx.tone_state == DSD_ANALOG_TONE_STATE_IDLE) {
            forgotten_at = n;
        }
    }
    assert(locked_at > PACE_LEAD && locked_at < PACE_TONE_END);
    assert(locked_at - PACE_LEAD <= pace_ms_to_samples(DSD_ANALOG_CTCSS_LOCK_P95_MS));
    assert(forgotten_at > PACE_TONE_END);
    assert(forgotten_at - PACE_TONE_END
           <= pace_ms_to_samples(DSD_ANALOG_CARRIER_HANGOVER_MS + (2 * DSD_ANALOG_RX_TAP_READ_MS)));
    close_monitor_wav(&opts, &state, wav_path);
}

/*
 * An input rate the sub-audible front end cannot use (here a 384 kHz WAV): the tap publishes
 * UNAVAILABLE, so the frontends leave the row out instead of reading "no carrier" over a
 * strong carrier, which the tap still keeps for the scanners (issue #526). A reset reads
 * INACTIVE only until the next block, and the tap does not reset itself block after block --
 * nor once detection is switched off, when it reads INACTIVE once and then stays put.
 */
static void
test_rx_tone_unusable_rate_is_unavailable(void) {
    static dsd_opts opts;
    static dsd_state state;
    install_fake_rtl_hooks(0);
    init_analog_monitor_fixture(&opts, &state);
    opts.wav_sample_rate = 384000;
    feed_tone_blocks(&opts, &state, 3);
    assert(state.analog_rx.tone_state == DSD_ANALOG_TONE_STATE_UNAVAILABLE);
    assert(state.analog_rx.carrier_open == 1 && state.analog_rx.ctcss_tenths_hz == 0);
    uint32_t generation = state.analog_rx.generation;
    feed_tone_blocks(&opts, &state, 3);
    assert(state.analog_rx.generation == generation);

    dsd_analog_rx_reset(&state);
    assert(state.analog_rx.tone_state == DSD_ANALOG_TONE_STATE_INACTIVE);
    assert(state.analog_rx.generation != generation);
    generation = state.analog_rx.generation;
    feed_tone_blocks(&opts, &state, 1);
    assert(state.analog_rx.tone_state == DSD_ANALOG_TONE_STATE_UNAVAILABLE);
    assert(state.analog_rx.generation == generation);

    opts.analog_only = 0;
    feed_tone_blocks(&opts, &state, 1);
    assert(state.analog_rx.tone_state == DSD_ANALOG_TONE_STATE_INACTIVE);
    generation = state.analog_rx.generation;
    feed_tone_blocks(&opts, &state, 3);
    assert(state.analog_rx.tone_state == DSD_ANALOG_TONE_STATE_INACTIVE);
    assert(state.analog_rx.generation == generation);

    /* Back on at a usable rate, detection runs again. */
    opts.analog_only = 1;
    opts.wav_sample_rate = 48000;
    feed_tone_blocks(&opts, &state, 30);
    assert(rx_tone_locked_on_100(&state));
    dsd_state_ext_free_all(&state);
}

/* What the log tap has counted: the unusable-rate warning, and the received-tone lines the tap
   logs when its verdict changes. */
static int g_unusable_rate_warnings = 0;
/* "Analog output: " errors (issue #633). */
static int g_analog_output_errors_seen = 0;
static int g_rx_tone_lines = 0;
static int g_rx_tone_100_lines = 0;
static int g_rx_tone_none_lines = 0;
static int g_rx_tone_d023n_lines = 0;
static int g_rx_tone_d047n_lines = 0;
/* And the tone policy's verdict lines (issue #527). */
static int g_tone_filter_lines = 0;
static int g_tone_filter_allowed_100_lines = 0;
static int g_tone_filter_rejected_no_tone_lines = 0;
static int g_tone_filter_rejected_100_lines = 0;
static int g_tone_filter_allowed_no_tone_lines = 0;
static int g_tone_filter_pending_lost_lines = 0;

static void
count_rx_tone_log_lines(dsd_neo_log_level_t level, const char* text, void* ctx) {
    (void)ctx;
    if (!text) {
        return;
    }
    if (level == LOG_LEVEL_WARN && strstr(text, "Received tone detection inactive") != NULL) {
        g_unusable_rate_warnings++;
    }
    if (level == LOG_LEVEL_ERROR && strncmp(text, "Analog output: ", strlen("Analog output: ")) == 0) {
        g_analog_output_errors_seen++;
    }
    if (level == LOG_LEVEL_INFO && strncmp(text, "Received tone: ", strlen("Received tone: ")) == 0) {
        g_rx_tone_lines++;
        g_rx_tone_100_lines += strcmp(text, "Received tone: CTCSS 100.0 Hz\n") == 0 ? 1 : 0;
        g_rx_tone_none_lines += strcmp(text, "Received tone: none\n") == 0 ? 1 : 0;
        g_rx_tone_d023n_lines += strcmp(text, "Received tone: DCS D023N / D047I\n") == 0 ? 1 : 0;
        g_rx_tone_d047n_lines += strcmp(text, "Received tone: DCS D047N / D023I\n") == 0 ? 1 : 0;
    }
    if (level == LOG_LEVEL_INFO && strncmp(text, "Tone filter: ", strlen("Tone filter: ")) == 0) {
        g_tone_filter_lines++;
        g_tone_filter_allowed_100_lines += strcmp(text, "Tone filter: allowed (CTCSS 100.0 Hz)\n") == 0 ? 1 : 0;
        g_tone_filter_rejected_no_tone_lines += strcmp(text, "Tone filter: rejected (no tone)\n") == 0 ? 1 : 0;
        g_tone_filter_rejected_100_lines += strcmp(text, "Tone filter: rejected (CTCSS 100.0 Hz)\n") == 0 ? 1 : 0;
        g_tone_filter_allowed_no_tone_lines += strcmp(text, "Tone filter: allowed (no tone)\n") == 0 ? 1 : 0;
        g_tone_filter_pending_lost_lines += strcmp(text, "Tone filter: pending (tone lost)\n") == 0 ? 1 : 0;
    }
}

/*
 * The "detection inactive" warning is said once for each stretch of input at a rate the front
 * end cannot use. More blocks, and a reset at the same rate (a retune, a scan step, another
 * file at that rate), do not repeat it; a stretch at a usable rate ends it, so going back to
 * the unusable rate -- a 384 kHz WAV, a 48 kHz one, then 384 kHz again -- says it again, as
 * does moving straight to a different unusable rate.
 */
static void
test_rx_tone_unusable_rate_warns_once_per_stretch(void) {
    static dsd_opts opts;
    static dsd_state state;
    install_fake_rtl_hooks(0);
    init_analog_monitor_fixture(&opts, &state);
    g_unusable_rate_warnings = 0;

    opts.wav_sample_rate = 384000;
    feed_tone_blocks(&opts, &state, 3);
    assert(g_unusable_rate_warnings == 1);
    feed_tone_blocks(&opts, &state, 3);
    dsd_analog_rx_reset(&state);
    feed_tone_blocks(&opts, &state, 3);
    assert(state.analog_rx.tone_state == DSD_ANALOG_TONE_STATE_UNAVAILABLE);
    assert(g_unusable_rate_warnings == 1);

    dsd_analog_rx_reset(&state);
    opts.wav_sample_rate = 48000;
    feed_tone_blocks(&opts, &state, 30);
    assert(rx_tone_locked_on_100(&state));
    assert(g_unusable_rate_warnings == 1);

    dsd_analog_rx_reset(&state);
    opts.wav_sample_rate = 384000;
    feed_tone_blocks(&opts, &state, 3);
    assert(state.analog_rx.tone_state == DSD_ANALOG_TONE_STATE_UNAVAILABLE);
    assert(g_unusable_rate_warnings == 2);

    opts.wav_sample_rate = 2000;
    feed_tone_blocks(&opts, &state, 3);
    assert(state.analog_rx.tone_state == DSD_ANALOG_TONE_STATE_UNAVAILABLE);
    assert(g_unusable_rate_warnings == 3);
    dsd_state_ext_free_all(&state);
}

/*
 * A change between two input rates the front end can use (a 48 kHz WAV reopened at 44.1 kHz):
 * the first read at the new rate drops the lock and moves the generation. Nothing says where in
 * that read the rate changed, so its samples are dropped, not heard, and the carrier is
 * evaluated afresh from the next block on. The tone then locks again at the new rate on its own
 * evidence. Like every other reset, it starts a new reception, so the log reports the tone
 * again even though it is the same one.
 */
static void
test_rx_tone_usable_rate_change_drops_lock(void) {
    static dsd_opts opts;
    static dsd_state state;
    install_fake_rtl_hooks(0);
    init_analog_monitor_fixture(&opts, &state);
    g_rx_tone_lines = 0;
    g_rx_tone_100_lines = 0;
    feed_tone_blocks(&opts, &state, 30);
    assert(rx_tone_locked_on_100(&state));
    assert(g_rx_tone_100_lines == 1 && g_rx_tone_lines == 1);
    const uint32_t generation = state.analog_rx.generation;

    opts.wav_sample_rate = 44100;
    g_tone_fs = 44100.0;
    feed_tone_blocks(&opts, &state, 1);
    assert(state.analog_rx.tone_state == DSD_ANALOG_TONE_STATE_IDLE && state.analog_rx.carrier_open == 0);
    assert(state.analog_rx.ctcss_tenths_hz == 0 && state.analog_rx.tone_kind == DSD_ANALOG_TONE_KIND_NONE);
    assert(state.analog_rx.generation != generation);
    const uint32_t dropped_generation = state.analog_rx.generation;
    feed_tone_blocks(&opts, &state, 1);
    assert(state.analog_rx.tone_state == DSD_ANALOG_TONE_STATE_ACQUIRING && state.analog_rx.carrier_open == 1);
    assert(state.analog_rx.ctcss_tenths_hz == 0 && state.analog_rx.tone_kind == DSD_ANALOG_TONE_KIND_NONE);
    assert(state.analog_rx.generation == dropped_generation);
    assert(g_rx_tone_lines == 1);
    feed_tone_blocks(&opts, &state, 30);
    assert(rx_tone_locked_on_100(&state));
    assert(g_rx_tone_100_lines == 2 && g_rx_tone_lines == 2);
    g_tone_fs = 48000.0;
    dsd_state_ext_free_all(&state);
}

/*
 * A drop in input rate part-way through a stream, driven sample by sample through the unsynced
 * analog path: the tap reads at the new rate's pace from its first read there. A 100 Hz tone
 * locks at 48 kHz; the input then moves to 2500 Hz, where one 960-sample monitor block lasts
 * 384 ms, and carries 131.8 Hz. Read at the old rate's quota (960 samples), the first read at
 * the new rate waits for the whole block, and the old reception stays on screen for 384 ms.
 * The reception at the old rate must end within one 20 ms read at the new one, well inside the
 * block, and its tone must not come back.
 */
static void
test_rx_tone_rate_drop_mid_stream_keeps_pace(void) {
    static dsd_opts opts;
    static dsd_state state;
    install_fake_rtl_hooks(0);
    init_analog_monitor_fixture(&opts, &state);
    feed_tone_blocks(&opts, &state, 30);
    assert(rx_tone_locked_on_100(&state));
    assert(state.analog_sample_counter == 0);
    const uint32_t generation = state.analog_rx.generation;

    opts.wav_sample_rate = PACE_WAV_RATE;
    int ended_at = -1;
    for (int n = 0; n < RESET_WAV_BLOCK - 1; n++) {
        const double v = 3000.0 * cos(2.0 * M_PI * 131.8 * (double)n / (double)PACE_WAV_RATE);
        dsd_symbol_test_push_unsynced_analog_sample(&opts, &state, (float)v);
        if (ended_at < 0 && state.analog_rx.generation != generation) {
            ended_at = n + 1;
        }
        if (ended_at >= 0) {
            assert(state.analog_rx.ctcss_tenths_hz != 1000);
        }
    }
    assert(state.analog_sample_counter == RESET_WAV_BLOCK - 1);
    assert(ended_at > 0 && ended_at <= pace_ms_to_samples(DSD_ANALOG_RX_TAP_READ_MS));
    assert(state.analog_rx.carrier_open == 1);
    dsd_state_ext_free_all(&state);
}

/*
 * An input switch while the monitor block is part-full: the samples before it are the old input's, which the switch
 * dropped with its warning's cooldown (dsd_input_level_forget()). Here the old input clips, rail to rail, for 500
 * samples, and the new one carries a clean -21 dBFS tone for the rest of the block. The block that straddles the
 * switch publishes no level, so no clipping warning prints for the new input, nor does the first block to begin after
 * it (where a reconnect's resampler tail would land); the block after that, all of it the new input's, publishes its
 * level, which is fine.
 */
static void
test_input_switch_block_publishes_no_old_level(void) {
    static dsd_opts opts;
    static dsd_state state;
    install_fake_rtl_hooks(0);
    init_analog_monitor_fixture(&opts, &state);
    opts.input_warn_db = -40.0;
    for (int n = 0; n < 500; n++) {
        dsd_symbol_test_push_unsynced_analog_sample(&opts, &state, (n / 34) % 2 == 0 ? 32767.0f : -32768.0f);
    }
    assert(state.analog_sample_counter == 500);
    dsd_opts_reset_pcm_input_state(&opts);
    dsd_input_level_forget(&state);
    for (int n = 0; n < RESET_WAV_BLOCK - 500; n++) {
        const double v = 3000.0 * cos(2.0 * M_PI * 700.0 * (double)n / 48000.0);
        dsd_symbol_test_push_unsynced_analog_sample(&opts, &state, (float)v);
    }
    assert(state.analog_sample_counter == 0);
    assert(state.input_level.status != DSD_INPUT_LEVEL_CLIPPING && state.input_level.sample_count == 0U);
    assert(state.input_level_last_toast_time == 0);
    for (int b = 0; b < 2; b++) {
        for (int n = 0; n < RESET_WAV_BLOCK; n++) {
            const double v = 3000.0 * cos(2.0 * M_PI * 700.0 * (double)(n + (b + 1) * RESET_WAV_BLOCK - 500) / 48000.0);
            dsd_symbol_test_push_unsynced_analog_sample(&opts, &state, (float)v);
        }
        assert(b == 1 || state.input_level.sample_count == 0U);
    }
    assert(state.input_level.status == DSD_INPUT_LEVEL_OK && state.input_level.source == DSD_INPUT_LEVEL_SOURCE_PCM);
    assert(state.input_level.sample_count == (uint64_t)RESET_WAV_BLOCK && state.input_level_last_toast_time == 0);
    dsd_state_ext_free_all(&state);
}

/*
 * A block whose level is withheld after a stream change still sets the PCM level squelch's power, which judges that
 * block: a switch at a block boundary from a quiet input (-63 dBFS) to a loud one (-13 dBFS) under a -40 dB level
 * squelch opens the squelch on the new input's first block, which publishes no level.
 */
static void
test_input_switch_block_keeps_the_squelch_power(void) {
    static dsd_opts opts;
    static dsd_state state;
    install_fake_rtl_hooks(0);
    init_analog_monitor_fixture(&opts, &state);
    opts.rtl_squelch_level = 1.0e-4; /* -40 dB */
    for (int n = 0; n < 2 * RESET_WAV_BLOCK; n++) {
        const double v = 30.0 * cos(2.0 * M_PI * 700.0 * (double)n / 48000.0);
        dsd_symbol_test_push_unsynced_analog_sample(&opts, &state, (float)v);
    }
    assert(state.analog_sample_counter == 0);
    assert(opts.rtl_pwr < opts.rtl_squelch_level && state.input_level.sample_count != 0U);
    dsd_opts_reset_pcm_input_state(&opts);
    dsd_input_level_forget(&state);
    for (int n = 0; n < RESET_WAV_BLOCK; n++) {
        const double v = 10000.0 * cos(2.0 * M_PI * 700.0 * (double)n / 48000.0);
        dsd_symbol_test_push_unsynced_analog_sample(&opts, &state, (float)v);
    }
    assert(state.analog_sample_counter == 0 && state.input_level.sample_count == 0U);
    assert(opts.rtl_pwr > opts.rtl_squelch_level);
    assert(fabs(10.0 * log10(opts.rtl_pwr) - (20.0 * log10(10000.0 / (sqrt(2.0) * 32768.0)))) < 0.5);
    dsd_state_ext_free_all(&state);
}

/*
 * The run's first monitor block is no stream change, though opening the input moved the PCM stream generation: a
 * fresh run whose first 960 samples clip warns CLIP from that block.
 */
static void
test_first_block_of_a_run_publishes_its_level(void) {
    static dsd_opts opts;
    static dsd_state state;
    install_fake_rtl_hooks(0);
    init_analog_monitor_fixture(&opts, &state);
    dsd_opts_reset_pcm_input_state(&opts); /* as openAudioInDevice() does at the run's start */
    assert(opts.pcm_input_generation != 0U);
    for (int n = 0; n < RESET_WAV_BLOCK; n++) {
        dsd_symbol_test_push_unsynced_analog_sample(&opts, &state, (n / 34) % 2 == 0 ? 32767.0f : -32768.0f);
    }
    assert(state.analog_sample_counter == 0);
    assert(state.input_level.status == DSD_INPUT_LEVEL_CLIPPING
           && state.input_level.source == DSD_INPUT_LEVEL_SOURCE_PCM);
    assert(state.input_level_last_toast_time != 0 && state.input_level_last_toast_status == DSD_INPUT_LEVEL_CLIPPING);
    dsd_state_ext_free_all(&state);
}

/*
 * A drop in input rate while the monitor block is part-full: the samples the tap has not read
 * yet arrived at the old rate, and read at the new one they are another signal. A 1920 Hz tone
 * at 48 kHz fills all but two samples of a block -- a carrier with no sub-audible tone, as the
 * tap hears it -- and the input then moves to 2500 Hz, where those 958 samples, taken as 384 ms
 * of input, are a 100 Hz tone. The first read at the new rate must drop them rather than lock
 * 100.0 Hz from them: it ends the reception at the old rate with no tone, and the reception at
 * the new rate starts with the samples after it, where a real 131.8 Hz tone then locks.
 */
static void
test_rx_tone_rate_change_drops_the_unread_samples(void) {
    static dsd_opts opts;
    static dsd_state state;
    install_fake_rtl_hooks(0);
    init_analog_monitor_fixture(&opts, &state);
    for (int n = 0; n < 50 * RESET_WAV_BLOCK + RESET_WAV_PENDING; n++) {
        const double v = 3000.0 * cos(2.0 * M_PI * 1920.0 * (double)n / 48000.0);
        dsd_symbol_test_push_unsynced_analog_sample(&opts, &state, (float)v);
    }
    assert(state.analog_sample_counter == RESET_WAV_PENDING);
    assert(state.analog_rx.tone_state == DSD_ANALOG_TONE_STATE_NONE && state.analog_rx.carrier_open == 1);
    const uint32_t generation = state.analog_rx.generation;

    opts.wav_sample_rate = PACE_WAV_RATE;
    dsd_symbol_test_push_unsynced_analog_sample(&opts, &state, 0.0f);
    assert(state.analog_rx.generation != generation);
    assert(state.analog_rx.tone_state == DSD_ANALOG_TONE_STATE_IDLE && state.analog_rx.carrier_open == 0);
    assert(state.analog_rx.ctcss_tenths_hz == 0 && state.analog_rx.tone_kind == DSD_ANALOG_TONE_KIND_NONE);

    int locked_at = -1;
    for (int n = 0; n < PACE_WAV_RATE; n++) {
        const double v = 3000.0 * cos(2.0 * M_PI * 131.8 * (double)n / (double)PACE_WAV_RATE);
        dsd_symbol_test_push_unsynced_analog_sample(&opts, &state, (float)v);
        assert(state.analog_rx.ctcss_tenths_hz != 1000);
        if (locked_at < 0 && state.analog_rx.tone_state == DSD_ANALOG_TONE_STATE_LOCKED) {
            locked_at = n + 1;
        }
    }
    assert(locked_at > 0);
    assert(state.analog_rx.tone_state == DSD_ANALOG_TONE_STATE_LOCKED);
    assert(state.analog_rx.tone_kind == DSD_ANALOG_TONE_KIND_CTCSS && state.analog_rx.ctcss_tenths_hz == 1318);
    dsd_state_ext_free_all(&state);
}

/* Feed @p blocks 20 ms blocks of a tone at @p hz, or of digital silence (a closed squelch) for 0. */
static void
feed_blocks_at(dsd_opts* opts, dsd_state* state, int blocks, double hz) {
    float block[960];
    for (int b = 0; b < blocks; b++) {
        if (hz > 0.0) {
            fill_tone_block(block, 960U, hz, 3000.0);
        } else {
            DSD_MEMSET(block, 0, sizeof(block));
        }
        assert(dsd_symbol_test_finalize_unsynced_analog_block(opts, state, block, 960U) == 960U);
    }
}

/*
 * The received-tone log line is said when the verdict changes, never block by block: once when
 * a tone locks, however long it is held and through a fade shorter than the hangover; once for
 * "none" when the tone stops under a live carrier, however long the carrier stays; and nothing
 * while a verdict is still being reached or the carrier is down. A new reception -- after the
 * carrier hangover or a reset -- reports its tone afresh, even the same tone.
 */
static void
test_rx_tone_logs_on_change_only(void) {
    static dsd_opts opts;
    static dsd_state state;
    install_fake_rtl_hooks(0);
    init_analog_monitor_fixture(&opts, &state);
    g_rx_tone_lines = 0;
    g_rx_tone_100_lines = 0;
    g_rx_tone_none_lines = 0;

    /* 600 ms to lock, then 2 s more of the same tone, a 100 ms fade and 1 s more: one line. */
    feed_blocks_at(&opts, &state, 30, 100.0);
    assert(rx_tone_locked_on_100(&state));
    assert(g_rx_tone_100_lines == 1 && g_rx_tone_lines == 1);
    feed_blocks_at(&opts, &state, 100, 100.0);
    feed_blocks_at(&opts, &state, 5, 0.0);
    feed_blocks_at(&opts, &state, 50, 100.0);
    assert(rx_tone_locked_on_100(&state));
    assert(g_rx_tone_100_lines == 1 && g_rx_tone_lines == 1);

    /* The carrier drops for longer than the hangover, silently; the same tone on the next
       reception is reported again. */
    feed_blocks_at(&opts, &state, 15, 0.0);
    assert(state.analog_rx.tone_state == DSD_ANALOG_TONE_STATE_IDLE && state.analog_rx.carrier_open == 0);
    assert(g_rx_tone_lines == 1);
    feed_blocks_at(&opts, &state, 30, 100.0);
    assert(rx_tone_locked_on_100(&state));
    assert(g_rx_tone_100_lines == 2 && g_rx_tone_lines == 2);

    /* A reset (a retune, a scan step) starts a new reception too. */
    dsd_analog_rx_reset(&state);
    assert(g_rx_tone_lines == 2);
    feed_blocks_at(&opts, &state, 30, 100.0);
    assert(rx_tone_locked_on_100(&state));
    assert(g_rx_tone_100_lines == 3 && g_rx_tone_lines == 3);

    /* The tone gives way to 161.0 Hz, on no table, under the same carrier: 2 s of it say
       "none" once. */
    feed_blocks_at(&opts, &state, 100, 161.0);
    assert(state.analog_rx.tone_state == DSD_ANALOG_TONE_STATE_NONE && state.analog_rx.carrier_open == 1);
    assert(g_rx_tone_none_lines == 1 && g_rx_tone_100_lines == 3 && g_rx_tone_lines == 4);
    dsd_state_ext_free_all(&state);
}

/* DCS signalling, as a transmitter sends it: one word repeated at 134.4 bit/s, bit 0 first, a
   one as positive deviation (the inverted polarity sends the complement). */
static double g_dcs_bit_phase = 0.0;

static void
feed_dcs_blocks(dsd_opts* opts, dsd_state* state, int blocks, uint32_t word) {
    float block[960];
    for (int b = 0; b < blocks; b++) {
        for (unsigned int i = 0; i < 960U; i++) {
            const int bit = (int)g_dcs_bit_phase;
            block[i] = ((word >> bit) & 1U) ? 3000.0f : -3000.0f;
            g_dcs_bit_phase += 134.4 / 48000.0;
            if (g_dcs_bit_phase >= 23.0) {
                g_dcs_bit_phase -= 23.0;
            }
        }
        assert(dsd_symbol_test_finalize_unsynced_analog_block(opts, state, block, 960U) == 960U);
    }
}

static int
rx_code_locked(const dsd_state* state, int code) {
    return state->analog_rx.tone_state == DSD_ANALOG_TONE_STATE_LOCKED
           && state->analog_rx.tone_kind == DSD_ANALOG_TONE_KIND_DCS && state->analog_rx.dcs_code == code
           && state->analog_rx.dcs_inverted == 0 && state->analog_rx.ctcss_tenths_hz == 0;
}

static int
rx_code_cleared(const dsd_state* state) {
    return state->analog_rx.tone_state != DSD_ANALOG_TONE_STATE_LOCKED
           && state->analog_rx.tone_kind == DSD_ANALOG_TONE_KIND_NONE && state->analog_rx.dcs_code == 0
           && state->analog_rx.dcs_inverted == 0;
}

/*
 * After a boundary the detector reads the code from scratch: twice in a row, 46 bits (342 ms),
 * before it can lock. Feeds 15 blocks of 20 ms of @p word, fewer than that, and checks after
 * each that nothing is locked and nothing was logged, as a detector that kept its lock across
 * the boundary would at once.
 */
static void
feed_dcs_blocks_before_a_fresh_lock(dsd_opts* opts, dsd_state* state, uint32_t word) {
    const int lines = g_rx_tone_lines;
    for (int b = 0; b < 15; b++) {
        feed_dcs_blocks(opts, state, 1, word);
        assert(rx_code_cleared(state));
        assert(g_rx_tone_lines == lines);
    }
}

/*
 * DCS through the real tap (issue #523): D023N locks, is published as code 023 in normal
 * polarity and logged once as "Received tone: DCS D023N / D047I", both spellings of its signal;
 * the inverted word is published as its normal alias, D047N, and logged as "DCS D047N / D023I".
 * Every boundary that clears a tone clears a code the same way: a retune the RTL stream or the
 * tuning hooks report, and an announced reset. The detector keeps nothing of the lock: the same
 * code running on through the boundary is not shown, nor logged, until it has been read twice
 * from scratch, then logged once more for the new reception; after the announced reset the
 * inverted word locks as D047N and D023N never shows again.
 */
static void
test_rx_tone_dcs_through_the_tap(void) {
    static dsd_opts opts;
    static dsd_state state;
    const uint32_t d023n = dsd_dcs_word(0023, 0);
    install_fake_rtl_hooks(0);
    init_analog_monitor_fixture(&opts, &state);
    g_rx_tone_lines = 0;
    g_rx_tone_d023n_lines = 0;
    g_rx_tone_d047n_lines = 0;
    g_dcs_bit_phase = 0.0;

    /* 1.2 s to lock, then 2 s more: one line. */
    feed_dcs_blocks(&opts, &state, 60, d023n);
    assert(rx_code_locked(&state, 0023));
    assert(state.analog_rx.gate == DSD_ANALOG_TONE_GATE_OFF);
    feed_dcs_blocks(&opts, &state, 100, d023n);
    assert(rx_code_locked(&state, 0023));
    assert(g_rx_tone_d023n_lines == 1 && g_rx_tone_lines == 1);

    /* PCM under rigctl: the trunk-tuning generation moves, and the code is gone at once. */
    uint32_t generation = state.analog_rx.generation;
    dsd_trunk_tuning_generation_advance();
    feed_dcs_blocks(&opts, &state, 1, d023n);
    assert(rx_code_cleared(&state) && state.analog_rx.generation != generation);
    feed_dcs_blocks_before_a_fresh_lock(&opts, &state, d023n);
    feed_dcs_blocks(&opts, &state, 60, d023n);
    assert(rx_code_locked(&state, 0023));
    assert(g_rx_tone_d023n_lines == 2 && g_rx_tone_lines == 2);

    /* RTL: a manual or UDP-driven retune is a new stream generation. */
    install_fake_rtl_hooks(1);
    opts.audio_in_type = AUDIO_IN_RTL;
    feed_dcs_blocks(&opts, &state, 60, d023n);
    assert(rx_code_locked(&state, 0023));
    generation = state.analog_rx.generation;
    const int lines_before_retune = g_rx_tone_d023n_lines;
    g_fake_rtl_generation++;
    feed_dcs_blocks(&opts, &state, 1, d023n);
    assert(rx_code_cleared(&state) && state.analog_rx.generation != generation);
    feed_dcs_blocks_before_a_fresh_lock(&opts, &state, d023n);
    feed_dcs_blocks(&opts, &state, 60, d023n);
    assert(rx_code_locked(&state, 0023));
    assert(g_rx_tone_d023n_lines == lines_before_retune + 1);
    install_fake_rtl_hooks(0);
    opts.audio_in_type = AUDIO_IN_WAV;

    /* An announced reset (scan row, target, mode change, stop). */
    generation = state.analog_rx.generation;
    dsd_analog_rx_reset(&state);
    assert(state.analog_rx.tone_state == DSD_ANALOG_TONE_STATE_INACTIVE);
    assert(rx_code_cleared(&state) && state.analog_rx.carrier_open == 0);
    assert(state.analog_rx.generation != generation);

    /* The inverted word is D047N's signal, and D023N is never shown or logged again. */
    const int d023n_lines = g_rx_tone_d023n_lines;
    feed_dcs_blocks_before_a_fresh_lock(&opts, &state, dsd_dcs_word(0023, 1));
    for (int b = 0; b < 60; b++) {
        feed_dcs_blocks(&opts, &state, 1, dsd_dcs_word(0023, 1));
        assert(!rx_code_locked(&state, 0023));
    }
    assert(rx_code_locked(&state, 0047));
    assert(g_rx_tone_d047n_lines == 1 && g_rx_tone_d023n_lines == d023n_lines);
    dsd_state_ext_free_all(&state);
}

/*
 * DCS is FM signalling, like CTCSS, so the DCS detector runs on the FM monitor only (issues #523, #524). The same D023N
 * monitor audio that locks on the FM monitor publishes no code on the AM monitor, only its carrier, and logs nothing.
 * A live switch to AM forgets the FM lock at the next block without a "Received tone:" line, and the switch back reads
 * the code from scratch, twice in a row, before it shows and logs it again.
 */
static void
test_rx_tone_dcs_is_fm_only(void) {
    static dsd_opts opts;
    static dsd_state state;
    const uint32_t d023n = dsd_dcs_word(0023, 0);
    install_fake_rtl_hooks(1);
    init_analog_monitor_fixture(&opts, &state);
    opts.audio_in_type = AUDIO_IN_RTL;
    g_rx_tone_lines = 0;
    g_rx_tone_d023n_lines = 0;
    g_dcs_bit_phase = 0.0;

    set_monitor_kind(&opts, DSD_ANALOG_DEMOD_AM);
    feed_dcs_blocks(&opts, &state, 60, d023n);
    assert(rx_tone_publishes_no_tone(&state) && state.analog_rx.carrier_open == 1);
    assert(g_rx_tone_lines == 0);

    set_monitor_kind(&opts, DSD_ANALOG_DEMOD_FM);
    feed_dcs_blocks(&opts, &state, 60, d023n);
    assert(rx_code_locked(&state, 0023));
    assert(g_rx_tone_d023n_lines == 1 && g_rx_tone_lines == 1);

    /* The block that sees the switch (a new published profile) starts a new reception; the next ones keep the AM
       carrier and still no code. */
    set_monitor_kind(&opts, DSD_ANALOG_DEMOD_AM);
    feed_dcs_blocks(&opts, &state, 1, d023n);
    assert(rx_tone_publishes_nothing(&state));
    feed_dcs_blocks(&opts, &state, 60, d023n);
    assert(rx_tone_publishes_no_tone(&state) && state.analog_rx.carrier_open == 1);
    assert(g_rx_tone_lines == 1);

    set_monitor_kind(&opts, DSD_ANALOG_DEMOD_FM);
    feed_dcs_blocks_before_a_fresh_lock(&opts, &state, d023n);
    feed_dcs_blocks(&opts, &state, 60, d023n);
    assert(rx_code_locked(&state, 0023));
    assert(g_rx_tone_d023n_lines == 2 && g_rx_tone_lines == 2);

    install_fake_rtl_hooks(0);
    dsd_state_ext_free_all(&state);
}

static uint64_t g_fake_now_ms = 0U;

static uint64_t
fake_now_ms(void) {
    return g_fake_now_ms;
}

/* The decoder waiting @p ms in the input read for audio still to arrive (dsd_analog_rx_input_wait_begin()). */
static void
wait_for_input(const dsd_state* state, uint64_t ms) {
    dsd_analog_rx_input_wait_begin(state);
    g_fake_now_ms += ms;
    dsd_analog_rx_input_wait_end(state);
}

/* Blocks as a live stream delivers them: the decoder waits in the input read for each block's 20 ms. */
static void
feed_stream_block(dsd_opts* opts, dsd_state* state, double hz) {
    float block[960];
    wait_for_input(state, 20U);
    fill_tone_block(block, 960U, hz, 3000.0);
    assert(dsd_symbol_test_finalize_unsynced_analog_block(opts, state, block, 960U) == 960U);
}

/*
 * A live stream whose producer squelches by sending nothing (rtl_fm without -E pad, a UDP
 * sender that stops): no block arrives while it is quiet, so the sample-time hangover never
 * runs. The tap stamps each block with a deadline the frontends age the row against, and the
 * first block after a pause past it starts a new reception -- here another channel's, on
 * 131.8 Hz, which must never be shown as the 100.0 Hz the last one carried. That first block
 * spans the pause (its first samples may have arrived before it), so it is dropped, and the new
 * reception starts with the block after it. File input keeps no deadline: it delivers
 * continuously, and a slow reader is not a quiet channel.
 */
static void
test_rx_tone_paused_stream_starts_a_new_reception(void) {
    static dsd_opts opts;
    static dsd_state state;
    install_fake_rtl_hooks(0);
    init_analog_monitor_fixture(&opts, &state);
    opts.audio_in_type = AUDIO_IN_UDP;
    dsd_analog_rx_test_set_clock(fake_now_ms);
    g_fake_now_ms = 100000U;

    for (int b = 0; b < 30; b++) {
        feed_stream_block(&opts, &state, 100.0);
    }
    assert(rx_tone_locked_on_100(&state));
    /* A 20 ms block allows its duration plus the 200 ms hangover, floored at the minimum. */
    assert(state.analog_rx.stale_after_ms == g_fake_now_ms + (uint64_t)DSD_ANALOG_STREAM_PAUSE_MIN_MS);

    /* A gap inside the allowance -- squelch flicker, a scheduling delay -- changes nothing. */
    uint32_t generation = state.analog_rx.generation;
    g_fake_now_ms += (uint64_t)DSD_ANALOG_STREAM_PAUSE_MIN_MS - 40U;
    feed_stream_block(&opts, &state, 100.0);
    assert(rx_tone_locked_on_100(&state) && state.analog_rx.generation == generation);

    /* The producer goes quiet for a second: the publication cannot change while the decoder
       waits, but its deadline passes (the frontends now read it as no carrier) ... */
    const uint64_t deadline = state.analog_rx.stale_after_ms;
    g_fake_now_ms += 1000U;
    assert(g_fake_now_ms > deadline);
    /* ... and the next transmission inherits nothing: the old value is never shown again, the
       first block moves the generation and is dropped, the next is evaluated afresh, and its
       own tone locks. */
    g_tone_phase = 0.3;
    for (int b = 0; b < 30; b++) {
        feed_stream_block(&opts, &state, 131.8);
        assert(state.analog_rx.ctcss_tenths_hz != 1000);
        if (b == 0) {
            assert(state.analog_rx.tone_state == DSD_ANALOG_TONE_STATE_IDLE && state.analog_rx.carrier_open == 0);
            assert(state.analog_rx.generation != generation);
            generation = state.analog_rx.generation;
        } else if (b == 1) {
            assert(state.analog_rx.tone_state == DSD_ANALOG_TONE_STATE_ACQUIRING);
            assert(state.analog_rx.generation == generation);
        }
    }
    assert(state.analog_rx.tone_state == DSD_ANALOG_TONE_STATE_LOCKED && state.analog_rx.ctcss_tenths_hz == 1318);

    /* File input never goes stale and never resets on a gap, however long. */
    opts.audio_in_type = AUDIO_IN_WAV;
    feed_stream_block(&opts, &state, 131.8);
    assert(state.analog_rx.stale_after_ms == 0U);
    generation = state.analog_rx.generation;
    g_fake_now_ms += 5000U;
    feed_stream_block(&opts, &state, 131.8);
    assert(state.analog_rx.ctcss_tenths_hz == 1318 && state.analog_rx.generation == generation);

    dsd_analog_rx_test_set_clock(NULL);
    dsd_state_ext_free_all(&state);
}

/* A live stream on the injected clock, one sample at a time: sample n arrives n / rate seconds
   after the first, plus every pause the test inserts. */
static uint64_t g_stream_base_ms = 0U;
static uint64_t g_stream_samples = 0U;

enum { MID_PAUSE_RATE = 8192, MID_PAUSE_PENDING = 958 };

static void
push_stream_sample(dsd_opts* opts, dsd_state* state, short sample) {
    g_stream_samples++;
    g_fake_now_ms = g_stream_base_ms + ((g_stream_samples * 1000U) / (uint64_t)MID_PAUSE_RATE);
    dsd_symbol_test_push_unsynced_analog_sample(opts, state, (float)sample);
}

/*
 * A live stream that pauses part-way through a monitor block. The samples already waiting in
 * the block arrived before the pause; what arrives after it may be another transmission or
 * another channel. Driven sample by sample through the unsynced analog path on 8192 Hz UDP
 * input: a 100 Hz tone locks, 958 more of its samples arrive (all but two of a 960-sample
 * block), the producer goes quiet for a second, and then it sends a carrier with no tone, its
 * noise @p noise_shift bits below +/-2048. Read together with the new reception, those 958
 * samples lock 100.0 Hz again over a quiet carrier; none may reach it.
 */
static void
run_pause_mid_block(int noise_shift) {
    static dsd_opts opts;
    static dsd_state state;
    install_fake_rtl_hooks(0);
    init_analog_monitor_fixture(&opts, &state);
    opts.audio_in_type = AUDIO_IN_UDP;
    opts.wav_sample_rate = MID_PAUSE_RATE;
    dsd_analog_rx_test_set_clock(fake_now_ms);
    g_stream_base_ms = 300000U;
    g_stream_samples = 0U;

    int n = 0;
    for (; n < 9 * RESET_WAV_BLOCK; n++) {
        push_stream_sample(&opts, &state, tone_100_sample(n, MID_PAUSE_RATE));
    }
    assert(rx_tone_locked_on_100(&state));
    for (int i = 0; i < MID_PAUSE_PENDING; i++, n++) {
        push_stream_sample(&opts, &state, tone_100_sample(n, MID_PAUSE_RATE));
    }
    assert(state.analog_sample_counter == MID_PAUSE_PENDING);
    const uint32_t generation = state.analog_rx.generation;

    /* Until the tap reads again the publication still says what it said before the pause (the
       frontends age it by its deadline meanwhile). The first read after the pause starts the
       new reception, within one read of the stream's return, and from then on the old tone
       must never be shown. */
    g_stream_base_ms += 1000U;
    uint32_t rng = 0x8192U;
    int new_reception_at = -1;
    for (int i = 0; i < (3 * MID_PAUSE_RATE) / 2; i++) {
        push_stream_sample(&opts, &state, (short)(noise_sample(&rng) / (1 << noise_shift)));
        if (new_reception_at < 0 && state.analog_rx.generation != generation) {
            new_reception_at = i;
        }
        if (new_reception_at >= 0) {
            assert(state.analog_rx.ctcss_tenths_hz != 1000);
        }
    }
    assert(new_reception_at >= 0 && new_reception_at < (MID_PAUSE_RATE * DSD_ANALOG_RX_TAP_READ_MS) / 1000);
    assert(state.analog_rx.carrier_open == 1 && state.analog_rx.tone_state == DSD_ANALOG_TONE_STATE_NONE);

    dsd_analog_rx_test_set_clock(NULL);
    dsd_state_ext_free_all(&state);
}

static void
test_rx_tone_pause_mid_block_inherits_nothing(void) {
    static const int noise_shifts[] = {0, 3, 6, 10};
    for (size_t i = 0; i < sizeof(noise_shifts) / sizeof(noise_shifts[0]); i++) {
        run_pause_mid_block(noise_shifts[i]);
    }
}

/*
 * A squelch set on PCM input follows each read of the tap, not the block. The symbol path
 * measures each whole block's level into opts->rtl_pwr only once the block is complete, so a
 * read taken while the block fills that went by opts->rtl_pwr would be judged on the previous
 * block. Driven sample by sample at 8192 Hz with the squelch at -40 dBFS: a quiet carrier
 * (about -72 dBFS) never opens it, and a tone at about -24 dBFS that starts half-way through a
 * block opens the carrier within one read of its start rather than at the block's end.
 */
static void
test_rx_tone_pcm_squelch_follows_each_read(void) {
    static dsd_opts opts;
    static dsd_state state;
    install_fake_rtl_hooks(0);
    init_analog_monitor_fixture(&opts, &state);
    opts.audio_in_type = AUDIO_IN_UDP;
    opts.wav_sample_rate = MID_PAUSE_RATE;
    opts.rtl_squelch_level = dsd_squelch_level_from_sql(-40.0);
    dsd_analog_rx_test_set_clock(fake_now_ms);
    g_stream_base_ms = 700000U;
    g_stream_samples = 0U;

    uint32_t rng = 0x5E1CU;
    const int quiet = (2 * RESET_WAV_BLOCK) + (RESET_WAV_BLOCK / 2);
    for (int i = 0; i < quiet; i++) {
        push_stream_sample(&opts, &state, (short)(noise_sample(&rng) / 256));
        assert(state.analog_rx.carrier_open == 0);
    }
    assert(state.analog_sample_counter == RESET_WAV_BLOCK / 2);
    assert(opts.rtl_pwr < opts.rtl_squelch_level);

    int opened_at = -1;
    for (int n = 0; n < RESET_WAV_BLOCK && opened_at < 0; n++) {
        push_stream_sample(&opts, &state, tone_100_sample(n, MID_PAUSE_RATE));
        if (state.analog_rx.carrier_open == 1) {
            opened_at = n;
        }
    }
    assert(opened_at >= 0 && opened_at < (MID_PAUSE_RATE * DSD_ANALOG_RX_TAP_READ_MS) / 1000);
    assert(state.analog_sample_counter < RESET_WAV_BLOCK);

    dsd_analog_rx_test_set_clock(NULL);
    dsd_state_ext_free_all(&state);
}

/*
 * The symbol path can empty its monitor block part-way through: dsd_symbol_analog_block_reset()
 * drops the part-collected block on a receive-family change, and so does a family switch landing
 * on an RTL front end. The tap's next read must then start at the new block's first sample. Here
 * a reset has just set aside the few samples the old block held, fewer than one read, when the
 * block is dropped; the new block opens with as many samples of a tone at about -24 dBFS and then
 * goes silent. Read from its first sample, the first read holds the tone and opens the -40 dBFS
 * squelch. Read on from where the tap had got to in the dropped block, it would skip the tone
 * and, a read later, find only silence.
 */
static void
test_rx_tone_dropped_block_restarts_the_tap(void) {
    static dsd_opts opts;
    static dsd_state state;
    install_fake_rtl_hooks(0);
    init_analog_monitor_fixture(&opts, &state);
    opts.wav_sample_rate = MID_PAUSE_RATE;
    opts.rtl_squelch_level = dsd_squelch_level_from_sql(-40.0);
    const int read = ((MID_PAUSE_RATE * DSD_ANALOG_RX_TAP_READ_MS) + 999) / 1000;
    const int held = read / 2;

    for (int n = 0; n < held; n++) {
        dsd_symbol_test_push_unsynced_analog_sample(&opts, &state, 0.0f);
    }
    assert(state.analog_sample_counter == held);
    dsd_analog_rx_reset(&state);
    dsd_symbol_analog_block_reset(&state);
    assert(state.analog_sample_counter == 0);
    assert(state.analog_rx.tone_state == DSD_ANALOG_TONE_STATE_INACTIVE && state.analog_rx.carrier_open == 0);

    for (int n = 0; n < held + read; n++) {
        const short v = n < held ? tone_100_sample(n, MID_PAUSE_RATE) : 0;
        dsd_symbol_test_push_unsynced_analog_sample(&opts, &state, (float)v);
    }
    assert(state.analog_sample_counter == held + read);
    assert(state.analog_rx.carrier_open == 1);
    dsd_state_ext_free_all(&state);
}

/*
 * A live radio stream that stops delivering: an rtl_tcp server that went away, whose client
 * then retries the connection without end while the decoder waits in the read (a stalled
 * device does the same). Nothing arrives for the sample-time hangover to count, so as on a
 * paused PCM stream each block stamps the deadline the frontends age the row against, and the
 * first block after the outage is dropped and starts a new reception. IQ replay is a file: it
 * keeps no deadline and never resets on a gap, so a replay reads the same however slowly it is
 * read.
 */
static void
test_rx_tone_stalled_radio_stream_goes_stale(void) {
    static dsd_opts opts;
    static dsd_state state;
    install_fake_rtl_hooks(1);
    init_analog_monitor_fixture(&opts, &state);
    opts.audio_in_type = AUDIO_IN_RTL;
    opts.rtltcp_enabled = 1;
    dsd_analog_rx_test_set_clock(fake_now_ms);
    g_fake_now_ms = 500000U;
    g_tone_phase = 0.0;

    for (int b = 0; b < 30; b++) {
        feed_stream_block(&opts, &state, 100.0);
    }
    assert(rx_tone_locked_on_100(&state));
    assert(state.analog_rx.stale_after_ms == g_fake_now_ms + (uint64_t)DSD_ANALOG_STREAM_PAUSE_MIN_MS);

    /* A minute without samples: the publication still names the tone, but its deadline has
       passed, so the frontends read it as no carrier. */
    uint32_t generation = state.analog_rx.generation;
    g_fake_now_ms += 60000U;
    assert(g_fake_now_ms > state.analog_rx.stale_after_ms);

    /* The stream returns on another tone: the old one is never shown again, the first block
       is dropped with the generation moved on, and the new tone locks on its own. */
    g_tone_phase = 0.3;
    for (int b = 0; b < 30; b++) {
        feed_stream_block(&opts, &state, 131.8);
        assert(state.analog_rx.ctcss_tenths_hz != 1000);
        if (b == 0) {
            assert(state.analog_rx.tone_state == DSD_ANALOG_TONE_STATE_IDLE && state.analog_rx.carrier_open == 0);
            assert(state.analog_rx.generation != generation);
        }
    }
    assert(state.analog_rx.tone_state == DSD_ANALOG_TONE_STATE_LOCKED && state.analog_rx.ctcss_tenths_hz == 1318);

    /* IQ replay keeps no deadline and carries on across a gap. Its stream starts on another source, which moves the
       source key (dsd_engine_note_stream_source(), pinned by ENGINE_NO_CARRIER_RESET): the tap asks again. */
    opts.rtltcp_enabled = 0;
    DSD_SNPRINTF(opts.audio_in_dev, sizeof opts.audio_in_dev, "%s", "iqreplay:capture.iq.json");
    state.carrier_source_key = 2U;
    feed_stream_block(&opts, &state, 131.8);
    assert(state.analog_rx.stale_after_ms == 0U);
    generation = state.analog_rx.generation;
    g_fake_now_ms += 5000U;
    feed_stream_block(&opts, &state, 131.8);
    assert(state.analog_rx.ctcss_tenths_hz == 1318 && state.analog_rx.generation == generation);

    /* Issue #743 (B14): the replay flags a session keeps after a config apply moved it onto a live rtl_tcp radio do not
       make that radio a file: it stamps its deadline again. The tap keeps its answer until the live stream's start
       moves the source key; it never reads the device name per block. */
    DSD_SNPRINTF(opts.audio_in_dev, sizeof opts.audio_in_dev, "%s", "rtltcp:127.0.0.1:1234");
    opts.rtltcp_enabled = 1;
    opts.iq_replay_requested = 1;
    opts.iq_replay_active = 1;
    feed_stream_block(&opts, &state, 131.8);
    assert(state.analog_rx.stale_after_ms == 0U);
    state.carrier_source_key = 3U;
    feed_stream_block(&opts, &state, 131.8);
    assert(state.analog_rx.stale_after_ms == g_fake_now_ms + (uint64_t)DSD_ANALOG_STREAM_PAUSE_MIN_MS);

    dsd_analog_rx_test_set_clock(NULL);
    dsd_state_ext_free_all(&state);
}

/* --- Issue #756: what the NFM call is handed for each block, recorded through the frame-sync hook --- */

/* What the NFM call's hook was handed for one block: its input (DSD_ANALOG_CALL_*), the publication as it stood, and the
   block's descriptor (issue #668): its samples and those before the sink gate (when handed), its rate, the eligible
   point, whether a read found the carrier itself, and its wall-time stamp. */
typedef struct {
    size_t count;
    size_t eligible_from;
    size_t ramp_end;
    double wall_end_s;
    int input;
    uint32_t boundaries;
    uint32_t generation;
    int carrier_open;
    int gate;
    int sample_rate;
    int qualified_carrier;
    int found_carrier;
    int has_heard;
    float samples[960];
    float heard[960];
} call_block_seen;

enum { CALL_CAPTURE_MAX = 128 };

static call_block_seen g_call_seen[CALL_CAPTURE_MAX];
static int g_call_blocks = 0;

static void
capture_call_block(dsd_opts* opts, dsd_state* state, const dsd_analog_call_block* block) {
    (void)opts;
    if (g_call_blocks < CALL_CAPTURE_MAX) {
        call_block_seen* seen = &g_call_seen[g_call_blocks];
        seen->input = block->input;
        seen->boundaries = state->analog_rx.boundaries;
        seen->generation = state->analog_rx.generation;
        seen->carrier_open = state->analog_rx.carrier_open;
        seen->gate = state->analog_rx.gate;
        seen->count = block->count;
        seen->sample_rate = block->sample_rate;
        seen->eligible_from = block->eligible_from;
        seen->ramp_end = block->ramp_end;
        seen->qualified_carrier = block->qualified_carrier;
        seen->found_carrier = block->found_carrier;
        seen->wall_end_s = block->wall_end_s;
        seen->has_heard = block->heard != NULL;
        const size_t keep = block->count < 960U ? block->count : 960U;
        if (block->samples) {
            DSD_MEMCPY(seen->samples, block->samples, keep * sizeof(float));
        }
        if (block->heard) {
            DSD_MEMCPY(seen->heard, block->heard, keep * sizeof(float));
        }
    }
    g_call_blocks++;
}

/* The engine's side of the hook, as DSP_SYMBOL_REPLAY links no engine: record each block. */
static void
start_call_capture(void) {
    dsd_frame_sync_hooks hooks;
    DSD_MEMSET(&hooks, 0, sizeof(hooks));
    hooks.analog_call_block = capture_call_block;
    dsd_frame_sync_hooks_set(&hooks);
    g_call_blocks = 0;
}

static void
stop_call_capture(void) {
    dsd_frame_sync_hooks_set(NULL);
}

static const call_block_seen*
call_block_at(int index) {
    assert(index >= 0 && index < g_call_blocks && index < CALL_CAPTURE_MAX);
    return &g_call_seen[index];
}

static const call_block_seen*
last_call_block(void) {
    return call_block_at(g_call_blocks - 1);
}

/* The reconnect test's TCP audio source: the connection drops once, as the reconnect's backoff
   passes on the injected clock, and the new connection then carries a 131.8 Hz tone in real
   time. */
static int g_tcp_ctx_token = 0;
static int g_tcp_opens = 0;
static int g_tcp_drops_left = 0;
static int g_tcp_sample_n = 0;

static tcp_input_ctx*
fake_tcp_open(dsd_socket_t sockfd, int samplerate) {
    (void)sockfd;
    (void)samplerate;
    g_tcp_opens++;
    return (tcp_input_ctx*)&g_tcp_ctx_token;
}

static void
fake_tcp_close(tcp_input_ctx* ctx) {
    (void)ctx;
}

static int
fake_tcp_read_sample(tcp_input_ctx* ctx, int16_t* out, unsigned int timeout_ms) {
    (void)ctx;
    (void)timeout_ms;
    if (g_tcp_drops_left > 0) {
        g_tcp_drops_left--;
        g_fake_now_ms += 300U;
        return 0;
    }
    *out = (int16_t)lround(3000.0 * cos(2.0 * M_PI * 131.8 * (double)g_tcp_sample_n / 48000.0));
    g_tcp_sample_n++;
    /* A live connection: samples arrive at 48 kHz, one millisecond per 48. */
    if (g_tcp_sample_n % 48 == 0) {
        g_fake_now_ms++;
    }
    return 1;
}

/*
 * A TCP audio connection that drops and reconnects inside the read. The reconnect waits only
 * its backoff (300 ms by default), less than the half second after which a quiet input counts
 * as a dropped carrier, and the new connection may carry another source altogether: the
 * interruption itself starts a new reception. Driven through getSymbol() at 48 kHz: 100.0 Hz
 * locks on the first connection, the next read finds it gone, the reconnect succeeds, and the
 * new connection carries 131.8 Hz. The old tone goes as the connection drops, before the new one
 * delivers a read's worth, never comes back, and the new tone locks on its own.
 */
static void
test_rx_tone_tcp_reconnect_starts_a_new_reception(void) {
    static dsd_opts opts;
    static dsd_state state;
    assert(dsd_socket_init() == 0);
    install_fake_rtl_hooks(0);
    init_analog_monitor_fixture(&opts, &state);
    opts.audio_in_type = AUDIO_IN_TCP;
    opts.tcp_sockfd = dsd_socket_create(AF_INET, SOCK_STREAM, 0);
    g_connect_socket = dsd_socket_create(AF_INET, SOCK_STREAM, 0);
    assert(opts.tcp_sockfd != DSD_INVALID_SOCKET && g_connect_socket != DSD_INVALID_SOCKET);
    opts.tcp_in_ctx = (tcp_input_ctx*)&g_tcp_ctx_token;
    state.samplesPerSymbol = 1;
    state.symbolCenter = 0;
    state.jitter = -1;
    exitflag = 0;
    dsd_analog_rx_test_set_clock(fake_now_ms);
    g_fake_now_ms = 900000U;
    g_tone_phase = 0.0;

    start_call_capture();
    for (int b = 0; b < 30; b++) {
        feed_stream_block(&opts, &state, 100.0);
    }
    assert(rx_tone_locked_on_100(&state));
    const uint32_t generation = state.analog_rx.generation;
    /* The connection drops at a block boundary, nothing of the next block collected (issue #756). */
    assert(state.analog_sample_counter == 0 && g_call_blocks == 30);
    const uint32_t boundaries = state.analog_rx.boundaries;

    dsd_net_audio_input_hooks hooks;
    DSD_MEMSET(&hooks, 0, sizeof(hooks));
    hooks.tcp_open = fake_tcp_open;
    hooks.tcp_connect = fake_tcp_connect;
    hooks.tcp_close = fake_tcp_close;
    hooks.tcp_read_sample_wait = fake_tcp_read_sample;
    dsd_net_audio_input_hooks_set(&hooks);
    g_tcp_opens = 0;
    g_tcp_drops_left = 1;
    g_tcp_sample_n = 0;

    /* One read: the connection is gone, the reconnect succeeds, and the new connection's first
       sample comes back. The received tone went with the old connection. */
    (void)getSymbol(&opts, &state, 0);
    assert(exitflag == 0 && g_tcp_opens == 1);
    assert(opts.audio_in_type == AUDIO_IN_TCP && opts.tcp_sockfd == g_connect_socket);
    assert(state.analog_rx.generation != generation);
    assert(state.analog_rx.tone_state == DSD_ANALOG_TONE_STATE_INACTIVE && state.analog_rx.ctcss_tenths_hz == 0);
    /* No block straddles the reconnect, but the boundaries epoch moved with it, and the first block after it carries
       the move to the NFM call. */
    assert(state.analog_rx.boundaries != boundaries);
    for (int n = 1; n < 48000; n++) {
        (void)getSymbol(&opts, &state, 0);
        assert(state.analog_rx.ctcss_tenths_hz != 1000);
    }
    assert(exitflag == 0 && g_tcp_opens == 1);
    assert(state.analog_rx.tone_state == DSD_ANALOG_TONE_STATE_LOCKED && state.analog_rx.ctcss_tenths_hz == 1318);
    assert(g_call_blocks > 31 && call_block_at(30)->boundaries != boundaries);
    assert(last_call_block()->input == DSD_ANALOG_CALL_RECEPTION);
    stop_call_capture();

    dsd_net_audio_input_hooks_set(NULL);
    (void)dsd_socket_close(opts.tcp_sockfd);
    opts.tcp_sockfd = 0;
    opts.tcp_in_ctx = NULL;
    g_connect_socket = DSD_INVALID_SOCKET;
    dsd_analog_rx_test_set_clock(NULL);
    dsd_state_ext_free_all(&state);
    dsd_socket_cleanup();
}

/* A block a live input had already queued when the decoder reads it: the decoder drains a
   backlog far faster than real time, so no time passes on the clock. */
static void
feed_queued_block(dsd_opts* opts, dsd_state* state, double hz) {
    float block[960];
    fill_tone_block(block, 960U, hz, 3000.0);
    assert(dsd_symbol_test_finalize_unsynced_analog_block(opts, state, block, 960U) == 960U);
}

/* Block @p b of a live stream that delivers @p burst_blocks 20 ms blocks at a time, as a
   producer sending large datagrams does: each burst arrives after its own duration, all at once. */
static void
feed_burst_block(dsd_opts* opts, dsd_state* state, double hz, int b, int burst_blocks) {
    if (b % burst_blocks == 0) {
        wait_for_input(state, 20U * (uint64_t)burst_blocks);
    }
    feed_queued_block(opts, state, hz);
}

/* A raw WAV (-6) whose sync to disk holds the decoder for g_raw_wav_sync_stall_ms after each block, as fsync on slow
   storage does (issue #576): decoder time outside the input read. The stall stands in for the sync, so no test waits
   on the disk. */
static uint64_t g_raw_wav_sync_stall_ms = 0U;
static char g_raw_wav_stall_path[DSD_TEST_PATH_MAX];
/* The decode clock's TEST value, which the stall moves on too while a test runs it (nonzero), as a sync to disk takes
   wall time (issue #668). */
static uint64_t g_raw_wav_stall_decode_ns = 0U;

static void
stall_raw_wav_sync(void) {
    g_fake_now_ms += g_raw_wav_sync_stall_ms;
    if (g_raw_wav_stall_decode_ns != 0U) {
        g_raw_wav_stall_decode_ns += g_raw_wav_sync_stall_ms * 1000000U;
        dsd_decode_clock_test_set_ns(g_raw_wav_stall_decode_ns);
    }
}

static void
raw_wav_stall_begin(dsd_opts* opts, uint64_t stall_ms) {
    opts->wav_out_raw = open_raw_wav_out(g_raw_wav_stall_path, sizeof(g_raw_wav_stall_path), 48000);
    assert(opts->wav_out_raw != NULL);
    g_raw_wav_sync_stall_ms = stall_ms;
    dsd_symbol_test_set_raw_wav_sync(stall_raw_wav_sync);
}

static void
raw_wav_stall_end(dsd_opts* opts) {
    dsd_symbol_test_set_raw_wav_sync(NULL);
    g_raw_wav_sync_stall_ms = 0U;
    sf_close(opts->wav_out_raw);
    opts->wav_out_raw = NULL;
    assert(remove(g_raw_wav_stall_path) == 0);
}

/* A live block on a decoder the raw WAV sync holds for part of every block: the audio that arrived during the sync is
   queued by the next read, which waits only @p wait_ms for the rest of the block. */
static void
feed_live_block_waiting(dsd_opts* opts, dsd_state* state, double hz, uint64_t wait_ms) {
    wait_for_input(state, wait_ms);
    feed_queued_block(opts, state, hz);
}

enum {
    BACKLOG_BOUNDARY_RESET = 0,
    BACKLOG_BOUNDARY_TUNING = 1,
    BACKLOG_BOUNDARY_RESET_BEFORE_DETECTION = 2,
    BACKLOG_QUEUED_BLOCKS = 25
};

/*
 * The audio a live input had queued when the receiver moved. A rigctl retune holds the decoder
 * while the old channel's audio keeps arriving -- in the UDP ring, the TCP socket, the Pulse
 * record buffer or the stdin pipe -- and the decoder then reads that backlog at CPU speed. The
 * reset sets aside what the monitor block holds, but the backlog comes in after it. At 48 kHz
 * on the injected clock: 100.0 Hz locks at real-time pace, the receiver moves (an announced
 * reset, as a scan step makes, or a trunk-tuning generation move, as a hook-driven rigctl
 * retune leaves), half a second of the old channel's tone arrives queued, and the new channel
 * then carries 131.8 Hz, delivered @p burst_blocks 20 ms blocks at a time. Heard, the backlog
 * locks 100.0 Hz again on the new channel. None of it may be heard -- the row reads no carrier
 * throughout -- the old tone must never come back, and the new one must lock within the p95
 * target of its arrival plus the one read the skip still takes once the backlog is gone. With
 * BACKLOG_BOUNDARY_RESET_BEFORE_DETECTION the old channel plays during a digital session, so
 * detection has no session when the reset comes; the switch to the analog monitor that follows
 * finds the same backlog queued. With @p sync_stall_ms the raw WAV is on and its sync holds the
 * decoder that long after every block (issue #576): the backlog then takes that long per block
 * to read, but none of it is spent waiting for the input, and it must stay skipped all the same.
 */
static void
run_retune_backlog(int audio_in_type, int boundary, int burst_blocks, uint64_t sync_stall_ms) {
    static dsd_opts opts;
    static dsd_state state;
    install_fake_rtl_hooks(0);
    init_analog_monitor_fixture(&opts, &state);
    opts.audio_in_type = audio_in_type;
    dsd_analog_rx_test_set_clock(fake_now_ms);
    g_fake_now_ms = 1100000U;
    g_tone_phase = 0.0;
    if (sync_stall_ms > 0U) {
        raw_wav_stall_begin(&opts, sync_stall_ms);
    }

    const int before_detection = boundary == BACKLOG_BOUNDARY_RESET_BEFORE_DETECTION;
    opts.analog_only = before_detection ? 0 : 1;
    for (int b = 0; b < 30; b++) {
        feed_stream_block(&opts, &state, 100.0);
    }
    if (before_detection) {
        assert(dsd_state_ext_get(&state, DSD_STATE_EXT_DSP_ANALOG_RX) == NULL);
        assert(state.analog_rx.tone_state == DSD_ANALOG_TONE_STATE_INACTIVE);
    } else {
        assert(rx_tone_locked_on_100(&state));
    }
    const uint32_t generation = state.analog_rx.generation;

    if (boundary == BACKLOG_BOUNDARY_TUNING) {
        dsd_trunk_tuning_generation_advance();
    } else {
        dsd_analog_rx_reset(&state);
    }
    opts.analog_only = 1;
    for (int b = 0; b < BACKLOG_QUEUED_BLOCKS; b++) {
        feed_queued_block(&opts, &state, 100.0);
        assert(state.analog_rx.generation != generation);
        assert(state.analog_rx.tone_state == DSD_ANALOG_TONE_STATE_IDLE && state.analog_rx.carrier_open == 0);
        assert(state.analog_rx.ctcss_tenths_hz == 0);
    }

    g_tone_phase = 0.3;
    int locked_at = -1;
    for (int b = 0; b < 40; b++) {
        feed_burst_block(&opts, &state, 131.8, b, burst_blocks);
        assert(state.analog_rx.ctcss_tenths_hz != 1000);
        if (locked_at < 0 && state.analog_rx.tone_state == DSD_ANALOG_TONE_STATE_LOCKED) {
            locked_at = b;
        }
    }
    assert(state.analog_rx.tone_state == DSD_ANALOG_TONE_STATE_LOCKED && state.analog_rx.ctcss_tenths_hz == 1318);
    assert(locked_at >= 0);
    assert((locked_at + 1) * 20 <= DSD_ANALOG_CTCSS_LOCK_P95_MS + DSD_ANALOG_RX_TAP_READ_MS);

    if (sync_stall_ms > 0U) {
        raw_wav_stall_end(&opts);
    }
    dsd_analog_rx_test_set_clock(NULL);
    dsd_state_ext_free_all(&state);
}

/*
 * Every live PCM input, every kind of boundary, and 20 ms and 100 ms deliveries. A file is not
 * skipped: it queues nothing from another channel, and after a reset it is heard at once however
 * fast it is read. Nor is a live input with no backlog held back for more than two reads: the
 * first read after a boundary may have waited in the input for any length of time, and only the
 * one after it can show that the input ran dry. A raw WAV sync that holds the decoder 12 or 15 ms
 * per 20 ms block (issue #576) is not waiting for the input, so the backlog stays skipped.
 */
static void
test_rx_tone_retune_skips_the_input_backlog(void) {
    static const int inputs[] = {AUDIO_IN_UDP, AUDIO_IN_TCP, AUDIO_IN_PULSE, AUDIO_IN_STDIN};
    static const int boundaries[] = {BACKLOG_BOUNDARY_RESET, BACKLOG_BOUNDARY_TUNING,
                                     BACKLOG_BOUNDARY_RESET_BEFORE_DETECTION};
    for (size_t i = 0; i < sizeof(inputs) / sizeof(inputs[0]); i++) {
        for (size_t k = 0; k < sizeof(boundaries) / sizeof(boundaries[0]); k++) {
            run_retune_backlog(inputs[i], boundaries[k], 1, 0U);
            run_retune_backlog(inputs[i], boundaries[k], 5, 0U);
            run_retune_backlog(inputs[i], boundaries[k], 1, 12U);
            run_retune_backlog(inputs[i], boundaries[k], 1, 15U);
        }
    }

    static dsd_opts opts;
    static dsd_state state;
    install_fake_rtl_hooks(0);
    init_analog_monitor_fixture(&opts, &state);
    dsd_analog_rx_test_set_clock(fake_now_ms);
    g_fake_now_ms = 1200000U;
    g_tone_phase = 0.0;

    /* A WAV file read at any speed. */
    for (int b = 0; b < 30; b++) {
        feed_queued_block(&opts, &state, 100.0);
    }
    assert(rx_tone_locked_on_100(&state));
    dsd_analog_rx_reset(&state);
    feed_queued_block(&opts, &state, 100.0);
    assert(state.analog_rx.carrier_open == 1 && state.analog_rx.tone_state == DSD_ANALOG_TONE_STATE_ACQUIRING);
    for (int b = 1; b < 30; b++) {
        feed_queued_block(&opts, &state, 100.0);
    }
    assert(rx_tone_locked_on_100(&state));

    /* UDP with nothing queued: the first read after the reset is skipped, the second shows the
       input keeping real time and is skipped too, and the third is heard. After a generation
       move the first read is the one the move is seen on, dropped as before, and the skip
       costs the second only. */
    opts.audio_in_type = AUDIO_IN_UDP;
    dsd_analog_rx_reset(&state);
    feed_stream_block(&opts, &state, 100.0);
    feed_stream_block(&opts, &state, 100.0);
    assert(state.analog_rx.carrier_open == 0 && state.analog_rx.tone_state == DSD_ANALOG_TONE_STATE_IDLE);
    feed_stream_block(&opts, &state, 100.0);
    assert(state.analog_rx.carrier_open == 1 && state.analog_rx.tone_state == DSD_ANALOG_TONE_STATE_ACQUIRING);
    const uint32_t generation = state.analog_rx.generation;
    dsd_trunk_tuning_generation_advance();
    feed_stream_block(&opts, &state, 100.0);
    assert(state.analog_rx.generation != generation);
    feed_stream_block(&opts, &state, 100.0);
    assert(state.analog_rx.carrier_open == 0 && state.analog_rx.tone_state == DSD_ANALOG_TONE_STATE_IDLE);
    feed_stream_block(&opts, &state, 100.0);
    assert(state.analog_rx.carrier_open == 1 && state.analog_rx.tone_state == DSD_ANALOG_TONE_STATE_ACQUIRING);

    dsd_analog_rx_test_set_clock(NULL);
    dsd_state_ext_free_all(&state);
}

/*
 * An input that never runs dry -- stdin fed from a file, read as fast as the decoder goes -- is
 * heard again once DSD_ANALOG_RX_BACKLOG_MAX_MS of it has been skipped after a boundary, and its
 * tone then locks within the p95 target.
 */
static void
test_rx_tone_backlog_skip_is_bounded(void) {
    static dsd_opts opts;
    static dsd_state state;
    install_fake_rtl_hooks(0);
    init_analog_monitor_fixture(&opts, &state);
    opts.audio_in_type = AUDIO_IN_STDIN;
    dsd_analog_rx_test_set_clock(fake_now_ms);
    g_fake_now_ms = 1300000U;
    g_tone_phase = 0.0;

    for (int b = 0; b < 30; b++) {
        feed_stream_block(&opts, &state, 100.0);
    }
    assert(rx_tone_locked_on_100(&state));
    dsd_analog_rx_reset(&state);

    const int skipped_blocks = DSD_ANALOG_RX_BACKLOG_MAX_MS / 20;
    for (int b = 0; b < skipped_blocks; b++) {
        feed_queued_block(&opts, &state, 100.0);
        assert(state.analog_rx.carrier_open == 0 && state.analog_rx.tone_state == DSD_ANALOG_TONE_STATE_IDLE);
    }
    int locked_at = -1;
    for (int b = 0; b < 40 && locked_at < 0; b++) {
        feed_queued_block(&opts, &state, 100.0);
        assert(state.analog_rx.carrier_open == 1);
        if (rx_tone_locked_on_100(&state)) {
            locked_at = b;
        }
    }
    assert(locked_at >= 0 && (locked_at + 1) * 20 <= DSD_ANALOG_CTCSS_LOCK_P95_MS);

    dsd_analog_rx_test_set_clock(NULL);
    dsd_state_ext_free_all(&state);
}

/* A synchronous monitor output that holds the decoder for each block's playing time at 48 kHz,
   as a Pulse playback write does once its buffer is full. */
static void
blocking_playback(const dsd_opts* opts, dsd_state* state, size_t nsam, const void* data) {
    (void)opts;
    (void)state;
    (void)data;
    const uint64_t samples = (uint64_t)(nsam / sizeof(short));
    g_fake_now_ms += (samples * 1000U) / 48000U;
}

/*
 * Playback that paces the decoder. Monitor audio for stdin input is written synchronously, so
 * once the output buffer is full each block's write holds the decoder for the block's playing
 * time, and a backlog the decoder reads after a retune then goes by at real-time pace, as audio
 * arriving live does. The time spent playing is not time spent waiting for input. At 48 kHz on
 * the injected clock, every block's playback taking its 20 ms: 100.0 Hz locks, the receiver
 * moves, and half a second of the old channel's tone that the input had queued is read without
 * waiting for any of it. Heard, it locks 100.0 Hz again on the new channel. The new channel's
 * 131.8 Hz tone, which the decoder does wait for, then locks within the p95 target plus a read.
 */
static void
test_rx_tone_backlog_skip_ignores_playback_time(void) {
    static dsd_opts opts;
    static dsd_state state;
    install_fake_rtl_hooks(0);
    init_analog_monitor_fixture(&opts, &state);
    opts.audio_in_type = AUDIO_IN_STDIN;
    opts.audio_out = 1;
    opts.audio_out_type = 8;
    dsd_udp_audio_hooks playback = {0};
    playback.blast_analog = blocking_playback;
    dsd_udp_audio_hooks_set(playback);
    dsd_analog_rx_test_set_clock(fake_now_ms);
    g_fake_now_ms = 1400000U;
    g_tone_phase = 0.0;

    const uint64_t started = g_fake_now_ms;
    for (int b = 0; b < 30; b++) {
        feed_stream_block(&opts, &state, 100.0);
    }
    assert(rx_tone_locked_on_100(&state));
    /* Each block waited 20 ms for its input and was then played for 20 ms. */
    assert(g_fake_now_ms == started + ((uint64_t)30U * 40U));
    const uint32_t generation = state.analog_rx.generation;

    dsd_analog_rx_reset(&state);
    for (int b = 0; b < BACKLOG_QUEUED_BLOCKS; b++) {
        feed_queued_block(&opts, &state, 100.0);
        assert(state.analog_rx.generation != generation);
        assert(state.analog_rx.tone_state == DSD_ANALOG_TONE_STATE_IDLE && state.analog_rx.carrier_open == 0);
        assert(state.analog_rx.ctcss_tenths_hz == 0);
    }

    g_tone_phase = 0.3;
    int locked_at = -1;
    for (int b = 0; b < 40; b++) {
        feed_stream_block(&opts, &state, 131.8);
        assert(state.analog_rx.ctcss_tenths_hz != 1000);
        if (locked_at < 0 && state.analog_rx.tone_state == DSD_ANALOG_TONE_STATE_LOCKED) {
            locked_at = b;
        }
    }
    assert(state.analog_rx.tone_state == DSD_ANALOG_TONE_STATE_LOCKED && state.analog_rx.ctcss_tenths_hz == 1318);
    assert(locked_at >= 0);
    assert((locked_at + 1) * 20 <= DSD_ANALOG_CTCSS_LOCK_P95_MS + DSD_ANALOG_RX_TAP_READ_MS);

    dsd_udp_audio_hooks_set((dsd_udp_audio_hooks){0});
    dsd_analog_rx_test_set_clock(NULL);
    dsd_state_ext_free_all(&state);
}

/*
 * A retune on a decoder a slow raw WAV sync holds for @p sync_stall_ms of every 20 ms block (issue #576), on UDP
 * input. 100.0 Hz locks on audio read as it arrives, the receiver moves, and the half second of the old channel the
 * input had queued comes in at the decoder's own pace, each block held up only by its sync: none of it is heard. The
 * new channel's 131.8 Hz then arrives live, and the audio that arrives during a sync is queued by the next read, which
 * waits only for the rest of the block: the stalls that must not count as waiting also leave less to wait for. The
 * skip holds back the first @p skipped_live_reads of the new channel's reads, the next one is heard, and 100.0 Hz is
 * never shown after the retune.
 */
static void
run_stalled_retune(uint64_t sync_stall_ms, int skipped_live_reads) {
    static dsd_opts opts;
    static dsd_state state;
    install_fake_rtl_hooks(0);
    init_analog_monitor_fixture(&opts, &state);
    opts.audio_in_type = AUDIO_IN_UDP;
    dsd_analog_rx_test_set_clock(fake_now_ms);
    g_fake_now_ms = 1500000U;
    g_tone_phase = 0.0;
    raw_wav_stall_begin(&opts, sync_stall_ms);
    const uint64_t wait_ms = 20U - sync_stall_ms;

    for (int b = 0; b < 30; b++) {
        feed_live_block_waiting(&opts, &state, 100.0, wait_ms);
    }
    assert(rx_tone_locked_on_100(&state));
    dsd_analog_rx_reset(&state);
    for (int b = 0; b < BACKLOG_QUEUED_BLOCKS; b++) {
        feed_queued_block(&opts, &state, 100.0);
        assert(state.analog_rx.carrier_open == 0 && state.analog_rx.tone_state == DSD_ANALOG_TONE_STATE_IDLE);
        assert(state.analog_rx.ctcss_tenths_hz == 0);
    }
    g_tone_phase = 0.3;
    for (int b = 0; b < skipped_live_reads; b++) {
        feed_live_block_waiting(&opts, &state, 131.8, wait_ms);
        assert(state.analog_rx.carrier_open == 0 && state.analog_rx.tone_state == DSD_ANALOG_TONE_STATE_IDLE);
    }
    feed_live_block_waiting(&opts, &state, 131.8, wait_ms);
    assert(state.analog_rx.carrier_open == 1 && state.analog_rx.tone_state == DSD_ANALOG_TONE_STATE_ACQUIRING);
    for (int b = 0; b < 40; b++) {
        feed_live_block_waiting(&opts, &state, 131.8, wait_ms);
        assert(state.analog_rx.ctcss_tenths_hz != 1000);
    }
    assert(state.analog_rx.tone_state == DSD_ANALOG_TONE_STATE_LOCKED && state.analog_rx.ctcss_tenths_hz == 1318);

    raw_wav_stall_end(&opts);
    dsd_analog_rx_test_set_clock(NULL);
    dsd_state_ext_free_all(&state);
}

/*
 * The input ran dry once the decoder waited in the read for an eighth of a 20 ms read. Waiting 5 ms of each (a 15 ms
 * sync) or 3 ms (a 17 ms sync) still shows it, so the new channel is heard from its second read, as on a decoder
 * nothing holds; waiting 2 ms of each (an 18 ms sync) is not told from a drain, and the new channel is heard only
 * once DSD_ANALOG_RX_BACKLOG_MAX_MS has been skipped since the retune.
 */
static void
test_rx_tone_backlog_skip_hears_a_stalled_live_input(void) {
    run_stalled_retune(15U, 1);
    run_stalled_retune(17U, 1);
    run_stalled_retune(18U, (DSD_ANALOG_RX_BACKLOG_MAX_MS / 20) - BACKLOG_QUEUED_BLOCKS);
}

/*
 * A backlog read on a busy machine: the decoder is descheduled for @p preempt_ms in the input read of every block while
 * the input still holds the old channel, so each read takes that long though nothing made it wait. Time inside the
 * read alone would count it as waiting; the span still took less than half its input's length to arrive, so the input
 * has not run dry. With @p playback the monitor output also holds the decoder for each block's 20 ms, as synchronous
 * playback does once its buffer is full: the span then takes longer than its input's length, and only leaving the
 * time spent playing out keeps it short of half. 100.0 Hz locks, the receiver moves, and none of the half second of
 * the old channel is heard; the new channel, read as it arrives, is heard from its second read and never shows
 * 100.0 Hz.
 */
static void
run_preempted_backlog(int audio_in_type, uint64_t preempt_ms, int playback) {
    static dsd_opts opts;
    static dsd_state state;
    install_fake_rtl_hooks(0);
    init_analog_monitor_fixture(&opts, &state);
    opts.audio_in_type = audio_in_type;
    if (playback) {
        opts.audio_out = 1;
        opts.audio_out_type = 8;
        dsd_udp_audio_hooks hooks = {0};
        hooks.blast_analog = blocking_playback;
        dsd_udp_audio_hooks_set(hooks);
    }
    dsd_analog_rx_test_set_clock(fake_now_ms);
    g_fake_now_ms = 1700000U;
    g_tone_phase = 0.0;

    for (int b = 0; b < 30; b++) {
        feed_stream_block(&opts, &state, 100.0);
    }
    assert(rx_tone_locked_on_100(&state));
    dsd_analog_rx_reset(&state);
    for (int b = 0; b < BACKLOG_QUEUED_BLOCKS; b++) {
        wait_for_input(&state, preempt_ms);
        feed_queued_block(&opts, &state, 100.0);
        assert(state.analog_rx.carrier_open == 0 && state.analog_rx.tone_state == DSD_ANALOG_TONE_STATE_IDLE);
        assert(state.analog_rx.ctcss_tenths_hz == 0);
    }
    g_tone_phase = 0.3;
    feed_stream_block(&opts, &state, 131.8);
    assert(state.analog_rx.carrier_open == 0 && state.analog_rx.tone_state == DSD_ANALOG_TONE_STATE_IDLE);
    feed_stream_block(&opts, &state, 131.8);
    assert(state.analog_rx.carrier_open == 1 && state.analog_rx.tone_state == DSD_ANALOG_TONE_STATE_ACQUIRING);
    for (int b = 0; b < 40; b++) {
        feed_stream_block(&opts, &state, 131.8);
        assert(state.analog_rx.ctcss_tenths_hz != 1000);
    }
    assert(state.analog_rx.tone_state == DSD_ANALOG_TONE_STATE_LOCKED && state.analog_rx.ctcss_tenths_hz == 1318);

    if (playback) {
        dsd_udp_audio_hooks_set((dsd_udp_audio_hooks){0});
    }
    dsd_analog_rx_test_set_clock(NULL);
    dsd_state_ext_free_all(&state);
}

/* Every live PCM input, descheduled 3 ms in each backlog read (past the eighth of a read) and 9 ms (just short of
   half of one); and stdin, whose monitor playback is synchronous, with each block's playing time on top. */
static void
test_rx_tone_backlog_skip_survives_preempted_reads(void) {
    static const int inputs[] = {AUDIO_IN_UDP, AUDIO_IN_TCP, AUDIO_IN_PULSE, AUDIO_IN_STDIN};
    for (size_t i = 0; i < sizeof(inputs) / sizeof(inputs[0]); i++) {
        run_preempted_backlog(inputs[i], 3U, 0);
        run_preempted_backlog(inputs[i], 9U, 0);
    }
    run_preempted_backlog(AUDIO_IN_STDIN, 3U, 1);
    run_preempted_backlog(AUDIO_IN_STDIN, 9U, 1);
}

/* A UDP producer sending in real time at 48 kHz: sample n arrives at g_udp_base_ms + n / 48 ms. A read returns at once
   what has arrived and otherwise waits for it on the injected clock. The first g_udp_old_samples are the old channel's
   100.0 Hz tone, the rest the new channel's 131.8 Hz. */
static uint64_t g_udp_base_ms = 0U;
static uint64_t g_udp_sample_n = 0U;
static uint64_t g_udp_old_samples = UINT64_MAX;
/* Samples after g_udp_wait_after are watched for a wait: g_udp_first_wait_n is the first one a read had to wait for,
   0 until then. */
static uint64_t g_udp_wait_after = UINT64_MAX;
static uint64_t g_udp_first_wait_n = 0U;
static double g_udp_phase = 0.0;

static int
fake_udp_read_sample(dsd_opts* opts, int16_t* out) {
    (void)opts;
    const uint64_t arrives_ms = g_udp_base_ms + ((g_udp_sample_n * 1000U) / 48000U);
    if (g_fake_now_ms < arrives_ms) {
        g_fake_now_ms = arrives_ms;
        if (g_udp_first_wait_n == 0U && g_udp_sample_n > g_udp_wait_after) {
            g_udp_first_wait_n = g_udp_sample_n;
        }
    }
    const double hz = g_udp_sample_n < g_udp_old_samples ? 100.0 : 131.8;
    *out = (int16_t)lround(3000.0 * cos(g_udp_phase));
    g_udp_phase += 2.0 * M_PI * hz / 48000.0;
    if (g_udp_phase > 2.0 * M_PI) {
        g_udp_phase -= 2.0 * M_PI;
    }
    g_udp_sample_n++;
    return 1;
}

/*
 * The backlog skip through getSymbol() on UDP input, where the symbol path brackets the live read (issue #576). The raw
 * WAV is on and its sync holds the decoder 12 ms after every 20 ms block. 100.0 Hz locks on audio read live, the
 * decoder is then held 400 ms, as for a rigctl retune, while the old channel keeps arriving, and the receiver moves:
 * @p boundary is an announced reset or a trunk-tuning generation move the tap finds on its own. The decoder drains the
 * 400 ms backlog, and the new channel's 131.8 Hz audio queues behind it while the syncs hold the decoder, which gains
 * 8 ms on the producer per block until it reads audio as it arrives. The old tone never comes back, nothing is heard
 * until a read has had to wait for the producer, which is well past the old channel's last sample and well short of
 * DSD_ANALOG_RX_BACKLOG_MAX_MS, and the new tone then locks within the p95 target plus a read.
 */
static void
run_udp_backlog_through_getsymbol(int boundary) {
    static dsd_opts opts;
    static dsd_state state;
    install_fake_rtl_hooks(0);
    init_analog_monitor_fixture(&opts, &state);
    opts.audio_in_type = AUDIO_IN_UDP;
    state.samplesPerSymbol = 1;
    state.symbolCenter = 0;
    state.jitter = -1;
    exitflag = 0;
    dsd_net_audio_input_hooks hooks;
    DSD_MEMSET(&hooks, 0, sizeof(hooks));
    hooks.udp_read_sample = fake_udp_read_sample;
    dsd_net_audio_input_hooks_set(&hooks);
    dsd_analog_rx_test_set_clock(fake_now_ms);
    g_fake_now_ms = 1600000U;
    g_udp_base_ms = g_fake_now_ms;
    g_udp_sample_n = 0U;
    g_udp_old_samples = UINT64_MAX;
    g_udp_wait_after = UINT64_MAX;
    g_udp_first_wait_n = 0U;
    g_udp_phase = 0.0;
    raw_wav_stall_begin(&opts, 12U);

    /* 600 ms of the old channel, read as it arrives. */
    while (g_udp_sample_n < 28800U) {
        (void)getSymbol(&opts, &state, 0);
    }
    assert(rx_tone_locked_on_100(&state));
    const uint32_t generation = state.analog_rx.generation;

    /* Held while the old channel keeps arriving, which ends where the receiver moves. */
    g_fake_now_ms += 400U;
    g_udp_old_samples = ((g_fake_now_ms - g_udp_base_ms) * 48000U) / 1000U;
    const uint64_t boundary_n = g_udp_sample_n;
    g_udp_wait_after = g_udp_old_samples;
    if (boundary == BACKLOG_BOUNDARY_TUNING) {
        dsd_trunk_tuning_generation_advance();
    } else {
        dsd_analog_rx_reset(&state);
    }

    uint64_t heard_n = 0U;
    uint64_t locked_n = 0U;
    const uint64_t limit = boundary_n + (48U * (uint64_t)DSD_ANALOG_RX_BACKLOG_MAX_MS * 2U);
    while (locked_n == 0U && g_udp_sample_n < limit) {
        (void)getSymbol(&opts, &state, 0);
        if (state.analog_rx.generation == generation) {
            /* The tap finds a generation move at its next read, within one read of the boundary. */
            assert(g_udp_sample_n - boundary_n <= 960U);
            continue;
        }
        assert(state.analog_rx.ctcss_tenths_hz != 1000);
        if (heard_n == 0U && state.analog_rx.carrier_open) {
            heard_n = g_udp_sample_n;
        }
        if (state.analog_rx.tone_state == DSD_ANALOG_TONE_STATE_LOCKED) {
            locked_n = g_udp_sample_n;
        }
    }
    assert(g_udp_first_wait_n > g_udp_old_samples);
    assert(heard_n > g_udp_first_wait_n);
    assert(heard_n - boundary_n < 48U * (uint64_t)DSD_ANALOG_RX_BACKLOG_MAX_MS);
    assert(locked_n > heard_n && state.analog_rx.ctcss_tenths_hz == 1318);
    assert(locked_n - heard_n <= 48U * (uint64_t)(DSD_ANALOG_CTCSS_LOCK_P95_MS + DSD_ANALOG_RX_TAP_READ_MS));

    raw_wav_stall_end(&opts);
    dsd_net_audio_input_hooks_set(NULL);
    dsd_analog_rx_test_set_clock(NULL);
    dsd_state_ext_free_all(&state);
}

static void
test_rx_tone_backlog_skip_through_getsymbol(void) {
    run_udp_backlog_through_getsymbol(BACKLOG_BOUNDARY_RESET);
    run_udp_backlog_through_getsymbol(BACKLOG_BOUNDARY_TUNING);
}

/* --- Issue #526: the analog carrier stamp and the monitor gate across a retune --- */

static int g_monitor_blocks;

static void
count_monitor_block(const dsd_opts* opts, dsd_state* state, size_t nsam, const void* data) {
    (void)opts;
    (void)state;
    (void)nsam;
    (void)data;
    g_monitor_blocks++;
}

static void
clear_carrier_stamps(dsd_state* state) {
    state->last_cc_sync_time = 0;
    state->last_cc_sync_time_m = 0.0;
    state->last_vc_sync_time = 0;
    state->last_vc_sync_time_m = 0.0;
}

/* The -Y hold anchors on the analog monitor's carrier whether or not audio is played: -o null or a
 * muted UI (audio_out = 0) still stamps, a closed squelch stops stamping once the tap's hangover is
 * over, a trunking state machine keeps the control-channel anchor to itself, and the -8 source
 * monitor under digital decoding keeps its old rule of stamping only what it plays. */
static void
test_carrier_stamp_does_not_need_audio_out(void) {
    static dsd_opts opts;
    static dsd_state state;
    install_fake_rtl_hooks(0);
    init_analog_monitor_fixture(&opts, &state);
    opts.audio_out = 0;
    opts.audio_out_type = 8;
    dsd_udp_audio_hooks monitor = {0};
    monitor.blast_analog = count_monitor_block;
    dsd_udp_audio_hooks_set(monitor);
    g_monitor_blocks = 0;
    clear_carrier_stamps(&state);
    feed_tone_blocks(&opts, &state, 2);
    assert(state.analog_rx.carrier_open == 1);
    assert(state.last_cc_sync_time != 0 && state.last_cc_sync_time_m > 0.0);
    assert(state.last_vc_sync_time != 0 && state.last_vc_sync_time_m > 0.0);
    assert(g_monitor_blocks == 0);

    /* Before a typed scan's first row (issue #1195) the carrier leaves the -Y anchor alone, so it cannot hold the scan
       there; it plays, and stamps the voice anchor, as ever. */
    state.scan_y_opening_stay = 1U;
    opts.audio_out = 1;
    clear_carrier_stamps(&state);
    feed_tone_blocks(&opts, &state, 2);
    assert(state.analog_rx.carrier_open == 1 && g_monitor_blocks == 2);
    assert(state.last_cc_sync_time == 0 && !(state.last_cc_sync_time_m > 0.0));
    assert(state.last_vc_sync_time != 0 && state.last_vc_sync_time_m > 0.0);
    state.scan_y_opening_stay = 0U;
    opts.audio_out = 0;
    g_monitor_blocks = 0;

    /* The squelch closes (the block is -23.8 dBFS): stamps stop once the 200 ms hangover is over. */
    opts.rtl_squelch_level = dsd_squelch_level_from_sql(-10.0);
    feed_tone_blocks(&opts, &state, 15);
    assert(state.analog_rx.carrier_open == 0);
    clear_carrier_stamps(&state);
    feed_tone_blocks(&opts, &state, 2);
    assert(state.last_cc_sync_time == 0 && state.last_vc_sync_time == 0);

    /* Open again under a trunking state machine: only the voice anchor moves off a tuned channel. */
    opts.rtl_squelch_level = 0.0;
    opts.trunk_enable = 1;
    feed_tone_blocks(&opts, &state, 2);
    assert(state.last_cc_sync_time == 0 && state.last_vc_sync_time != 0);
    opts.trunk_enable = 0;

    /* The -8 monitor during digital decoding: no tap runs, and its stamp still follows the audio it plays. */
    opts.analog_only = 0;
    clear_carrier_stamps(&state);
    feed_tone_blocks(&opts, &state, 1);
    assert(state.last_cc_sync_time == 0 && g_monitor_blocks == 0);
    opts.audio_out = 1;
    feed_tone_blocks(&opts, &state, 1);
    assert(state.last_cc_sync_time != 0 && g_monitor_blocks == 1);
    /* Nor while a retune is unresolved, when it plays nothing: the carrier is the channel being left. */
    dsd_trunk_tuning_requests_reset();
    (void)dsd_trunk_tuning_request_begin();
    clear_carrier_stamps(&state);
    feed_tone_blocks(&opts, &state, 1);
    assert(state.last_cc_sync_time == 0 && state.last_vc_sync_time == 0 && g_monitor_blocks == 1);
    dsd_trunk_tuning_requests_reset();
    dsd_udp_audio_hooks_set((dsd_udp_audio_hooks){0});
    dsd_state_ext_free_all(&state);
}

/* At an input rate the tap's front end cannot run at (a 384 kHz WAV) the tap publishes UNAVAILABLE for the tone and
 * still keeps the carrier, as at every other rate (the squelch open over the block above the level floor, through the
 * 200 ms hangover): an open squelch stamps with audio_out = 0, a closed one stops stamping once the hangover is over,
 * and a retune the tap has not read past still keeps the old channel's carrier off the new row. */
static void
test_carrier_stamp_at_an_unusable_tap_rate(void) {
    static dsd_opts opts;
    static dsd_state state;
    install_fake_rtl_hooks(0);
    init_analog_monitor_fixture(&opts, &state);
    opts.wav_sample_rate = 384000;
    opts.audio_out = 0;
    dsd_trunk_tuning_requests_reset();
    clear_carrier_stamps(&state);
    feed_tone_blocks(&opts, &state, 2);
    assert(state.analog_rx.tone_state == DSD_ANALOG_TONE_STATE_UNAVAILABLE && state.analog_rx.carrier_open == 1);
    assert(dsd_analog_rx_carrier_open_now(&opts, &state) == 1);
    assert(dsd_analog_rx_carrier_observed_now(&opts, &state) == 1);
    assert(state.last_cc_sync_time != 0 && state.last_cc_sync_time_m > 0.0);
    assert(state.last_vc_sync_time != 0 && state.last_vc_sync_time_m > 0.0);

    /* A completed retune the tap has not read past yet: the carrier it knows of is the old channel's. The read that
       sees the retune is dropped (at this rate a read is a whole block), and the next one opens the new channel's. */
    dsd_trunk_tuning_generation_advance();
    assert(dsd_analog_rx_carrier_open_now(&opts, &state) == 0);
    /* Nor has the tap judged the new channel: a closed carrier there is no verdict yet (Signal search waits on this). */
    assert(dsd_analog_rx_carrier_observed_now(&opts, &state) == 0);
    feed_tone_blocks(&opts, &state, 1);
    assert(dsd_analog_rx_carrier_open_now(&opts, &state) == 0);
    assert(dsd_analog_rx_carrier_observed_now(&opts, &state) == 0);
    feed_tone_blocks(&opts, &state, 1);
    assert(dsd_analog_rx_carrier_open_now(&opts, &state) == 1);
    assert(dsd_analog_rx_carrier_observed_now(&opts, &state) == 1);
    /* A reset sets the samples in hand aside: nothing is judged until the next read. */
    dsd_analog_rx_reset(&state);
    assert(dsd_analog_rx_carrier_observed_now(&opts, &state) == 0);
    feed_tone_blocks(&opts, &state, 1);
    assert(dsd_analog_rx_carrier_observed_now(&opts, &state) == 1);

    /* The squelch closes over the -23.8 dBFS block: the carrier holds through the 200 ms hangover (76800 samples, 80
       blocks), then nothing stamps. */
    opts.rtl_squelch_level = dsd_squelch_level_from_sql(-10.0);
    feed_tone_blocks(&opts, &state, 79);
    assert(state.analog_rx.carrier_open == 1 && dsd_analog_rx_carrier_open_now(&opts, &state) == 1);
    feed_tone_blocks(&opts, &state, 1);
    assert(state.analog_rx.carrier_open == 0 && dsd_analog_rx_carrier_open_now(&opts, &state) == 0);
    /* A judged, closed channel: a verdict, which a quiet timer may count from. */
    assert(dsd_analog_rx_carrier_observed_now(&opts, &state) == 1);
    assert(state.analog_rx.tone_state == DSD_ANALOG_TONE_STATE_UNAVAILABLE);
    clear_carrier_stamps(&state);
    feed_tone_blocks(&opts, &state, 2);
    assert(dsd_analog_rx_carrier_open_now(&opts, &state) == 0);
    assert(state.last_cc_sync_time == 0 && state.last_vc_sync_time == 0);
    dsd_trunk_tuning_requests_reset();
    dsd_state_ext_free_all(&state);
}

/* The monitor writes nothing while a retune is in flight (the front end still delivers the channel
 * being left), nor after one that failed once the scanner had moved on, nor from a block that began
 * before a retune or a reset the tap noticed -- one block at most -- and plays the new channel from
 * the next block on. */
static void
test_monitor_muted_across_a_retune(void) {
    static dsd_opts opts;
    static dsd_state state;
    install_fake_rtl_hooks(1);
    init_analog_monitor_fixture(&opts, &state);
    opts.audio_in_type = AUDIO_IN_RTL;
    opts.audio_out = 1;
    opts.audio_out_type = 8;
    dsd_udp_audio_hooks monitor = {0};
    monitor.blast_analog = count_monitor_block;
    dsd_udp_audio_hooks_set(monitor);
    dsd_trunk_tuning_requests_reset();
    g_monitor_blocks = 0;
    feed_tone_blocks(&opts, &state, 3);
    assert(g_monitor_blocks == 3);

    /* A retune in flight, then landed: the block that straddles its completion is dropped too. */
    const uint64_t request = dsd_trunk_tuning_request_begin();
    feed_tone_blocks(&opts, &state, 2);
    assert(g_monitor_blocks == 3);
    dsd_trunk_tuning_request_complete(request, DSD_TRUNK_TUNE_RESULT_OK);
    feed_tone_blocks(&opts, &state, 1);
    assert(g_monitor_blocks == 3);
    feed_tone_blocks(&opts, &state, 1);
    assert(g_monitor_blocks == 4);

    /* A retune nobody announced shows up as a new stream generation: until the tap reads the new channel, the
       carrier it published belongs to the old one, and the block that straddles it is dropped. */
    assert(state.analog_rx.carrier_open == 1 && dsd_analog_rx_carrier_open_now(&opts, &state) == 1);
    assert(dsd_analog_rx_block_straddles_boundary(&opts, &state) == 0);
    g_fake_rtl_generation++;
    assert(state.analog_rx.carrier_open == 1 && dsd_analog_rx_carrier_open_now(&opts, &state) == 0);
    /* The block completing now holds the channel before the move, even when the move landed after the tap's last read
       of it (the controller finishing a retune while the voice filters run), so it is dropped all the same. */
    assert(dsd_analog_rx_block_straddles_boundary(&opts, &state) == 1);
    feed_tone_blocks(&opts, &state, 1);
    assert(g_monitor_blocks == 4);
    feed_tone_blocks(&opts, &state, 1);
    assert(g_monitor_blocks == 5 && dsd_analog_rx_carrier_open_now(&opts, &state) == 1);
    /* A completed rigctl-style retune moves the trunk-tuning generation the same way. */
    dsd_trunk_tuning_generation_advance();
    assert(dsd_analog_rx_carrier_open_now(&opts, &state) == 0);
    feed_tone_blocks(&opts, &state, 2);
    assert(g_monitor_blocks == 6 && dsd_analog_rx_carrier_open_now(&opts, &state) == 1);

    /* An announced reset (a scan row commit) with part of a block collected: the block is dropped. */
    float block[960];
    fill_tone_block(block, 960U, 100.0, 3000.0);
    for (unsigned int i = 0; i < 500U; i++) {
        dsd_symbol_test_push_unsynced_analog_sample(&opts, &state, block[i]);
    }
    dsd_analog_rx_reset(&state);
    for (unsigned int i = 500U; i < 960U; i++) {
        dsd_symbol_test_push_unsynced_analog_sample(&opts, &state, block[i]);
    }
    assert(g_monitor_blocks == 6);
    feed_tone_blocks(&opts, &state, 1);
    assert(g_monitor_blocks == 7);

    /* The -8 source monitor under digital decoding runs no detection, so a reset part-way through its block drops
       nothing, as before the tap existed, although the analog monitor above left the tap a session to set the
       collected samples aside in. */
    opts.analog_only = 0;
    assert(!dsd_analog_tone_detection_active(&opts));
    for (unsigned int i = 0; i < 500U; i++) {
        dsd_symbol_test_push_unsynced_analog_sample(&opts, &state, block[i]);
    }
    dsd_analog_rx_reset(&state);
    assert(dsd_analog_rx_block_straddles_boundary(&opts, &state) == 0);
    for (unsigned int i = 500U; i < 960U; i++) {
        dsd_symbol_test_push_unsynced_analog_sample(&opts, &state, block[i]);
    }
    assert(g_monitor_blocks == 8);
    opts.analog_only = 1;

    /* A retune that failed after the scanner had moved on (its tune timed out, the scanner went on to the row, and the
       front end then reported the failure) leaves the receiver on a channel other than the one the scanner shows:
       nothing plays until the scan's end retires the failure or a later retune lands, as no digital frame does. */
    feed_tone_blocks(&opts, &state, 1);
    const int played = g_monitor_blocks;
    const uint64_t failed = dsd_trunk_tuning_request_begin();
    dsd_trunk_tuning_request_mark_ready(failed);
    dsd_trunk_tuning_request_publish(failed, DSD_TRUNK_TUNE_RESULT_FAILED);
    assert(dsd_trunk_tuning_pending_request() == failed);
    clear_carrier_stamps(&state);
    feed_tone_blocks(&opts, &state, 2);
    assert(g_monitor_blocks == played);
    /* Nor does that channel's carrier hold the row the scanner shows, which would keep the -Y hangtime from ever
       running out and the scanner from making the retune that clears the failure. */
    assert(dsd_analog_rx_carrier_open_now(&opts, &state) == 0);
    assert(state.last_cc_sync_time == 0 && state.last_vc_sync_time == 0);
    dsd_trunk_tuning_retire_failed_requests();
    assert(dsd_trunk_tuning_pending_request() == 0U);
    feed_tone_blocks(&opts, &state, 1);
    assert(g_monitor_blocks == played + 1);
    assert(dsd_analog_rx_carrier_open_now(&opts, &state) == 1 && state.last_cc_sync_time != 0);
    dsd_trunk_tuning_requests_reset();
    dsd_udp_audio_hooks_set((dsd_udp_audio_hooks){0});
    install_fake_rtl_hooks(0);
    dsd_state_ext_free_all(&state);
}

/* Detection that starts part-way through a block -- the first nfm row of a scan that began in a digital mode, on PCM
 * input, where no receive-family switch empties the block -- has no word on the samples collected before it started:
 * they can be the channel before a retune it had no session to set aside. The monitor drops that block rather than play
 * them as the new row's, and plays from the next block on. */
static void
test_monitor_drops_the_block_detection_starts_in(void) {
    static dsd_opts opts;
    static dsd_state state;
    install_fake_rtl_hooks(0);
    init_analog_monitor_fixture(&opts, &state);
    opts.audio_out = 1;
    opts.audio_out_type = 8;
    dsd_udp_audio_hooks monitor = {0};
    monitor.blast_analog = count_monitor_block;
    dsd_udp_audio_hooks_set(monitor);
    dsd_trunk_tuning_requests_reset();
    g_monitor_blocks = 0;

    opts.analog_only = 0;
    float block[960];
    fill_tone_block(block, 960U, 100.0, 3000.0);
    for (unsigned int i = 0; i < 800U; i++) {
        dsd_symbol_test_push_unsynced_analog_sample(&opts, &state, block[i]);
    }
    assert(dsd_state_ext_get(&state, DSD_STATE_EXT_DSP_ANALOG_RX) == NULL);
    dsd_analog_rx_reset(&state);
    opts.analog_only = 1;
    for (unsigned int i = 800U; i < 960U; i++) {
        dsd_symbol_test_push_unsynced_analog_sample(&opts, &state, block[i]);
    }
    assert(state.analog_sample_counter == 0);
    assert(g_monitor_blocks == 0);
    feed_tone_blocks(&opts, &state, 1);
    assert(g_monitor_blocks == 1);

    /* Detection that starts on the block's first sample has nothing before it to drop. */
    opts.analog_only = 0;
    dsd_state_ext_free_all(&state);
    opts.analog_only = 1;
    for (unsigned int i = 0; i < 960U; i++) {
        dsd_symbol_test_push_unsynced_analog_sample(&opts, &state, block[i]);
    }
    assert(g_monitor_blocks == 2);
    dsd_udp_audio_hooks_set((dsd_udp_audio_hooks){0});
    dsd_state_ext_free_all(&state);
}

/* The AM monitor (issue #524) runs no tone detection, but the tap still keeps its carrier and its boundaries, as on the
 * FM monitor (issue #526): the -Y hold stamps on that carrier with audio_out = 0 (-o null, a muted UI) and stops once
 * the squelch has stayed closed past the hangover, nothing about a tone is logged, and the monitor drops the block a
 * retune lands in. So it does the block an nfm row's retune straddles when the blank row of the -fM session it lands on
 * puts the decoder on AM part-way through that block: the FM row's audio is not played as the AM row's. */
static void
test_am_monitor_keeps_its_carrier_and_boundaries(void) {
    static dsd_opts opts;
    static dsd_state state;
    install_fake_rtl_hooks(1);
    init_analog_monitor_fixture(&opts, &state);
    opts.audio_in_type = AUDIO_IN_RTL;
    set_monitor_kind(&opts, DSD_ANALOG_DEMOD_AM);
    opts.audio_out = 0;
    opts.audio_out_type = 8;
    dsd_udp_audio_hooks monitor = {0};
    monitor.blast_analog = count_monitor_block;
    dsd_udp_audio_hooks_set(monitor);
    dsd_trunk_tuning_requests_reset();
    g_monitor_blocks = 0;
    g_rx_tone_lines = 0;
    g_unusable_rate_warnings = 0;

    clear_carrier_stamps(&state);
    feed_tone_blocks(&opts, &state, 2);
    assert(state.analog_rx.carrier_open == 1 && dsd_analog_rx_carrier_open_now(&opts, &state) == 1);
    assert(rx_tone_publishes_no_tone(&state));
    assert(state.last_cc_sync_time != 0 && state.last_cc_sync_time_m > 0.0);
    assert(state.last_vc_sync_time != 0 && state.last_vc_sync_time_m > 0.0);
    assert(g_monitor_blocks == 0);

    /* The squelch closes (on RTL input the receiver power reads below it): the carrier holds through the 200 ms
       hangover, then stamps stop. */
    opts.rtl_squelch_level = 2.0;
    feed_tone_blocks(&opts, &state, 9);
    assert(state.analog_rx.carrier_open == 1);
    feed_tone_blocks(&opts, &state, 6);
    assert(state.analog_rx.carrier_open == 0 && dsd_analog_rx_carrier_open_now(&opts, &state) == 0);
    clear_carrier_stamps(&state);
    feed_tone_blocks(&opts, &state, 2);
    assert(state.last_cc_sync_time == 0 && state.last_vc_sync_time == 0);
    opts.rtl_squelch_level = 0.0;

    /* Played: a retune nobody announced (a new stream generation) drops the block it lands in, and the carrier it
       knew of is the old channel's until the tap reads the new one. */
    opts.audio_out = 1;
    feed_tone_blocks(&opts, &state, 2);
    assert(g_monitor_blocks == 2);
    g_fake_rtl_generation++;
    assert(dsd_analog_rx_carrier_open_now(&opts, &state) == 0);
    assert(dsd_analog_rx_block_straddles_boundary(&opts, &state) == 1);
    feed_tone_blocks(&opts, &state, 1);
    assert(g_monitor_blocks == 2);
    feed_tone_blocks(&opts, &state, 1);
    assert(g_monitor_blocks == 3 && dsd_analog_rx_carrier_open_now(&opts, &state) == 1);
    assert(g_rx_tone_lines == 0 && g_unusable_rate_warnings == 0);

    /* An nfm row's FM monitor on air... */
    set_monitor_kind(&opts, DSD_ANALOG_DEMOD_FM);
    feed_tone_blocks(&opts, &state, 2);
    const int played = g_monitor_blocks;
    /* ...retunes to a blank row, whose commit puts the decoder on AM part-way through a block. */
    float block[960];
    fill_tone_block(block, 960U, 100.0, 3000.0);
    for (unsigned int i = 0; i < 500U; i++) {
        dsd_symbol_test_push_unsynced_analog_sample(&opts, &state, block[i]);
    }
    dsd_trunk_tuning_generation_advance();
    set_monitor_kind(&opts, DSD_ANALOG_DEMOD_AM);
    for (unsigned int i = 500U; i < 960U; i++) {
        dsd_symbol_test_push_unsynced_analog_sample(&opts, &state, block[i]);
    }
    assert(g_monitor_blocks == played);
    feed_tone_blocks(&opts, &state, 1);
    assert(g_monitor_blocks == played + 1);
    assert(rx_tone_publishes_no_tone(&state) && dsd_analog_rx_carrier_open_now(&opts, &state) == 1);

    set_monitor_kind(&opts, DSD_ANALOG_DEMOD_FM);
    dsd_trunk_tuning_requests_reset();
    dsd_udp_audio_hooks_set((dsd_udp_audio_hooks){0});
    install_fake_rtl_hooks(0);
    dsd_state_ext_free_all(&state);
}

/* --- Issue #527: the CTCSS/DCS receive policy at the monitor's one sink --- */

/* What the UDP analog socket was handed: the blocks and their bytes. Both live sinks, the local stream and this socket,
   sit behind the same gate (symbol_unsynced_audio_allowed()), so what reaches the socket is what the stream plays. */
static unsigned char g_played[sizeof(short) * 64U * 960U];
static size_t g_played_len;

static void
capture_monitor_block(const dsd_opts* opts, dsd_state* state, size_t nsam, const void* data) {
    (void)opts;
    (void)state;
    g_monitor_blocks++;
    if (data && g_played_len + nsam <= sizeof(g_played)) {
        DSD_MEMCPY(g_played + g_played_len, data, nsam);
        g_played_len += nsam;
    }
}

static void
start_monitor_capture(dsd_opts* opts) {
    opts->audio_out = 1;
    opts->audio_out_type = 8;
    dsd_udp_audio_hooks monitor = {0};
    monitor.blast_analog = capture_monitor_block;
    dsd_udp_audio_hooks_set(monitor);
    g_monitor_blocks = 0;
    g_played_len = 0;
}

static void
set_tone_policy(dsd_opts* opts, int mode, const char* list) {
    opts->analog_tone_filter = mode;
    assert(dsd_tone_set_parse(list, &opts->analog_tone_set, NULL, 0) == 0);
}

/* Feed @p blocks 20 ms blocks of a @p hz tone through the unsynced finalize step. */
static void
feed_hz_blocks(dsd_opts* opts, dsd_state* state, int blocks, double hz) {
    float block[960];
    for (int b = 0; b < blocks; b++) {
        fill_tone_block(block, 960U, hz, 3000.0);
        assert(dsd_symbol_test_finalize_unsynced_analog_block(opts, state, block, 960U) == 960U);
    }
}

/* An allow list naming the tone on air: muted while it is checked, then played, and within the CTCSS lock target of
   400 ms. The carrier is scan activity from the first block played, never while it is checked, and the verdict is
   logged once. */
static void
test_tone_policy_allow_match_unmutes_after_the_lock(void) {
    static dsd_opts opts;
    static dsd_state state;
    install_fake_rtl_hooks(0);
    init_analog_monitor_fixture(&opts, &state);
    set_tone_policy(&opts, DSD_TONE_FILTER_ALLOW, "100.0/D023N");
    start_monitor_capture(&opts);
    g_tone_filter_lines = 0;
    g_tone_filter_allowed_100_lines = 0;
    int muted = 0;
    for (int b = 0; b < 40; b++) {
        clear_carrier_stamps(&state);
        const int played = g_monitor_blocks;
        feed_tone_blocks(&opts, &state, 1);
        if (g_monitor_blocks == played) {
            assert(state.analog_rx.gate == DSD_ANALOG_TONE_GATE_PENDING);
            /* Still being checked: no scan activity (issue #527), so a check its carrier ends leaves no tail. */
            assert(state.last_cc_sync_time == 0 && state.last_vc_sync_time == 0);
            assert(muted == b); /* muted only before the first block played */
            muted++;
        } else {
            assert(state.analog_rx.gate == DSD_ANALOG_TONE_GATE_ALLOWED);
            /* Allowed: scan activity, as any carrier the monitor passes. */
            assert(state.last_cc_sync_time != 0 && state.last_vc_sync_time != 0);
        }
    }
    assert(muted >= 1 && muted * 20 <= DSD_ANALOG_CTCSS_LOCK_P95_MS);
    assert(rx_tone_locked_on_100(&state) && state.analog_rx.gate_no_tone == 0);
    assert(g_tone_filter_lines == 1 && g_tone_filter_allowed_100_lines == 1);
    dsd_udp_audio_hooks_set((dsd_udp_audio_hooks){0});
    dsd_state_ext_free_all(&state);
}

/* An allow list that does not name the tone on air: never played, rejected once the tone is confirmed, and from then on
   no scan activity. The -6 raw WAV keeps every block: it is a capture ahead of every gate. */
static void
test_tone_policy_reject_mutes_every_sink_but_the_raw_wav(void) {
    char raw_path[DSD_TEST_PATH_MAX];
    static dsd_opts opts;
    static dsd_state state;
    install_fake_rtl_hooks(0);
    init_analog_monitor_fixture(&opts, &state);
    opts.wav_out_raw = open_raw_wav_out(raw_path, sizeof(raw_path), 48000);
    assert(opts.wav_out_raw != NULL);
    set_tone_policy(&opts, DSD_TONE_FILTER_ALLOW, "67.0");
    start_monitor_capture(&opts);
    feed_tone_blocks(&opts, &state, 30);
    assert(rx_tone_locked_on_100(&state) && state.analog_rx.gate == DSD_ANALOG_TONE_GATE_REJECTED);
    assert(g_monitor_blocks == 0);
    clear_carrier_stamps(&state);
    feed_tone_blocks(&opts, &state, 5);
    assert(state.last_cc_sync_time == 0 && state.last_vc_sync_time == 0 && g_monitor_blocks == 0);
    /* A block list naming it rejects it the same way. */
    set_tone_policy(&opts, DSD_TONE_FILTER_BLOCK, "100.0");
    feed_tone_blocks(&opts, &state, 25);
    assert(state.analog_rx.gate == DSD_ANALOG_TONE_GATE_REJECTED && g_monitor_blocks == 0);
    sf_close(opts.wav_out_raw);
    opts.wav_out_raw = NULL;
    SF_INFO info;
    DSD_MEMSET(&info, 0, sizeof(info));
    SNDFILE* wav = sf_open(raw_path, SFM_READ, &info);
    assert(wav != NULL);
    assert(info.frames == (sf_count_t)(60 * 960));
    sf_close(wav);
    (void)remove(raw_path);
    dsd_udp_audio_hooks_set((dsd_udp_audio_hooks){0});
    dsd_state_ext_free_all(&state);
}

/* No tone on air (a steady voice-band tone): an allow list keeps it muted through the window and rejects it as the
   window ends, never before; a block list lets it play from then on. */
static void
test_tone_policy_no_tone_decides_at_the_window(void) {
    static dsd_opts opts;
    static dsd_state state;
    const int window_blocks = DSD_ANALOG_TONE_WINDOW_MS / 20;
    for (int mode = DSD_TONE_FILTER_ALLOW; mode <= DSD_TONE_FILTER_BLOCK; mode++) {
        install_fake_rtl_hooks(0);
        init_analog_monitor_fixture(&opts, &state);
        set_tone_policy(&opts, mode, "100.0");
        start_monitor_capture(&opts);
        g_tone_filter_rejected_no_tone_lines = 0;
        /* The block that opens the window, then the window: checked, muted. */
        feed_hz_blocks(&opts, &state, window_blocks, 1000.0);
        assert(state.analog_rx.carrier_open == 1 && state.analog_rx.gate == DSD_ANALOG_TONE_GATE_PENDING);
        assert(g_monitor_blocks == 0);
        feed_hz_blocks(&opts, &state, 2, 1000.0);
        assert(state.analog_rx.gate_no_tone == 1);
        if (mode == DSD_TONE_FILTER_ALLOW) {
            assert(state.analog_rx.gate == DSD_ANALOG_TONE_GATE_REJECTED && g_monitor_blocks == 0);
            assert(g_tone_filter_rejected_no_tone_lines == 1);
        } else {
            assert(state.analog_rx.gate == DSD_ANALOG_TONE_GATE_ALLOWED && g_monitor_blocks >= 1);
        }
        dsd_udp_audio_hooks_set((dsd_udp_audio_hooks){0});
        dsd_state_ext_free_all(&state);
    }
}

/* Policy off is the monitor as it was: every block plays, byte for byte what a session with no list plays, a list
   left in place by `off` included; and a retune ends a reception, so its verdict never carries to the next channel. */
static void
test_tone_policy_off_is_byte_identical(void) {
    static dsd_opts opts;
    static dsd_state state;
    static unsigned char without[sizeof(g_played)];
    install_fake_rtl_hooks(0);
    init_analog_monitor_fixture(&opts, &state);
    start_monitor_capture(&opts);
    g_tone_phase = 0.0;
    feed_tone_blocks(&opts, &state, 20);
    assert(g_monitor_blocks == 20 && state.analog_rx.gate == DSD_ANALOG_TONE_GATE_OFF);
    const size_t without_len = g_played_len;
    DSD_MEMCPY(without, g_played, without_len);
    dsd_state_ext_free_all(&state);

    init_analog_monitor_fixture(&opts, &state);
    set_tone_policy(&opts, DSD_TONE_FILTER_OFF, "67.0/D023N");
    start_monitor_capture(&opts);
    g_tone_phase = 0.0;
    feed_tone_blocks(&opts, &state, 20);
    assert(g_monitor_blocks == 20 && state.analog_rx.gate == DSD_ANALOG_TONE_GATE_OFF);
    assert(g_played_len == without_len && memcmp(g_played, without, without_len) == 0);

    /* Allowed, then a retune: the new channel is checked again before a block of it plays. */
    set_tone_policy(&opts, DSD_TONE_FILTER_ALLOW, "100.0");
    feed_tone_blocks(&opts, &state, 30);
    assert(state.analog_rx.gate == DSD_ANALOG_TONE_GATE_ALLOWED);
    dsd_analog_rx_reset(&state);
    assert(state.analog_rx.gate == DSD_ANALOG_TONE_GATE_PENDING);
    const int played = g_monitor_blocks;
    feed_tone_blocks(&opts, &state, 3);
    assert(g_monitor_blocks == played && state.analog_rx.gate == DSD_ANALOG_TONE_GATE_PENDING);
    dsd_udp_audio_hooks_set((dsd_udp_audio_hooks){0});
    dsd_state_ext_free_all(&state);
}

/* The AM monitor and the -8 source monitor run no policy: a list in force there gates nothing. */
static void
test_tone_policy_only_on_the_fm_monitor(void) {
    static dsd_opts opts;
    static dsd_state state;
    install_fake_rtl_hooks(0);
    init_analog_monitor_fixture(&opts, &state);
    set_tone_policy(&opts, DSD_TONE_FILTER_ALLOW, "67.0");
    start_monitor_capture(&opts);
    opts.analog_only = 0; /* the -8 monitor under digital decoding */
    feed_tone_blocks(&opts, &state, 10);
    assert(g_monitor_blocks == 10 && dsd_analog_tone_gate_in_force(&opts, &state) == DSD_ANALOG_TONE_GATE_OFF);
    dsd_udp_audio_hooks_set((dsd_udp_audio_hooks){0});
    dsd_state_ext_free_all(&state);

    /* The AM monitor (issue #524): the tap keeps its carrier, which holds a scan row, but detects no tone, so the list
       judges nothing -- past the window every block still plays, and no verdict is published or logged. */
    install_fake_rtl_hooks(1);
    init_analog_monitor_fixture(&opts, &state);
    opts.audio_in_type = AUDIO_IN_RTL;
    set_monitor_kind(&opts, DSD_ANALOG_DEMOD_AM);
    set_tone_policy(&opts, DSD_TONE_FILTER_ALLOW, "67.0");
    start_monitor_capture(&opts);
    feed_tone_blocks(&opts, &state, 2);
    g_monitor_blocks = 0;
    g_tone_filter_lines = 0;
    const int blocks = (DSD_ANALOG_TONE_WINDOW_DCS_MS / 20) + 10;
    for (int b = 0; b < blocks; b++) {
        clear_carrier_stamps(&state);
        feed_tone_blocks(&opts, &state, 1);
        assert(state.analog_rx.carrier_open == 1 && state.last_cc_sync_time != 0);
        assert(state.analog_rx.gate == DSD_ANALOG_TONE_GATE_OFF && state.analog_rx.gate_no_tone == 0);
    }
    assert(g_monitor_blocks == blocks && g_tone_filter_lines == 0);
    assert(dsd_analog_tone_gate_in_force(&opts, &state) == DSD_ANALOG_TONE_GATE_OFF);
    dsd_udp_audio_hooks_set((dsd_udp_audio_hooks){0});
    dsd_state_ext_free_all(&state);
    install_fake_rtl_hooks(0);
}

/* A policy changed mid-reception (a config load, a scan row's own coming on air) judges it afresh, muted for a check
   of its own, and says nothing of a tone lost, since none was; an allowed tone that is lost still says so. */
static void
test_tone_policy_change_is_no_tone_lost(void) {
    static dsd_opts opts;
    static dsd_state state;
    const int window_blocks = DSD_ANALOG_TONE_WINDOW_MS / 20;
    install_fake_rtl_hooks(0);
    init_analog_monitor_fixture(&opts, &state);
    set_tone_policy(&opts, DSD_TONE_FILTER_BLOCK, "67.0");
    start_monitor_capture(&opts);
    g_tone_filter_lines = 0;
    g_tone_filter_allowed_no_tone_lines = 0;
    g_tone_filter_pending_lost_lines = 0;
    feed_hz_blocks(&opts, &state, window_blocks + 2, 1000.0);
    assert(state.analog_rx.gate == DSD_ANALOG_TONE_GATE_ALLOWED && state.analog_rx.gate_no_tone == 1);
    assert(g_tone_filter_allowed_no_tone_lines == 1);

    set_tone_policy(&opts, DSD_TONE_FILTER_BLOCK, "67.0/71.9");
    const int played = g_monitor_blocks;
    feed_hz_blocks(&opts, &state, window_blocks - 1, 1000.0);
    assert(state.analog_rx.gate == DSD_ANALOG_TONE_GATE_PENDING && g_monitor_blocks == played);
    feed_hz_blocks(&opts, &state, 2, 1000.0);
    assert(state.analog_rx.gate == DSD_ANALOG_TONE_GATE_ALLOWED && g_monitor_blocks > played);
    assert(g_tone_filter_allowed_no_tone_lines == 2 && g_tone_filter_pending_lost_lines == 0);
    assert(g_tone_filter_lines == 2);

    /* Allowed on a listed tone, then the tone goes while the carrier stays: that check is a tone lost. */
    set_tone_policy(&opts, DSD_TONE_FILTER_ALLOW, "100.0");
    feed_tone_blocks(&opts, &state, 30);
    assert(state.analog_rx.gate == DSD_ANALOG_TONE_GATE_ALLOWED && g_tone_filter_pending_lost_lines == 0);
    int lost_after = -1;
    for (int b = 0; b < DSD_ANALOG_CTCSS_LOSS_CEILING_MS / 20 + 5 && lost_after < 0; b++) {
        feed_hz_blocks(&opts, &state, 1, 1000.0);
        if (state.analog_rx.gate == DSD_ANALOG_TONE_GATE_PENDING) {
            lost_after = b;
        }
    }
    assert(lost_after >= 0 && g_tone_filter_pending_lost_lines == 1);
    dsd_udp_audio_hooks_set((dsd_udp_audio_hooks){0});
    dsd_state_ext_free_all(&state);
}

/* A reception rejected for want of a tone that then carries a tone the list does not pass stays muted, and the
   rejection names that tone from then on: in the log, and in the published reason the frontends word. */
static void
test_tone_policy_no_tone_rejection_names_a_later_tone(void) {
    static dsd_opts opts;
    static dsd_state state;
    const int window_blocks = DSD_ANALOG_TONE_WINDOW_MS / 20;
    install_fake_rtl_hooks(0);
    init_analog_monitor_fixture(&opts, &state);
    set_tone_policy(&opts, DSD_TONE_FILTER_ALLOW, "67.0");
    start_monitor_capture(&opts);
    g_tone_filter_lines = 0;
    g_tone_filter_rejected_no_tone_lines = 0;
    g_tone_filter_rejected_100_lines = 0;
    feed_hz_blocks(&opts, &state, window_blocks + 2, 1000.0);
    assert(state.analog_rx.gate == DSD_ANALOG_TONE_GATE_REJECTED && state.analog_rx.gate_no_tone == 1);
    assert(g_tone_filter_rejected_no_tone_lines == 1);
    feed_tone_blocks(&opts, &state, 30);
    assert(rx_tone_locked_on_100(&state));
    assert(state.analog_rx.gate == DSD_ANALOG_TONE_GATE_REJECTED && state.analog_rx.gate_no_tone == 0);
    assert(g_tone_filter_rejected_100_lines == 1 && g_tone_filter_lines == 2 && g_monitor_blocks == 0);
    dsd_udp_audio_hooks_set((dsd_udp_audio_hooks){0});
    dsd_state_ext_free_all(&state);
}

/* Feed 20 ms blocks of digital silence until the tap's carrier closes (its 200 ms hangover run out), asserting the
   verdict @p gate stands on the carrier until then and no end of a rejected reception is published meanwhile. */
static void
feed_until_carrier_closes(dsd_opts* opts, dsd_state* state, int gate) {
    for (int blocks = 0; state->analog_rx.carrier_open; blocks++) {
        assert(state->analog_rx.gate == gate && state->analog_rx.gate_rejected_ended == 0);
        assert(blocks <= (DSD_ANALOG_CARRIER_HANGOVER_MS / 20) + 1);
        feed_blocks_at(opts, state, 1, 0.0);
    }
}

/* Traffic the policy rejected outlives its carrier for the scanners (issue #527): once the hangover has run out under
   a rejection the verdict is back to checking, with no carrier, but gate_rejected_ended says the reception ended
   rejected until the next carrier opens a reception of its own, so a scanner whose pass comes after it ended still
   moves on. A reception that ended passing leaves nothing, and a retune, a policy change or a paused input's next
   carrier forget it. */
static void
test_tone_policy_rejection_outlives_its_carrier(void) {
    static dsd_opts opts;
    static dsd_state state;
    install_fake_rtl_hooks(0);
    init_analog_monitor_fixture(&opts, &state);
    set_tone_policy(&opts, DSD_TONE_FILTER_ALLOW, "67.0");
    start_monitor_capture(&opts);
    feed_tone_blocks(&opts, &state, 30);
    assert(state.analog_rx.gate == DSD_ANALOG_TONE_GATE_REJECTED);
    feed_until_carrier_closes(&opts, &state, DSD_ANALOG_TONE_GATE_REJECTED);
    assert(state.analog_rx.gate == DSD_ANALOG_TONE_GATE_PENDING && state.analog_rx.gate_rejected_ended == 1);
    assert(dsd_analog_rx_rejection_ended_now(&opts, &state) == 1);
    /* It lasts through the quiet, and nothing plays ... */
    feed_blocks_at(&opts, &state, 50, 0.0);
    assert(state.analog_rx.gate_rejected_ended == 1 && g_monitor_blocks == 0);
    /* ... until the next carrier opens a reception of its own, checked afresh. */
    feed_tone_blocks(&opts, &state, 1);
    assert(state.analog_rx.carrier_open == 1 && state.analog_rx.gate == DSD_ANALOG_TONE_GATE_PENDING);
    assert(state.analog_rx.gate_rejected_ended == 0 && dsd_analog_rx_rejection_ended_now(&opts, &state) == 0);

    /* That one passes, and ends passing: nothing is left behind. */
    set_tone_policy(&opts, DSD_TONE_FILTER_ALLOW, "100.0");
    feed_tone_blocks(&opts, &state, 30);
    assert(state.analog_rx.gate == DSD_ANALOG_TONE_GATE_ALLOWED);
    feed_until_carrier_closes(&opts, &state, DSD_ANALOG_TONE_GATE_ALLOWED);
    assert(state.analog_rx.gate_rejected_ended == 0);

    /* A retune forgets a rejected reception that ended, as it forgets the carrier. */
    set_tone_policy(&opts, DSD_TONE_FILTER_ALLOW, "67.0");
    feed_tone_blocks(&opts, &state, 30);
    feed_until_carrier_closes(&opts, &state, DSD_ANALOG_TONE_GATE_REJECTED);
    assert(state.analog_rx.gate_rejected_ended == 1);
    dsd_analog_rx_reset(&state);
    assert(state.analog_rx.gate_rejected_ended == 0 && dsd_analog_rx_rejection_ended_now(&opts, &state) == 0);
    feed_blocks_at(&opts, &state, 3, 0.0);
    assert(state.analog_rx.gate_rejected_ended == 0);

    /* So does a policy change: the new policy judged nothing. */
    feed_tone_blocks(&opts, &state, 30);
    feed_until_carrier_closes(&opts, &state, DSD_ANALOG_TONE_GATE_REJECTED);
    assert(state.analog_rx.gate_rejected_ended == 1);
    set_tone_policy(&opts, DSD_TONE_FILTER_ALLOW, "67.0/71.9");
    feed_blocks_at(&opts, &state, 1, 0.0);
    assert(state.analog_rx.gate_rejected_ended == 0);

    /* Off the FM monitor detection stops, and with it the policy: nothing is in force to have rejected anything. */
    set_tone_policy(&opts, DSD_TONE_FILTER_ALLOW, "67.0");
    feed_tone_blocks(&opts, &state, 30);
    feed_until_carrier_closes(&opts, &state, DSD_ANALOG_TONE_GATE_REJECTED);
    opts.analog_only = 0;
    assert(dsd_analog_rx_rejection_ended_now(&opts, &state) == 0);
    opts.analog_only = 1;
    dsd_udp_audio_hooks_set((dsd_udp_audio_hooks){0});
    dsd_state_ext_free_all(&state);

    /* An input that pauses ends its reception as the hangover does: the read after the pause, which the tap drops,
       says a rejected reception ended; the carrier that follows opens a new one. */
    install_fake_rtl_hooks(0);
    init_analog_monitor_fixture(&opts, &state);
    opts.audio_in_type = AUDIO_IN_UDP;
    set_tone_policy(&opts, DSD_TONE_FILTER_ALLOW, "67.0");
    dsd_analog_rx_test_set_clock(fake_now_ms);
    g_fake_now_ms = 200000U;
    for (int b = 0; b < 30; b++) {
        feed_stream_block(&opts, &state, 100.0);
    }
    assert(state.analog_rx.gate == DSD_ANALOG_TONE_GATE_REJECTED && state.analog_rx.gate_rejected_ended == 0);
    g_fake_now_ms += 1000U;
    feed_stream_block(&opts, &state, 100.0);
    assert(state.analog_rx.carrier_open == 0 && state.analog_rx.gate_rejected_ended == 1);
    feed_stream_block(&opts, &state, 100.0);
    assert(state.analog_rx.carrier_open == 1 && state.analog_rx.gate == DSD_ANALOG_TONE_GATE_PENDING);
    assert(state.analog_rx.gate_rejected_ended == 0);
    dsd_analog_rx_test_set_clock(NULL);
    dsd_state_ext_free_all(&state);
}

/* A carrier still being checked is no scan activity (issue #527): only blocks under OFF or ALLOWED stamp the -Y
   hangtime and voice anchors. Short no-tone bursts under an allow list -- kerchunks, noise -- each end before the
   window and before any verdict, and leave no stamp, no played block and no rejection behind them, so they cannot hold
   a scanner on a muted row; each is a check of its own. A block list's no-tone traffic stamps from the block its window
   passes it, and an allowed tone lost under an allow list stamps nothing while it is checked again. */
static void
test_tone_policy_check_is_no_scan_activity(void) {
    static dsd_opts opts;
    static dsd_state state;
    const int window_blocks = DSD_ANALOG_TONE_WINDOW_MS / 20;
    install_fake_rtl_hooks(0);
    init_analog_monitor_fixture(&opts, &state);
    set_tone_policy(&opts, DSD_TONE_FILTER_ALLOW, "100.0");
    start_monitor_capture(&opts);
    clear_carrier_stamps(&state);
    for (int burst = 0; burst < 3; burst++) {
        feed_hz_blocks(&opts, &state, window_blocks / 2, 1000.0);
        assert(state.analog_rx.carrier_open == 1 && state.analog_rx.gate == DSD_ANALOG_TONE_GATE_PENDING);
        feed_until_carrier_closes(&opts, &state, DSD_ANALOG_TONE_GATE_PENDING);
        assert(state.analog_rx.gate == DSD_ANALOG_TONE_GATE_PENDING && state.analog_rx.gate_rejected_ended == 0);
        assert(state.last_cc_sync_time == 0 && state.last_vc_sync_time == 0 && g_monitor_blocks == 0);
    }

    /* A block list: checked, no stamp; passed for want of a tone once the window ends, stamped from that block. */
    set_tone_policy(&opts, DSD_TONE_FILTER_BLOCK, "100.0");
    int stamped_from = -1;
    for (int b = 0; b < window_blocks + 2; b++) {
        clear_carrier_stamps(&state);
        feed_hz_blocks(&opts, &state, 1, 1000.0);
        const int passed = state.analog_rx.gate == DSD_ANALOG_TONE_GATE_ALLOWED;
        assert(passed || state.analog_rx.gate == DSD_ANALOG_TONE_GATE_PENDING);
        assert((state.last_cc_sync_time != 0) == passed && (state.last_vc_sync_time != 0) == passed);
        if (passed && stamped_from < 0) {
            stamped_from = b;
        }
    }
    assert(stamped_from >= window_blocks && state.analog_rx.gate_no_tone == 1 && g_monitor_blocks > 0);
    feed_until_carrier_closes(&opts, &state, DSD_ANALOG_TONE_GATE_ALLOWED);

    /* An allow list: the allowed tone stamps; once it is lost the traffic is checked again, and stamps nothing. */
    set_tone_policy(&opts, DSD_TONE_FILTER_ALLOW, "100.0");
    feed_tone_blocks(&opts, &state, 30);
    assert(state.analog_rx.gate == DSD_ANALOG_TONE_GATE_ALLOWED && state.last_cc_sync_time != 0);
    for (int b = 0; b < DSD_ANALOG_CTCSS_LOSS_CEILING_MS / 20 + 5; b++) {
        feed_hz_blocks(&opts, &state, 1, 1000.0);
        if (state.analog_rx.gate == DSD_ANALOG_TONE_GATE_PENDING) {
            break;
        }
    }
    assert(state.analog_rx.gate == DSD_ANALOG_TONE_GATE_PENDING);
    clear_carrier_stamps(&state);
    feed_hz_blocks(&opts, &state, 5, 1000.0);
    assert(state.analog_rx.gate == DSD_ANALOG_TONE_GATE_PENDING);
    assert(state.last_cc_sync_time == 0 && state.last_vc_sync_time == 0);
    dsd_udp_audio_hooks_set((dsd_udp_audio_hooks){0});
    dsd_state_ext_free_all(&state);
}

/* One 20 ms block through the unsynced finalize step: whether the sink played it (@p want_played), whether the monitor's
   audio chain got it as reception to learn from (DSD_ANALOG_AUDIO_LEARN, @p want_learn), and whether it got
   DSD_ANALOG_AUDIO_DISCARD (@p want_discard; the sink never asks for DSD_ANALOG_AUDIO_RESET: the chain starts over at
   a new reception by itself). */
static void
expect_chain_block(dsd_opts* opts, dsd_state* state, int want_played, int want_learn, int want_discard) {
    const int played_before = g_monitor_blocks;
    const int calls_before = g_chain_calls;
    feed_tone_blocks(opts, state, 1);
    const int played = g_monitor_blocks > played_before;
    assert(g_chain_calls == calls_before + 1);
    assert(played == want_played);
    assert(((g_chain_last_flags & DSD_ANALOG_AUDIO_LEARN) != 0U) == want_learn);
    assert(((g_chain_last_flags & DSD_ANALOG_AUDIO_DISCARD) != 0U) == want_discard);
    assert((g_chain_last_flags & DSD_ANALOG_AUDIO_RESET) == 0U);
}

/* Issue #518: the monitor's gain stage learns from the qualified reception, not from what plays. The chain gets the
   LEARN flag for a block on an open squelch with no digital carrier, no retune unresolved and the tone policy passing,
   and not for one the squelch, a retune or the tone policy holds back. The output switches -- audio out (-o null or a
   muted UI), the monitor switch and -P -- play or record the block or not, but never change what the AGC learns, so a
   recording plays at the same level whatever they say (B1/B2). The chain gets DISCARD for a block that straddles a
   retune, whose samples are partly the old channel's. It always gets the raw block (the tap reads it first,
   test_rx_tone_tap_reads_raw_block_before_voice_filters) with its source and rate. */
static void
test_chain_learns_from_reception_not_output(void) {
    static dsd_opts opts;
    static dsd_state state;
    install_fake_rtl_hooks(1);
    init_analog_monitor_fixture(&opts, &state);
    opts.audio_in_type = AUDIO_IN_RTL;
    start_monitor_capture(&opts);
    dsd_trunk_tuning_requests_reset();

    expect_chain_block(&opts, &state, 1, 1, 0);
    assert(g_chain_last_rate_hz == 48000);
#ifdef USE_RADIO
    /* (A build without radio support has no RTL input, and treats every input as PCM.) */
    assert(g_chain_last_source == DSD_ANALOG_AUDIO_SOURCE_RTL_MONITOR);
#endif
    /* The squelch closed over the block (the RTL path reads its power with the sample: held at 1.0 here). */
    opts.rtl_squelch_level = 2.0;
    expect_chain_block(&opts, &state, 0, 0, 0);
    opts.rtl_squelch_level = 0.0;
    expect_chain_block(&opts, &state, 1, 1, 0);
    /* Output off (-o null or a muted UI), with and without -P, and the monitor switch off: nothing plays, and the AGC
       learns all the same. */
    opts.audio_out = 0;
    expect_chain_block(&opts, &state, 0, 1, 0);
    opts.dmr_stereo_wav = 1;
    expect_chain_block(&opts, &state, 0, 1, 0);
    opts.dmr_stereo_wav = 0;
    opts.audio_out = 1;
    opts.monitor_input_audio = 0;
    expect_chain_block(&opts, &state, 0, 1, 0);
    opts.monitor_input_audio = 1;
    /* Digital sync flagged: no reception to learn from. */
    state.carrier = 1;
    expect_chain_block(&opts, &state, 0, 0, 0);
    state.carrier = 0;
    expect_chain_block(&opts, &state, 1, 1, 0);
    /* A retune in flight, then landed: the block that straddles its completion is dropped from the chain. */
    const uint64_t request = dsd_trunk_tuning_request_begin();
    expect_chain_block(&opts, &state, 0, 0, 0);
    dsd_trunk_tuning_request_complete(request, DSD_TRUNK_TUNE_RESULT_OK);
    expect_chain_block(&opts, &state, 0, 0, 1);
    expect_chain_block(&opts, &state, 1, 1, 0);
    /* A retune nobody announced (a new stream generation): the same. */
    g_fake_rtl_generation++;
    expect_chain_block(&opts, &state, 0, 0, 1);
    expect_chain_block(&opts, &state, 1, 1, 0);
    dsd_trunk_tuning_requests_reset();

    /* PCM input: the PCM source at the input's rate; the tone policy still checking holds the AGC too. */
    install_fake_rtl_hooks(0);
    opts.audio_in_type = AUDIO_IN_WAV;
    opts.wav_sample_rate = 48000;
    /* The switch of input is a boundary the tap reads as a new reception: that block is dropped from the chain too. */
    expect_chain_block(&opts, &state, 0, 0, 1);
    expect_chain_block(&opts, &state, 1, 1, 0);
    assert(g_chain_last_source == DSD_ANALOG_AUDIO_SOURCE_PCM16 && g_chain_last_rate_hz == 48000);
    set_tone_policy(&opts, DSD_TONE_FILTER_ALLOW, "100.0");
    expect_chain_block(&opts, &state, 0, 0, 0);
    assert(state.analog_rx.gate == DSD_ANALOG_TONE_GATE_PENDING);
    opts.analog_tone_filter = DSD_TONE_FILTER_OFF;
    dsd_udp_audio_hooks_set((dsd_udp_audio_hooks){0});
    dsd_state_ext_free_all(&state);
}

/* One 20 ms block of @p value through the unsynced finalize step with the auto squelch's flags: open over [0, @p open1),
   closed to @p reopen, open to the end. */
static void
feed_flagged_block(dsd_opts* opts, dsd_state* state, float value, unsigned int open1, unsigned int reopen) {
    float block[960];
    uint8_t flags[960];
    for (unsigned int i = 0; i < 960U; i++) {
        block[i] = value;
        flags[i] = (i >= open1 && i < reopen) ? (uint8_t)DSD_SQUELCH_FLAG_CLOSED : (uint8_t)0U;
    }
    g_chain_runs = 0;
    assert(dsd_symbol_test_finalize_unsynced_analog_block_flags(opts, state, block, flags, 960U) == 960U);
}

/* Issue #518 follow-up: under the auto squelch each RTL monitor sample carries its gate. The level comparison is off
   (the level here would close it), the audio chain gets each run of heard and unheard samples with its own playing flag
   (the AGC adapts to exactly what is heard and rolls back at the close), the sink ramps each sample in (5 ms) and out
   (10 ms) after the chain, so a closed stretch is exact silence, and a block with nothing heard is not written. The
   tap's carrier follows the flags, so a silent carrier holds the scan row, which the level squelch's energy floor
   would not. */
static void
test_auto_squelch_gates_each_sample(void) {
    static dsd_opts opts;
    static dsd_state state;
    install_fake_rtl_hooks(1);
    init_analog_monitor_fixture(&opts, &state);
    opts.audio_in_type = AUDIO_IN_RTL;
    opts.rtl_squelch_mode = DSD_SQUELCH_MODE_AUTO;
    opts.rtl_squelch_margin_db = 10;
    opts.rtl_squelch_level = 2.0; /* above rtl_pwr: the level squelch would close */
    g_chain_removes_tone = 0;
    start_monitor_capture(&opts);
    dsd_trunk_tuning_requests_reset();

    /* Open, closed past the release, open again. */
    feed_flagged_block(&opts, &state, 1000.0f, 200U, 900U);
    assert(g_monitor_blocks == 1 && g_played_len == 960U * sizeof(short));
    assert(g_chain_runs == 3);
    assert(g_chain_run_len[0] == 200U && g_chain_run_flags[0] == DSD_ANALOG_AUDIO_LEARN);
    assert(g_chain_run_len[1] == 700U && g_chain_run_flags[1] == 0U);
    assert(g_chain_run_len[2] == 60U && g_chain_run_flags[2] == DSD_ANALOG_AUDIO_LEARN);
    short out[960];
    DSD_MEMCPY(out, g_played, sizeof out);
    /* 5 ms up: 240 samples at 48 kHz; 10 ms down: 480. */
    assert(out[0] > 0 && out[0] < 10 && out[100] > 400 && out[100] < 430 && out[199] > 820 && out[199] < 840);
    for (unsigned int i = 200U + 480U; i < 900U; i++) {
        assert(out[i] == 0);
    }
    assert(out[300] > 0 && out[300] < 830);
    assert(out[959] > 240 && out[959] < 260);

    /* Closed throughout: the release tail is written once, then nothing. */
    feed_flagged_block(&opts, &state, 1000.0f, 0U, 960U);
    assert(g_monitor_blocks == 2 && g_chain_runs == 1 && g_chain_run_flags[0] == 0U);
    feed_flagged_block(&opts, &state, 1000.0f, 0U, 960U);
    assert(g_monitor_blocks == 2);

    /* Several transitions inside one block: one run each. */
    float block[960];
    uint8_t flags[960];
    for (unsigned int i = 0; i < 960U; i++) {
        block[i] = 500.0f;
        flags[i] = ((i / 100U) % 2U) ? (uint8_t)DSD_SQUELCH_FLAG_CLOSED : (uint8_t)0U;
    }
    g_chain_runs = 0;
    assert(dsd_symbol_test_finalize_unsynced_analog_block_flags(&opts, &state, block, flags, 960U) == 960U);
    assert(g_chain_runs == 10);
    for (int r = 0; r < 10; r++) {
        assert(g_chain_run_flags[r] == ((r % 2) ? 0U : DSD_ANALOG_AUDIO_LEARN));
    }

    /* Through the sample path the symbol reader takes: each sample's flag goes into the block with it. */
    g_chain_runs = 0;
    for (unsigned int i = 0; i < 960U; i++) {
        dsd_symbol_test_push_unsynced_analog_sample_flag(&opts, &state, 700.0f,
                                                         i < 480U ? (uint8_t)0U : (uint8_t)DSD_SQUELCH_FLAG_CLOSED);
    }
    assert(g_chain_runs == 2 && g_chain_run_len[0] == 480U && g_chain_run_flags[0] == DSD_ANALOG_AUDIO_LEARN);
    assert(g_chain_run_len[1] == 480U && g_chain_run_flags[1] == 0U);

    /* The block gate wins over the per-sample one: a block it rejects (digital sync here; a muted output, a retune
       still landing and the tone policy alike) plays nothing, not even the fade out of the open block before it. */
    feed_flagged_block(&opts, &state, 1000.0f, 960U, 960U);
    const int written_open = g_monitor_blocks;
    state.carrier = 1;
    feed_flagged_block(&opts, &state, 1000.0f, 960U, 960U);
    assert(g_monitor_blocks == written_open);
    state.carrier = 0;
    /* After it the gate opens from silence: the 5 ms ramp, not the old gain. */
    feed_flagged_block(&opts, &state, 1000.0f, 960U, 960U);
    assert(g_monitor_blocks == written_open + 1);
    DSD_MEMCPY(out, g_played, sizeof out);
    assert(out[0] > 0 && out[0] < 10);

    /* Closed past the hangover, so nothing before carries over: then a silent carrier, zero audio with every sample
       open. The tap holds the row on it. */
    for (int b = 0; b < 15; b++) {
        feed_flagged_block(&opts, &state, 0.0f, 0U, 960U);
    }
    assert(state.analog_rx.carrier_open == 0);
    clear_carrier_stamps(&state);
    feed_flagged_block(&opts, &state, 0.0f, 960U, 960U);
    feed_flagged_block(&opts, &state, 0.0f, 960U, 960U);
    assert(state.analog_rx.carrier_open == 1);
    assert(state.last_vc_sync_time != 0 && state.last_cc_sync_time != 0);
    /* Closed long past the hangover: the carrier goes, and stamps stop. */
    for (int b = 0; b < 15; b++) {
        feed_flagged_block(&opts, &state, 0.0f, 0U, 960U);
    }
    assert(state.analog_rx.carrier_open == 0);
    clear_carrier_stamps(&state);
    feed_flagged_block(&opts, &state, 0.0f, 0U, 960U);
    assert(state.last_vc_sync_time == 0 && state.last_cc_sync_time == 0);

    /* Under the level squelch the same silent block is no carrier (its energy floor), and the flags mean nothing. */
    opts.rtl_squelch_mode = DSD_SQUELCH_MODE_LEVEL;
    opts.rtl_squelch_level = 0.0;
    feed_flagged_block(&opts, &state, 0.0f, 960U, 960U);
    feed_flagged_block(&opts, &state, 0.0f, 960U, 960U);
    assert(state.analog_rx.carrier_open == 0);
    const int blocks = g_monitor_blocks;
    feed_flagged_block(&opts, &state, 1000.0f, 0U, 960U);
    assert(g_monitor_blocks == blocks + 1 && g_chain_runs == 1 && g_chain_run_flags[0] == DSD_ANALOG_AUDIO_LEARN);

    /* AUTO on PCM input resolves to off: no per-sample gate, and the level comparison is off too. */
    opts.rtl_squelch_mode = DSD_SQUELCH_MODE_AUTO;
    opts.rtl_squelch_level = 2.0;
    install_fake_rtl_hooks(0);
    opts.audio_in_type = AUDIO_IN_WAV;
    feed_flagged_block(&opts, &state, 1000.0f, 0U, 960U); /* the switch of input: a new reception, dropped */
    const int pcm_blocks = g_monitor_blocks;
    feed_flagged_block(&opts, &state, 1000.0f, 0U, 960U);
    assert(g_monitor_blocks == pcm_blocks + 1 && g_chain_runs == 1);
    opts.rtl_squelch_mode = DSD_SQUELCH_MODE_LEVEL;
    g_chain_removes_tone = 1;
    dsd_udp_audio_hooks_set((dsd_udp_audio_hooks){0});
    dsd_state_ext_free_all(&state);
}

/* Issue #637: a block the speaker does not play but -P records (the output muted, a transmission on air) runs the sink
   gate for the recording, so the gate's gain is already up when the speaker opens mid-transmission. The speaker then
   ramps in over 5 ms of its own instead of starting at full level; once open it plays at the gate's gain. */
static void
test_speaker_ramps_in_after_recording_only_blocks(void) {
    static dsd_opts opts;
    static dsd_state state;
    install_fake_rtl_hooks(1);
    init_analog_monitor_fixture(&opts, &state);
    opts.audio_in_type = AUDIO_IN_RTL;
    opts.rtl_squelch_mode = DSD_SQUELCH_MODE_AUTO;
    opts.rtl_squelch_margin_db = 10;
    opts.rtl_squelch_level = 2.0;
    g_chain_removes_tone = 0;
    start_monitor_capture(&opts);
    dsd_trunk_tuning_requests_reset();

    feed_flagged_block(&opts, &state, 1000.0f, 960U, 960U);
    feed_flagged_block(&opts, &state, 1000.0f, 960U, 960U);
    assert(state.analog_rx.carrier_open == 1);
    opts.dmr_stereo_wav = 1;
    opts.audio_out = 0;
    const int muted_blocks = g_monitor_blocks;
    feed_flagged_block(&opts, &state, 1000.0f, 960U, 960U);
    feed_flagged_block(&opts, &state, 1000.0f, 960U, 960U);
    assert(g_monitor_blocks == muted_blocks);
    opts.audio_out = 1;
    g_played_len = 0;
    feed_flagged_block(&opts, &state, 1000.0f, 960U, 960U);
    assert(g_monitor_blocks == muted_blocks + 1 && g_played_len == 960U * sizeof(short));
    short out[960];
    DSD_MEMCPY(out, g_played, sizeof out);
    assert(out[0] > 0 && out[0] < 10);
    assert(out[100] > 400 && out[100] < 430);
    assert(out[959] > 990);
    g_played_len = 0;
    feed_flagged_block(&opts, &state, 1000.0f, 960U, 960U);
    DSD_MEMCPY(out, g_played, sizeof out);
    assert(out[0] > 990);
    opts.dmr_stereo_wav = 0;
    g_chain_removes_tone = 1;
    dsd_udp_audio_hooks_set((dsd_udp_audio_hooks){0});
    dsd_state_ext_free_all(&state);
}

/* Issue #574: the analog monitor stamps audible audio for a block of analog reception it writes to its sink: on the
   FM or AM monitor (never the -8 source monitor during digital decoding), with the tap's carrier open and the tone
   policy passing it, and under the auto squelch with at least one sample its own gate hears -- whatever the audio's
   level, so an unmodulated carrier counts and the fade-out written after the gate closes does not. Only a sink that
   takes the block counts: the local stream while open, UDP, or the raw fd in the analog-only modes (issue #659); never
   the null output. */
static int g_monitor_stamp_failures = 0;

static void
monitor_stamp_expect(int written, int want_written, int want_stamp, const char* what) {
    uint64_t stamp = 0U;
    dsd_audio_activity_read(&stamp, NULL);
    const int stamped = stamp != 0U;
    if (written != want_written || stamped != want_stamp) {
        DSD_FPRINTF(stderr, "FAIL: monitor %s: written %d want %d, stamp %d want %d\n", what, written, want_written,
                    stamped, want_stamp);
        g_monitor_stamp_failures++;
    }
}

static void
monitor_tone_block_expect(dsd_opts* opts, dsd_state* state, int want_written, int want_stamp, const char* what) {
    const int before = g_monitor_blocks;
    dsd_audio_activity_reset();
    feed_tone_blocks(opts, state, 1);
    monitor_stamp_expect(g_monitor_blocks - before, want_written, want_stamp, what);
}

static void
monitor_flagged_block_expect(dsd_opts* opts, dsd_state* state, float value, unsigned int open1, unsigned int reopen,
                             int want_written, int want_stamp, const char* what) {
    const int before = g_monitor_blocks;
    dsd_audio_activity_reset();
    feed_flagged_block(opts, state, value, open1, reopen);
    monitor_stamp_expect(g_monitor_blocks - before, want_written, want_stamp, what);
}

static void
test_monitor_stamps_analog_reception(void) {
    static dsd_opts opts;
    static dsd_state state;
    dsd_audio_activity_arm();
    g_monitor_stamp_failures = 0;

    /* The FM monitor on an RTL stream under the level squelch (the receiver power held at 1.0). */
    install_fake_rtl_hooks(1);
    init_analog_monitor_fixture(&opts, &state);
    opts.audio_in_type = AUDIO_IN_RTL;
    start_monitor_capture(&opts);
    dsd_trunk_tuning_requests_reset();
    monitor_tone_block_expect(&opts, &state, 1, 1, "fm carrier");
    opts.rtl_squelch_level = 2.0;
    monitor_tone_block_expect(&opts, &state, 0, 0, "level squelch closed");
    opts.rtl_squelch_level = 0.0;
    monitor_tone_block_expect(&opts, &state, 1, 1, "level squelch open again");
    state.scan_y_opening_stay = 1U; /* before a typed scan's first row (issue #1195) it plays, and stamps, as ever */
    monitor_tone_block_expect(&opts, &state, 1, 1, "opening stay");
    state.scan_y_opening_stay = 0U;
    opts.audio_out = 0;
    monitor_tone_block_expect(&opts, &state, 0, 0, "output muted");
    opts.audio_out = 1;
    {
        /* Issue #659: in the analog-only modes the monitor writes the -o - descriptor, at the sink rate (48 kHz mono
           s16): the block reaches no UDP socket, but it plays, so it stamps. The -8 source monitor during digital
           decoding writes nothing there. */
        char raw_path[DSD_TEST_PATH_MAX];
        const int raw_fd = dsd_test_mkstemp(raw_path, sizeof(raw_path), "dsdneo_monitor_fd");
        assert(raw_fd >= 0);
        dsd_audio_sink_fd_reset();
        opts.audio_out_type = 1;
        opts.audio_out_fd = raw_fd;
        monitor_tone_block_expect(&opts, &state, 0, 1, "raw fd output in the analog-only mode");
        dsd_stat_t st;
        DSD_MEMSET(&st, 0, sizeof(st));
        assert(dsd_fstat(raw_fd, &st) == 0);
        const long long fm_bytes = (long long)st.st_size;
        if (fm_bytes != 960LL * (long long)sizeof(short)) {
            DSD_FPRINTF(stderr, "FAIL: monitor raw fd: %lld bytes, want one 48 kHz block (1920)\n", fm_bytes);
            g_monitor_stamp_failures++;
        }
        opts.analog_only = 0;
        monitor_tone_block_expect(&opts, &state, 0, 0, "-8 source monitor on the raw fd");
        DSD_MEMSET(&st, 0, sizeof(st));
        assert(dsd_fstat(raw_fd, &st) == 0);
        if ((long long)st.st_size != fm_bytes) {
            DSD_FPRINTF(stderr, "FAIL: monitor raw fd: the -8 source monitor wrote %lld bytes\n",
                        (long long)st.st_size - fm_bytes);
            g_monitor_stamp_failures++;
        }
        opts.analog_only = 1;
        opts.audio_out_fd = -1;
        (void)dsd_close(raw_fd);
        (void)remove(raw_path);
    }
    /* The null output (-o null keeps output type 9 once unmuted) and a local stream that is not open take nothing. */
    opts.audio_out_type = 9;
    monitor_tone_block_expect(&opts, &state, 0, 0, "null output");
    opts.audio_out_type = 0;
    opts.audio_raw_out = NULL;
    monitor_tone_block_expect(&opts, &state, 0, 0, "local stream not open");
    opts.audio_out_type = 8;
    monitor_tone_block_expect(&opts, &state, 1, 1, "udp output again");

    /* A retune: nothing while it is in flight, nor from the block its completion straddles. */
    const uint64_t request = dsd_trunk_tuning_request_begin();
    monitor_tone_block_expect(&opts, &state, 0, 0, "retune in flight");
    dsd_trunk_tuning_request_complete(request, DSD_TRUNK_TUNE_RESULT_OK);
    monitor_tone_block_expect(&opts, &state, 0, 0, "block a retune straddles");
    monitor_tone_block_expect(&opts, &state, 1, 1, "block after the retune");
    dsd_trunk_tuning_requests_reset();

    /* The -8 source monitor during digital decoding plays the input it hears, but that is no analog reception. */
    opts.analog_only = 0;
    monitor_tone_block_expect(&opts, &state, 1, 0, "-8 source monitor");
    monitor_tone_block_expect(&opts, &state, 1, 0, "-8 source monitor again");
    opts.analog_only = 1;

    /* The AM monitor: its carrier counts as the FM monitor's does. */
    set_monitor_kind(&opts, DSD_ANALOG_DEMOD_AM);
    feed_tone_blocks(&opts, &state, 1);
    monitor_tone_block_expect(&opts, &state, 1, 1, "am carrier");
    set_monitor_kind(&opts, DSD_ANALOG_DEMOD_FM);
    dsd_udp_audio_hooks_set((dsd_udp_audio_hooks){0});
    dsd_state_ext_free_all(&state);

    /* The tone policy: nothing while it checks the reception, nor once it rejects it; an allowed one stamps. */
    for (int allowed = 0; allowed <= 1; allowed++) {
        install_fake_rtl_hooks(0);
        init_analog_monitor_fixture(&opts, &state);
        set_tone_policy(&opts, DSD_TONE_FILTER_ALLOW, allowed ? "100.0" : "67.0");
        start_monitor_capture(&opts);
        monitor_tone_block_expect(&opts, &state, 0, 0, "tone policy checking");
        feed_tone_blocks(&opts, &state, 30);
        assert(state.analog_rx.gate == (allowed ? DSD_ANALOG_TONE_GATE_ALLOWED : DSD_ANALOG_TONE_GATE_REJECTED));
        monitor_tone_block_expect(&opts, &state, allowed, allowed,
                                  allowed ? "tone policy allowed" : "tone policy rejected");
        opts.analog_tone_filter = DSD_TONE_FILTER_OFF;
        dsd_udp_audio_hooks_set((dsd_udp_audio_hooks){0});
        dsd_state_ext_free_all(&state);
    }

    /* The auto squelch: each sample carries its gate. */
    install_fake_rtl_hooks(1);
    init_analog_monitor_fixture(&opts, &state);
    opts.audio_in_type = AUDIO_IN_RTL;
    opts.rtl_squelch_mode = DSD_SQUELCH_MODE_AUTO;
    opts.rtl_squelch_margin_db = 10;
    opts.rtl_squelch_level = 2.0; /* above rtl_pwr: the level squelch would close */
    g_chain_removes_tone = 0;
    start_monitor_capture(&opts);
    dsd_trunk_tuning_requests_reset();
    feed_flagged_block(&opts, &state, 0.0f, 960U, 960U);
    monitor_flagged_block_expect(&opts, &state, 0.0f, 960U, 960U, 1, 1, "unmodulated carrier, every sample open");
    monitor_flagged_block_expect(&opts, &state, 1000.0f, 200U, 900U, 1, 1, "open, closed, open again");
    monitor_flagged_block_expect(&opts, &state, 1000.0f, 0U, 960U, 1, 0, "fade-out after the gate closed");
    monitor_flagged_block_expect(&opts, &state, 1000.0f, 0U, 960U, 0, 0, "gate closed");
    g_chain_removes_tone = 1;
    dsd_udp_audio_hooks_set((dsd_udp_audio_hooks){0});
    install_fake_rtl_hooks(0);
    dsd_state_ext_free_all(&state);
    dsd_audio_activity_reset();
    assert(g_monitor_stamp_failures == 0);
}

/* Push @p seconds of an SDR program's FM output through the monitor's sample path. */
static void
push_tap(dsd_opts* opts, dsd_state* state, pcm_tap* src, pcm_tap_kind kind, double cnr_db, double seconds) {
    const int n = (int)lround(seconds * (double)PCM_TAP_RATE);
    for (int i = 0; i < n; i++) {
        dsd_symbol_test_push_unsynced_analog_sample(opts, state, pcm_tap_next(src, kind, cnr_db, 1000.0, 0.0));
    }
}

/* The PCM noise squelch (issue #628) on audio input's FM monitor, through the sample path the symbol reader takes: the
   capture attaches each sample's flag, so learning is closed, noise stays shut, a carrier opens the gate, confirms
   the reference and holds the row, and the release is the sink's ramp as under the radio squelches. A reset (a
   retune) restarts its windows and keeps the reference; a new input volume forgets it; a switch to LEVEL and back
   starts the windows over. A source with no room (8 kHz) or no band (low-passed) runs the level path, whose energy
   floor keeps digital silence from holding the row. */
static void
test_pcm_noise_squelch_gates_each_sample(void) {
    static dsd_opts opts;
    static dsd_state state;
    static pcm_tap src;
    install_fake_rtl_hooks(0);
    init_analog_monitor_fixture(&opts, &state);
    opts.rtl_squelch_mode = DSD_SQUELCH_MODE_NOISE;
    opts.rtl_squelch_margin_db = 10;
    opts.rtl_squelch_level = 2.0; /* the level beneath, not in force under NOISE */
    g_chain_removes_tone = 0;
    start_monitor_capture(&opts);
    pcm_tap_init(&src, 31U, 12500.0, 0.0, 0.0);

    /* Noise: closed while learning, then noise reads about 0 dB; nothing plays, nothing holds the row. */
    clear_carrier_stamps(&state);
    push_tap(&opts, &state, &src, PCM_TAP_NOISE, 0.0, 1.0);
    assert(g_monitor_blocks == 0);
    assert(state.squelch_noise_state == DSD_SQUELCH_NOISE_STATE_PROVISIONAL);
    assert(state.squelch_noise_active == 1U && state.squelch_auto_active == 1U && state.squelch_noise_measured == 1U);
    assert(state.squelch_noise_quieting_cdb > -300 && state.squelch_noise_quieting_cdb < 300);
    assert(state.squelch_auto_plan_valid == 1U && state.squelch_auto_gate_open == 0U);
    assert(dsd_squelch_dynamic_in_force(&opts, &state));
    assert(state.analog_rx.carrier_open == 0 && state.last_cc_sync_time == 0);

    /* A carrier opens it: it plays, the reference is confirmed, and the carrier holds the row. */
    push_tap(&opts, &state, &src, PCM_TAP_TONE, 20.0, 1.0);
    assert(g_monitor_blocks >= 45);
    assert(state.squelch_noise_state == DSD_SQUELCH_NOISE_STATE_KNOWN);
    assert(state.squelch_noise_quieting_cdb > 1500 && state.squelch_auto_gate_open == 1U);
    assert(state.analog_rx.carrier_open == 1 && state.last_cc_sync_time != 0);

    /* Noise again: shut within a window or two, the release tail written once. */
    int before = g_monitor_blocks;
    push_tap(&opts, &state, &src, PCM_TAP_NOISE, 0.0, 1.0);
    assert(g_monitor_blocks <= before + 3);
    assert(state.squelch_auto_gate_open == 0U);

    /* A reset (a retune) restarts the windows and keeps the reference: the next carrier plays from its first
       windows. */
    dsd_analog_rx_reset(&state);
    before = g_monitor_blocks;
    push_tap(&opts, &state, &src, PCM_TAP_TONE, 20.0, 0.4);
    assert(g_monitor_blocks >= before + 12);
    assert(state.squelch_noise_state == DSD_SQUELCH_NOISE_STATE_KNOWN);

    /* Another input volume forgets the reference: learning again, closed. */
    opts.input_volume_multiplier = 2;
    push_tap(&opts, &state, &src, PCM_TAP_NOISE, 0.0, 0.02);
    assert(state.squelch_noise_state == DSD_SQUELCH_NOISE_STATE_LEARNING);
    push_tap(&opts, &state, &src, PCM_TAP_NOISE, 0.0, 0.5);
    assert(state.squelch_noise_state == DSD_SQUELCH_NOISE_STATE_PROVISIONAL);

    /* LEVEL (off) plays the noise; back to NOISE the windows start over, closed, and the noise is shut again. */
    opts.rtl_squelch_mode = DSD_SQUELCH_MODE_LEVEL;
    opts.rtl_squelch_level = 0.0;
    before = g_monitor_blocks;
    push_tap(&opts, &state, &src, PCM_TAP_NOISE, 0.0, 0.2);
    assert(g_monitor_blocks >= before + 9);
    assert(!dsd_squelch_dynamic_in_force(&opts, &state));
    opts.rtl_squelch_mode = DSD_SQUELCH_MODE_NOISE;
    push_tap(&opts, &state, &src, PCM_TAP_NOISE, 0.0, 0.1);
    before = g_monitor_blocks;
    push_tap(&opts, &state, &src, PCM_TAP_NOISE, 0.0, 0.5);
    assert(g_monitor_blocks == before);
    assert(dsd_squelch_dynamic_in_force(&opts, &state));

    /* No room: an 8 kHz source (staged to 48 kHz). The squelch is off and the level path runs (off here: the noise
       plays); digital silence is no carrier. */
    opts.wav_sample_rate = 8000;
    push_tap(&opts, &state, &src, PCM_TAP_NOISE, 0.0, 0.2);
    assert(state.squelch_noise_state == DSD_SQUELCH_NOISE_STATE_NO_ROOM);
    assert(!dsd_squelch_dynamic_in_force(&opts, &state));
    before = g_monitor_blocks;
    push_tap(&opts, &state, &src, PCM_TAP_NOISE, 0.0, 0.2);
    assert(g_monitor_blocks >= before + 9);
    push_tap(&opts, &state, &src, PCM_TAP_ZERO, 0.0, 0.6);
    assert(state.analog_rx.carrier_open == 0);

    /* No band: a source low-passed at 3 kHz. Shut while the evidence gathers, then off: the level path again. */
    opts.wav_sample_rate = 48000;
    static pcm_tap low;
    pcm_tap_init(&low, 32U, 12500.0, 75.0, 3000.0);
    push_tap(&opts, &state, &low, PCM_TAP_NOISE, 0.0, 2.5);
    assert(state.squelch_noise_state == DSD_SQUELCH_NOISE_STATE_NO_BAND);
    assert(!dsd_squelch_dynamic_in_force(&opts, &state));
    before = g_monitor_blocks;
    push_tap(&opts, &state, &low, PCM_TAP_NOISE, 0.0, 0.2);
    assert(g_monitor_blocks >= before + 9);
    push_tap(&opts, &state, &low, PCM_TAP_ZERO, 0.0, 0.6);
    assert(state.analog_rx.carrier_open == 0);

    opts.rtl_squelch_mode = DSD_SQUELCH_MODE_LEVEL;
    g_chain_removes_tone = 1;
    dsd_udp_audio_hooks_set((dsd_udp_audio_hooks){0});
    dsd_state_ext_free_all(&state);
}

/* No band decided inside a monitor block (issue #628): the block's samples before the decision were shut, and they
   stay shut; the rest ramps in, as at any opening. The decision lands at another offset in the block for each run. */
static void
test_pcm_noise_squelch_no_band_keeps_the_block_edge(void) {
    static const int lead[] = {0, 317, 701};
    for (int r = 0; r < 3; r++) {
        static dsd_opts opts;
        static dsd_state state;
        static pcm_tap low;
        install_fake_rtl_hooks(0);
        init_analog_monitor_fixture(&opts, &state);
        opts.rtl_squelch_mode = DSD_SQUELCH_MODE_LEVEL;
        opts.rtl_squelch_level = 0.0;
        g_chain_removes_tone = 0;
        start_monitor_capture(&opts);
        pcm_tap_init(&low, 51U + (uint64_t)r, 12500.0, 75.0, 3000.0);
        for (int i = 0; i < lead[r]; i++) {
            dsd_symbol_test_push_unsynced_analog_sample(&opts, &state,
                                                        pcm_tap_next(&low, PCM_TAP_NOISE, 0.0, 0.0, 0.0));
        }
        opts.rtl_squelch_mode = DSD_SQUELCH_MODE_NOISE;
        opts.rtl_squelch_margin_db = 10;
        int n = 0;
        while (state.squelch_noise_state != DSD_SQUELCH_NOISE_STATE_NO_BAND && n < 4 * PCM_TAP_RATE) {
            dsd_symbol_test_push_unsynced_analog_sample(&opts, &state,
                                                        pcm_tap_next(&low, PCM_TAP_NOISE, 0.0, 0.0, 0.0));
            n++;
        }
        assert(state.squelch_noise_state == DSD_SQUELCH_NOISE_STATE_NO_BAND);
        const size_t at = g_played_len;
        push_tap(&opts, &state, &low, PCM_TAP_NOISE, 0.0, 0.1);
        assert(g_played_len >= at + 960U * sizeof(short));
        short first = 0;
        short peak = 0;
        DSD_MEMCPY(&first, g_played + at, sizeof first);
        for (size_t i = at; i + sizeof(short) <= g_played_len; i += sizeof(short)) {
            short v = 0;
            DSD_MEMCPY(&v, g_played + i, sizeof v);
            peak = (short)(abs(v) > peak ? abs(v) : peak);
        }
        assert(peak > 100);
        assert(abs(first) * 50 < peak);
        opts.rtl_squelch_mode = DSD_SQUELCH_MODE_LEVEL;
        g_chain_removes_tone = 1;
        dsd_udp_audio_hooks_set((dsd_udp_audio_hooks){0});
        dsd_state_ext_free_all(&state);
    }
}

/* A staged TCP input (16 kHz) that drops and reconnects: the old connection's resampler tail comes out first, and the
   new connection is a new PCM stream all the same, so the PCM noise squelch keys anew and forgets what it learned from
   the old one (issue #628). */
static void
test_pcm_tcp_reconnect_is_a_new_stream(void) {
    static dsd_opts opts;
    static dsd_state state;
    assert(dsd_socket_init() == 0);
    install_fake_rtl_hooks(0);
    init_analog_monitor_fixture(&opts, &state);
    opts.audio_in_type = AUDIO_IN_TCP;
    opts.wav_sample_rate = 16000;
    assert(dsd_opts_input_upsample_factor(&opts) == 3);
    opts.tcp_sockfd = dsd_socket_create(AF_INET, SOCK_STREAM, 0);
    g_connect_socket = dsd_socket_create(AF_INET, SOCK_STREAM, 0);
    assert(opts.tcp_sockfd != DSD_INVALID_SOCKET && g_connect_socket != DSD_INVALID_SOCKET);
    opts.tcp_in_ctx = (tcp_input_ctx*)&g_tcp_ctx_token;
    state.samplesPerSymbol = 1;
    state.symbolCenter = 0;
    state.jitter = -1;
    exitflag = 0;
    dsd_analog_rx_test_set_clock(fake_now_ms);
    g_fake_now_ms = 950000U;
    dsd_net_audio_input_hooks hooks;
    DSD_MEMSET(&hooks, 0, sizeof(hooks));
    hooks.tcp_open = fake_tcp_open;
    hooks.tcp_connect = fake_tcp_connect;
    hooks.tcp_close = fake_tcp_close;
    hooks.tcp_read_sample_wait = fake_tcp_read_sample;
    dsd_net_audio_input_hooks_set(&hooks);
    g_tcp_opens = 0;
    g_tcp_drops_left = 0;
    g_tcp_sample_n = 0;
    for (int n = 0; n < 4800; n++) {
        (void)getSymbol(&opts, &state, 0);
    }
    const uint32_t generation = opts.pcm_input_generation;
    g_tcp_drops_left = 1;
    for (int n = 0; n < 480; n++) {
        (void)getSymbol(&opts, &state, 0);
    }
    assert(exitflag == 0 && g_tcp_opens == 1);
    assert(opts.pcm_input_generation != generation);

    dsd_net_audio_input_hooks_set(NULL);
    (void)dsd_socket_close(opts.tcp_sockfd);
    opts.tcp_sockfd = 0;
    opts.tcp_in_ctx = NULL;
    g_connect_socket = DSD_INVALID_SOCKET;
    dsd_analog_rx_test_set_clock(NULL);
    dsd_state_ext_free_all(&state);
    dsd_socket_cleanup();
}

/* The reconnect level test's TCP sender: before the reconnect (no open yet) a 1 kHz square on the rails, after it a
   clean 700 Hz tone at 3000 peak; the connection drops once when g_tcp_drops_left says so. */
static int
fake_tcp_read_clip_then_clean(tcp_input_ctx* ctx, int16_t* out, unsigned int timeout_ms) {
    (void)ctx;
    (void)timeout_ms;
    if (g_tcp_drops_left > 0) {
        g_tcp_drops_left--;
        g_fake_now_ms += 300U;
        return 0;
    }
    if (g_tcp_opens == 0) {
        *out = ((g_tcp_sample_n * 2000) / 16000) % 2 == 0 ? INT16_MAX : INT16_MIN;
    } else {
        *out = (int16_t)lround(3000.0 * cos(2.0 * M_PI * 700.0 * (double)g_tcp_sample_n / 16000.0));
    }
    g_tcp_sample_n++;
    if (g_tcp_sample_n % 16 == 0) {
        g_fake_now_ms++;
    }
    return 1;
}

/* A low-rate (16 kHz, staged) TCP input whose sender clips reconnects to one that is clean. The reconnect hands back
   the old connection's resampler tail before the new connection's samples, under the new stream's generation, so the
   first monitor block that begins after the reconnect may start in that tail: it publishes no level, nor does one that
   straddles the reconnect. The first level published after the reconnect is the new sender's, OK, never the old one's
   clipping, wherever in a block the reconnect lands; it plays as before. */
static void
test_tcp_reconnect_tail_publishes_no_old_level(void) {
    assert(dsd_socket_init() == 0);
    for (int offset = 0; offset < 8; offset++) {
        static dsd_opts opts;
        static dsd_state state;
        install_fake_rtl_hooks(0);
        init_analog_monitor_fixture(&opts, &state);
        opts.audio_in_type = AUDIO_IN_TCP;
        opts.wav_sample_rate = 16000;
        assert(dsd_opts_input_upsample_factor(&opts) == 3);
        opts.tcp_sockfd = dsd_socket_create(AF_INET, SOCK_STREAM, 0);
        g_connect_socket = dsd_socket_create(AF_INET, SOCK_STREAM, 0);
        assert(opts.tcp_sockfd != DSD_INVALID_SOCKET && g_connect_socket != DSD_INVALID_SOCKET);
        opts.tcp_in_ctx = (tcp_input_ctx*)&g_tcp_ctx_token;
        state.samplesPerSymbol = 1;
        state.symbolCenter = 0;
        state.jitter = -1;
        exitflag = 0;
        dsd_analog_rx_test_set_clock(fake_now_ms);
        g_fake_now_ms = 960000U;
        dsd_net_audio_input_hooks hooks;
        DSD_MEMSET(&hooks, 0, sizeof(hooks));
        hooks.tcp_open = fake_tcp_open;
        hooks.tcp_connect = fake_tcp_connect;
        hooks.tcp_close = fake_tcp_close;
        hooks.tcp_read_sample_wait = fake_tcp_read_clip_then_clean;
        dsd_net_audio_input_hooks_set(&hooks);
        g_tcp_opens = 0;
        g_tcp_drops_left = 0;
        g_tcp_sample_n = 0;
        for (int n = 0; n < 5 * RESET_WAV_BLOCK - offset; n++) {
            (void)getSymbol(&opts, &state, 0);
        }
        assert(state.input_level.status == DSD_INPUT_LEVEL_CLIPPING);
        g_tcp_drops_left = 1;
        /* Read up to the reconnect (one sample a read here, so the read that reconnects completes no block of the new
           stream), then watch what the decoder publishes from there. */
        int reads = 0;
        while (g_tcp_opens == 0 && reads < RESET_WAV_BLOCK) {
            (void)getSymbol(&opts, &state, 0);
            reads++;
        }
        assert(g_tcp_opens == 1);
        DSD_MEMSET(&state.input_level, 0, sizeof(state.input_level));
        dsd_input_level_status first = DSD_INPUT_LEVEL_UNKNOWN;
        for (int n = 0; n < 4 * RESET_WAV_BLOCK && first == DSD_INPUT_LEVEL_UNKNOWN; n++) {
            (void)getSymbol(&opts, &state, 0);
            if (state.input_level.sample_count != 0U) {
                first = state.input_level.status;
            }
        }
        assert(exitflag == 0 && g_tcp_opens == 1);
        if (first != DSD_INPUT_LEVEL_OK) {
            DSD_FPRINTF(stderr, "reconnect at block offset %d: first level after it %d\n", offset, (int)first);
        }
        assert(first == DSD_INPUT_LEVEL_OK);

        dsd_resampler_reset(&opts.input_resampler); /* the next offset's fixture clears opts */
        dsd_net_audio_input_hooks_set(NULL);
        (void)dsd_socket_close(opts.tcp_sockfd);
        opts.tcp_sockfd = 0;
        opts.tcp_in_ctx = NULL;
        g_connect_socket = DSD_INVALID_SOCKET;
        dsd_analog_rx_test_set_clock(NULL);
        dsd_state_ext_free_all(&state);
    }
    dsd_socket_cleanup();
}

/* The samples the decoder took from a TCP input at @p rate_hz with the input volume at 3, over its first @p count reads
   (the matched filter seam's raw history, oldest first), after a connection that drops @p drops times before its first
   sample. A reconnect starts a new PCM stream, so its resampler starts afresh, as a session's first read does. */
static void
tcp_samples_taken(int rate_hz, int drops, float* out, int count) {
    static dsd_opts opts;
    static dsd_state state;
    assert(dsd_socket_init() == 0);
    install_fake_rtl_hooks(0);
    init_analog_monitor_fixture(&opts, &state);
    opts.analog_only = 0;
    opts.monitor_input_audio = 0;
    opts.audio_in_type = AUDIO_IN_TCP;
    opts.wav_sample_rate = rate_hz;
    opts.input_volume_multiplier = 3;
    opts.tcp_sockfd = dsd_socket_create(AF_INET, SOCK_STREAM, 0);
    g_connect_socket = dsd_socket_create(AF_INET, SOCK_STREAM, 0);
    assert(opts.tcp_sockfd != DSD_INVALID_SOCKET && g_connect_socket != DSD_INVALID_SOCKET);
    opts.tcp_in_ctx = (tcp_input_ctx*)&g_tcp_ctx_token;
    state.samplesPerSymbol = 1;
    state.symbolCenter = 0;
    state.jitter = -1;
    exitflag = 0;
    dsd_analog_rx_test_set_clock(fake_now_ms);
    g_fake_now_ms = 960000U;
    dsd_net_audio_input_hooks hooks;
    DSD_MEMSET(&hooks, 0, sizeof(hooks));
    hooks.tcp_open = fake_tcp_open;
    hooks.tcp_connect = fake_tcp_connect;
    hooks.tcp_close = fake_tcp_close;
    hooks.tcp_read_sample_wait = fake_tcp_read_sample;
    dsd_net_audio_input_hooks_set(&hooks);
    g_tcp_opens = 0;
    g_tcp_drops_left = drops;
    g_tcp_sample_n = 0;
    for (int n = 0; n < count; n++) {
        (void)getSymbol(&opts, &state, 0);
    }
    assert(exitflag == 0 && g_tcp_opens == drops);
    assert(state.matched_filter.raw_count >= count);
    for (int n = 0; n < count; n++) {
        int idx = state.matched_filter.raw_head - count + n;
        while (idx < 0) {
            idx += DSD_MATCHED_FILTER_HISTORY;
        }
        out[n] = state.matched_filter.raw[idx];
    }

    dsd_net_audio_input_hooks_set(NULL);
    (void)dsd_socket_close(opts.tcp_sockfd);
    opts.tcp_sockfd = 0;
    opts.tcp_in_ctx = NULL;
    g_connect_socket = DSD_INVALID_SOCKET;
    dsd_analog_rx_test_set_clock(NULL);
    dsd_resampler_reset(&opts.input_resampler); /* the next call's fixture clears opts */
    dsd_state_ext_free_all(&state);
    dsd_socket_cleanup();
}

/* Issue #667 B5: the first sample of a new TCP connection is scaled by the input volume like every other, on a native
   (48 kHz) and a staged (16 kHz) input: the decoder takes the same samples after a reconnect as from a connection that
   never dropped. It used to take that one sample raw, a third of its level here. */
static void
test_pcm_tcp_reconnect_scales_the_first_sample(void) {
    static const int rates[] = {48000, 16000};
    int differs = 0;
    for (size_t r = 0; r < sizeof(rates) / sizeof(rates[0]); r++) {
        float kept[48];
        float reconnected[48];
        tcp_samples_taken(rates[r], 0, kept, 48);
        tcp_samples_taken(rates[r], 1, reconnected, 48);
        assert(fabsf(kept[0]) > 1000.0f); /* the tone's first sample, three times 3000 at 48 kHz */
        for (int n = 0; n < 48; n++) {
            if (fabsf(kept[n] - reconnected[n]) > 1e-3f) {
                DSD_FPRINTF(stderr, "B5 at %d Hz: sample %d after the reconnect is %g, want %g\n", rates[r], n,
                            (double)reconnected[n], (double)kept[n]);
                differs = 1;
                break;
            }
        }
    }
    assert(!differs);
}

/* The passband the fake rigctl peer runs, as the client knows it. */
static int32_t g_pcm_passband_hz = 25000;

static int32_t
fake_pcm_passband(const dsd_opts* opts) {
    (void)opts;
    return g_pcm_passband_hz;
}

/* A width-only change on the rigctl peer, a scan row's width edited live with no retune, is a boundary (issue #628):
   the squelch keys its reference on the new passband, learning it closed, and the old passband's reference comes back
   with it. The first width the client learns is such a change; so is one it no longer knows (a request's reply lost),
   which learns without storing what it learns; a passband it cannot read just now changes nothing. */
static void
test_pcm_noise_squelch_follows_the_passband(void) {
    static dsd_opts opts;
    static dsd_state state;
    static pcm_tap wide;
    static pcm_tap narrow;
    install_fake_rtl_hooks(0);
    init_analog_monitor_fixture(&opts, &state);
    opts.rtl_squelch_mode = DSD_SQUELCH_MODE_NOISE;
    opts.rtl_squelch_margin_db = 10;
    g_chain_removes_tone = 0;
    start_monitor_capture(&opts);
    /* The peer's width not known yet (an untouched peer, -B 0, before a width request lands). */
    g_pcm_passband_hz = DSD_RIGCTL_PASSBAND_UNKNOWN;
    dsd_rigctl_query_hooks hooks = {0};
    hooks.get_passband_hz = fake_pcm_passband;
    dsd_rigctl_query_hooks_set(hooks);
    pcm_tap_init(&wide, 41U, 25000.0, 0.0, 0.0);
    pcm_tap_init(&narrow, 42U, 12500.0, 0.0, 0.0);
    push_tap(&opts, &state, &wide, PCM_TAP_NOISE, 0.0, 0.5);
    assert(state.squelch_noise_state == DSD_SQUELCH_NOISE_STATE_PROVISIONAL);

    /* The first width the client learns is a change: the reference is keyed on it, learned again. */
    g_pcm_passband_hz = 25000;
    push_tap(&opts, &state, &wide, PCM_TAP_NOISE, 0.0, 0.06);
    assert(state.squelch_noise_state == DSD_SQUELCH_NOISE_STATE_LEARNING);
    push_tap(&opts, &state, &wide, PCM_TAP_NOISE, 0.0, 1.0);
    push_tap(&opts, &state, &wide, PCM_TAP_TONE, 20.0, 0.5);
    push_tap(&opts, &state, &wide, PCM_TAP_NOISE, 0.0, 0.5);
    assert(state.squelch_noise_state == DSD_SQUELCH_NOISE_STATE_KNOWN && state.squelch_auto_gate_open == 0U);

    /* Not read just now (a P25 tick holds the client's record): no boundary, the reference stands. */
    g_pcm_passband_hz = DSD_RIGCTL_PASSBAND_BUSY;
    push_tap(&opts, &state, &wide, PCM_TAP_NOISE, 0.0, 0.3);
    assert(state.squelch_noise_state == DSD_SQUELCH_NOISE_STATE_KNOWN);

    /* A request for 12.5 kHz whose reply was lost: the peer may run either width, so the 25 kHz reference does not
       stand; the squelch learns, closed, in a context it never stores. */
    g_pcm_passband_hz = DSD_RIGCTL_PASSBAND_UNKNOWN;
    const int before = g_monitor_blocks;
    push_tap(&opts, &state, &narrow, PCM_TAP_NOISE, 0.0, 0.06);
    assert(state.squelch_noise_state == DSD_SQUELCH_NOISE_STATE_LEARNING);
    push_tap(&opts, &state, &narrow, PCM_TAP_NOISE, 0.0, 0.5);
    assert(state.squelch_noise_state == DSD_SQUELCH_NOISE_STATE_PROVISIONAL);

    /* The next request answered, 12.5 kHz: nothing learned while unknown was stored under it, so it learns, closed. */
    g_pcm_passband_hz = 12500;
    push_tap(&opts, &state, &narrow, PCM_TAP_NOISE, 0.0, 0.06);
    assert(state.squelch_noise_state == DSD_SQUELCH_NOISE_STATE_LEARNING);
    push_tap(&opts, &state, &narrow, PCM_TAP_NOISE, 0.0, 0.5);
    assert(state.squelch_noise_state == DSD_SQUELCH_NOISE_STATE_PROVISIONAL);
    assert(g_monitor_blocks == before);

    /* Back to 25 kHz: its confirmed reference comes back from the cache. */
    g_pcm_passband_hz = 25000;
    push_tap(&opts, &state, &wide, PCM_TAP_NOISE, 0.0, 0.06);
    assert(state.squelch_noise_state == DSD_SQUELCH_NOISE_STATE_KNOWN);
    push_tap(&opts, &state, &wide, PCM_TAP_TONE, 20.0, 0.3);
    assert(state.squelch_auto_gate_open == 1U);

    /* Unknown again: nothing was kept from the last time, so it learns again. */
    g_pcm_passband_hz = DSD_RIGCTL_PASSBAND_UNKNOWN;
    push_tap(&opts, &state, &wide, PCM_TAP_NOISE, 0.0, 0.06);
    assert(state.squelch_noise_state == DSD_SQUELCH_NOISE_STATE_LEARNING);

    dsd_rigctl_query_hooks_set((dsd_rigctl_query_hooks){0});
    opts.rtl_squelch_mode = DSD_SQUELCH_MODE_LEVEL;
    g_chain_removes_tone = 1;
    dsd_udp_audio_hooks_set((dsd_udp_audio_hooks){0});
    dsd_state_ext_free_all(&state);
}

/* The UDP producer for the backlog test: noise, then a carrier, then (from g_pcm_udp_new_n) the new channel's noise,
   each sample arriving at its 48 kHz time on the fake clock. */
static pcm_tap g_pcm_udp_src;
static uint64_t g_pcm_udp_n = 0U;
static uint64_t g_pcm_udp_base_ms = 0U;
static uint64_t g_pcm_udp_carrier_n = UINT64_MAX;
static uint64_t g_pcm_udp_new_n = UINT64_MAX;

static int
fake_pcm_udp_read_sample(dsd_opts* opts, int16_t* out) {
    (void)opts;
    const uint64_t arrives_ms = g_pcm_udp_base_ms + ((g_pcm_udp_n * 1000U) / 48000U);
    if (g_fake_now_ms < arrives_ms) {
        g_fake_now_ms = arrives_ms;
    }
    const int carrier = g_pcm_udp_n >= g_pcm_udp_carrier_n && g_pcm_udp_n < g_pcm_udp_new_n;
    const float v = pcm_tap_next(&g_pcm_udp_src, carrier ? PCM_TAP_TONE : PCM_TAP_NOISE, 20.0, 1000.0, 0.0);
    *out = (int16_t)v;
    g_pcm_udp_n++;
    return 1;
}

/* The PCM noise squelch through getSymbol() on UDP input (issue #628): it learns on noise and a carrier plays; then
   the decoder is held 400 ms, as for a rigctl retune, while the old carrier keeps arriving, and the receiver moves.
   What the input queued meanwhile is the old channel's: the squelch holds the gate closed over it and learns nothing
   from it, so none of it plays, and the new channel's noise stays shut. */
static void
test_pcm_noise_squelch_holds_the_backlog(void) {
    static dsd_opts opts;
    static dsd_state state;
    install_fake_rtl_hooks(0);
    init_analog_monitor_fixture(&opts, &state);
    opts.audio_in_type = AUDIO_IN_UDP;
    opts.rtl_squelch_mode = DSD_SQUELCH_MODE_NOISE;
    opts.rtl_squelch_margin_db = 10;
    g_chain_removes_tone = 0;
    start_monitor_capture(&opts);
    state.samplesPerSymbol = 1;
    state.symbolCenter = 0;
    state.jitter = -1;
    exitflag = 0;
    dsd_net_audio_input_hooks hooks;
    DSD_MEMSET(&hooks, 0, sizeof(hooks));
    hooks.udp_read_sample = fake_pcm_udp_read_sample;
    dsd_net_audio_input_hooks_set(&hooks);
    dsd_analog_rx_test_set_clock(fake_now_ms);
    pcm_tap_init(&g_pcm_udp_src, 41U, 12500.0, 0.0, 0.0);
    g_fake_now_ms = 2600000U;
    g_pcm_udp_base_ms = g_fake_now_ms;
    g_pcm_udp_n = 0U;
    g_pcm_udp_carrier_n = 48000U;
    g_pcm_udp_new_n = UINT64_MAX;

    /* 1 s of noise, then 600 ms of the carrier, read as they arrive. */
    while (g_pcm_udp_n < 48000U + 28800U) {
        (void)getSymbol(&opts, &state, 0);
    }
    assert(state.squelch_noise_state == DSD_SQUELCH_NOISE_STATE_KNOWN && state.squelch_auto_gate_open == 1U);
    assert(g_monitor_blocks > 20);

    /* Held 400 ms while the old carrier keeps arriving; the receiver moves; the new channel is noise. */
    g_fake_now_ms += 400U;
    g_pcm_udp_new_n = ((g_fake_now_ms - g_pcm_udp_base_ms) * 48000U) / 1000U;
    dsd_analog_rx_reset(&state);
    const int at_boundary = g_monitor_blocks;
    const uint64_t boundary_n = g_pcm_udp_n;
    while (g_pcm_udp_n < g_pcm_udp_new_n + 48000U) {
        (void)getSymbol(&opts, &state, 0);
    }
    /* The backlog (the old carrier) never played, nor the new channel's noise after it: the gate open at the move
       releases over the first 10 ms (480 samples) after it, written once, and then nothing. */
    assert(g_pcm_udp_new_n - boundary_n > 9600U);
    assert(g_monitor_blocks <= at_boundary + 1);
    if (g_monitor_blocks == at_boundary + 1) {
        short last[960];
        assert(g_played_len >= sizeof last);
        DSD_MEMCPY(last, g_played + g_played_len - sizeof last, sizeof last);
        for (int i = 480; i < 960; i++) {
            assert(last[i] == 0);
        }
    }
    assert(state.squelch_auto_gate_open == 0U);
    assert(state.squelch_noise_state == DSD_SQUELCH_NOISE_STATE_KNOWN);
    assert(state.squelch_noise_quieting_cdb > -300 && state.squelch_noise_quieting_cdb < 300);

    opts.rtl_squelch_mode = DSD_SQUELCH_MODE_LEVEL;
    g_chain_removes_tone = 1;
    dsd_udp_audio_hooks_set((dsd_udp_audio_hooks){0});
    dsd_net_audio_input_hooks_set(NULL);
    dsd_analog_rx_test_set_clock(NULL);
    dsd_state_ext_free_all(&state);
}

/* --- Issue #633: the analog sinks run at 48 kHz, whatever rate the monitor runs at --- */

enum { SINK_RATE = 48000, SINK_CAPTURE_MAX = 4 * 48000, SINK_WRITES_MAX = 8192 };

/* What the UDP analog socket was handed, write by write: the samples and each write's length. */
static short g_sink_samples[SINK_CAPTURE_MAX];
static size_t g_sink_len;
static size_t g_sink_write_lens[SINK_WRITES_MAX];
static size_t g_sink_writes;

static void
capture_sink_write(const dsd_opts* opts, dsd_state* state, size_t nbytes, const void* data) {
    (void)opts;
    (void)state;
    const size_t n = nbytes / sizeof(short);
    if (g_sink_writes < SINK_WRITES_MAX) {
        g_sink_write_lens[g_sink_writes] = n;
    }
    g_sink_writes++;
    if (data && g_sink_len + n <= SINK_CAPTURE_MAX) {
        DSD_MEMCPY(g_sink_samples + g_sink_len, data, nbytes);
    }
    g_sink_len += n;
}

static void
start_sink_capture(dsd_opts* opts) {
    opts->audio_out = 1;
    opts->audio_out_type = 8;
    dsd_udp_audio_hooks hooks = {0};
    hooks.blast_analog = capture_sink_write;
    dsd_udp_audio_hooks_set(hooks);
    g_sink_len = 0;
    g_sink_writes = 0;
}

static void
stop_sink_capture(void) {
    dsd_udp_audio_hooks_set((dsd_udp_audio_hooks){0});
}

/* The samples a fresh converter makes from @p n inputs at @p in_hz: floor((n * L + M - 1) / M). */
static size_t
sink_outputs(int in_hz, size_t n) {
    int L = 1;
    int M = 1;
    (void)dsd_rate_converter_ratio(in_hz, SINK_RATE, &L, &M);
    return (n * (size_t)L + (size_t)M - 1U) / (size_t)M;
}

/* A fresh converter's output for @p in at @p in_hz, saturated to int16 as the sinks write it. */
static size_t
sink_reference(int in_hz, const float* in, size_t n, short* out, size_t cap) {
    static float tmp[SINK_CAPTURE_MAX];
    dsd_rate_converter conv;
    dsd_rate_converter_init(&conv);
    assert(dsd_rate_converter_configure(&conv, in_hz, SINK_RATE) == DSD_RATE_CONVERTER_CONVERTING);
    size_t consumed = 0;
    const int got = dsd_rate_converter_process(&conv, in, n, tmp, SINK_CAPTURE_MAX, &consumed);
    dsd_rate_converter_free(&conv);
    assert(got > 0 && consumed == n && (size_t)got <= cap);
    for (int i = 0; i < got; i++) {
        float v = tmp[i];
        v = v > 32767.0f ? 32767.0f : (v < -32768.0f ? -32768.0f : v);
        out[i] = (short)lrintf(v);
    }
    return (size_t)got;
}

/* The frequency of the tone in @p s by its rising zero crossings, after @p skip samples. */
static double
sink_tone_hz(const short* s, size_t n, size_t skip, int rate) {
    size_t first = 0;
    size_t last = 0;
    size_t count = 0;
    for (size_t i = skip + 1U; i < n; i++) {
        if (s[i - 1U] < 0 && s[i] >= 0) {
            if (count == 0) {
                first = i;
            }
            last = i;
            count++;
        }
    }
    return count < 2U ? 0.0 : (double)(count - 1U) * (double)rate / (double)(last - first);
}

static sf_count_t
raw_wav_frames(const char* path, int* rate_out) {
    SF_INFO info;
    DSD_MEMSET(&info, 0, sizeof(info));
    SNDFILE* wav = sf_open(path, SFM_READ, &info);
    assert(wav != NULL);
    sf_close(wav);
    if (rate_out) {
        *rate_out = info.samplerate;
    }
    return info.frames;
}

/*
 * A 44.1 kHz WAV through getSymbol(): the monitor runs at 44.1 kHz, as its filters, tone tap and squelch expect, and
 * the UDP analog socket and the -6 raw WAV get it at 48 kHz. Every block of 960 goes out as 1044 or 1045 samples in
 * writes of at most 960, one unbroken stream whose 1 kHz tone is still 1 kHz; the raw WAV holds every block converted.
 * Before the fix each block went out as its 960 input samples, which a 48 kHz sink plays 9% fast: the tone read
 * 1088 Hz.
 */
static void
test_monitor_plays_a_44100_hz_wav_at_48_khz(void) {
    enum { BLOCKS = 45, IN_RATE = 44100 };

    static short samples[BLOCKS * 960];
    for (int n = 0; n < BLOCKS * 960; n++) {
        samples[n] = (short)lround(3000.0 * sin(2.0 * M_PI * 1000.0 * (double)n / (double)IN_RATE));
    }
    char wav_path[DSD_TEST_PATH_MAX];
    char raw_path[DSD_TEST_PATH_MAX];
    assert(write_mono_wav(wav_path, sizeof(wav_path), "dsdneo_633_44k", IN_RATE, samples, BLOCKS * 960) == 0);
    static dsd_opts opts;
    static dsd_state state;
    open_monitor_wav(&opts, &state, wav_path, IN_RATE);
    g_chain_removes_tone = 0;
    start_sink_capture(&opts);
    opts.wav_out_raw = open_raw_wav_out(raw_path, sizeof(raw_path), SINK_RATE);
    assert(opts.wav_out_raw != NULL);

    for (int n = 0; n < BLOCKS * 960; n++) {
        (void)getSymbol(&opts, &state, 0);
    }
    assert(state.analog_sample_counter == 0);
    size_t blocks_played = 0;
    size_t max_write = 0;
    for (size_t i = 0; i < g_sink_writes && i < SINK_WRITES_MAX; i++) {
        max_write = g_sink_write_lens[i] > max_write ? g_sink_write_lens[i] : max_write;
        blocks_played += g_sink_write_lens[i] < 960U ? 1U : 0U;
    }
    assert(max_write <= 960U);
    assert(blocks_played >= BLOCKS - 2 && g_sink_writes == 2U * blocks_played);
    const size_t want = sink_outputs(IN_RATE, blocks_played * 960U);
    assert(g_sink_len + 1U >= want && g_sink_len <= want + 1U);
    const double hz = sink_tone_hz(g_sink_samples, g_sink_len, 960U, SINK_RATE);
    assert(fabs(hz - 1000.0) <= 2.0);

    sf_close(opts.wav_out_raw);
    opts.wav_out_raw = NULL;
    int raw_rate = 0;
    assert(raw_wav_frames(raw_path, &raw_rate) == (sf_count_t)sink_outputs(IN_RATE, (size_t)BLOCKS * 960U));
    assert(raw_rate == SINK_RATE);
    (void)remove(raw_path);
    stop_sink_capture();
    close_monitor_wav(&opts, &state, wav_path);
    g_chain_removes_tone = 1;
}

/* At the sink rate nothing changes: every block goes out in one write of its own samples, byte for byte, and no
   converter is ever allocated. */
static void
test_monitor_at_48_khz_is_unconverted(void) {
    static dsd_opts opts;
    static dsd_state state;
    install_fake_rtl_hooks(0);
    init_analog_monitor_fixture(&opts, &state);
    opts.rtl_squelch_level = -100.0;
    g_chain_removes_tone = 0;
    start_sink_capture(&opts);
    float block[960];
    g_tone_phase = 0.0;
    g_tone_fs = 48000.0;
    for (int b = 0; b < 6; b++) {
        fill_tone_block(block, 960U, 1000.0, 3000.0);
        const size_t before = g_sink_len;
        assert(dsd_symbol_test_finalize_unsynced_analog_block(&opts, &state, block, 960U) == 960U);
        assert(g_sink_len == before + 960U && g_sink_write_lens[g_sink_writes - 1U] == 960U);
        for (int i = 0; i < 960; i++) {
            assert(g_sink_samples[before + (size_t)i] == (short)lrintf(block[i]));
        }
    }
    assert(g_sink_writes == 6U);
    assert(dsd_state_ext_get(&state, DSD_STATE_EXT_DSP_ANALOG_SINK) == NULL);
    stop_sink_capture();
    dsd_state_ext_free_all(&state);
    g_chain_removes_tone = 1;
}

/* Feed one 960-sample block of a @p hz tone through the unsynced finalize step; returns how much the socket got. */
static size_t
feed_sink_block(dsd_opts* opts, dsd_state* state, float* block, double hz) {
    fill_tone_block(block, 960U, hz, 3000.0);
    const size_t before = g_sink_len;
    assert(dsd_symbol_test_finalize_unsynced_analog_block(opts, state, block, 960U) == 960U);
    return g_sink_len - before;
}

/* Whether the last @p got samples the socket received are a fresh converter's output for @p block: the converter
   started over from silence. */
static int
sink_block_starts_fresh(int in_hz, const float* block, size_t got) {
    static short want[2048];
    const size_t n = sink_reference(in_hz, block, 960U, want, sizeof(want) / sizeof(want[0]));
    return n == got && memcmp(want, g_sink_samples + (g_sink_len - got), got * sizeof(short)) == 0;
}

/*
 * The monitor's converter starts over from silence wherever the stream it plays breaks: after a block that did not
 * play, after a part-collected block was dropped, at a reception boundary and at a retune. Blocks that play one after
 * another run on in one stream. The -6 raw WAV runs on across a reception boundary, which drops no input, and starts
 * over only where input was dropped or the stream moved.
 */
static void
test_monitor_converter_starts_over_where_the_stream_breaks(void) {
    enum { IN_RATE = 44100 };

    static dsd_opts opts;
    static dsd_state state;
    install_fake_rtl_hooks(0);
    init_analog_monitor_fixture(&opts, &state);
    opts.wav_sample_rate = IN_RATE;
    opts.rtl_squelch_level = -100.0;
    g_chain_removes_tone = 0;
    g_tone_phase = 0.0;
    g_tone_fs = IN_RATE;
    start_sink_capture(&opts);
    float block[960];

    size_t got = feed_sink_block(&opts, &state, block, 700.0);
    assert(got == 1045U && sink_block_starts_fresh(IN_RATE, block, got));
    got = feed_sink_block(&opts, &state, block, 700.0);
    /* Played right after the first: one stream, so not a fresh start. */
    assert(got >= 1044U && got <= 1045U && !sink_block_starts_fresh(IN_RATE, block, got));

    /* A block that does not play. */
    opts.audio_out = 0;
    assert(feed_sink_block(&opts, &state, block, 700.0) == 0U);
    opts.audio_out = 1;
    got = feed_sink_block(&opts, &state, block, 700.0);
    assert(got == 1045U && sink_block_starts_fresh(IN_RATE, block, got));

    /* A dropped part-collected block. */
    dsd_symbol_analog_block_reset(&state);
    got = feed_sink_block(&opts, &state, block, 700.0);
    assert(got == 1045U && sink_block_starts_fresh(IN_RATE, block, got));

    /* A reception boundary: the first block that plays after it starts over. */
    dsd_analog_rx_reset(&state);
    for (int b = 0; b < 4 && (got = feed_sink_block(&opts, &state, block, 700.0)) == 0U; b++) {}
    assert(got == 1045U && sink_block_starts_fresh(IN_RATE, block, got));

    /* A retune: a new trunk-tuning generation. */
    got = feed_sink_block(&opts, &state, block, 700.0);
    assert(got > 0U && !sink_block_starts_fresh(IN_RATE, block, got));
    dsd_trunk_tuning_generation_advance();
    for (int b = 0; b < 4 && (got = feed_sink_block(&opts, &state, block, 700.0)) == 0U; b++) {}
    assert(got == 1045U && sink_block_starts_fresh(IN_RATE, block, got));
    stop_sink_capture();
    dsd_state_ext_free_all(&state);
    g_chain_removes_tone = 1;
    g_tone_fs = 48000.0;
}

/* -6 records the input in every mode (docs/cli.md): a digital session's unsynced blocks reach the raw WAV with NXDN,
   dPMR or M17 enabled too, under Auto (-fa) and NXDN48 alone (-fi) as with P25 alone (-f1). */
static void
test_raw_wav_records_unsynced_blocks_in_every_mode(void) {
    enum { MODES = 3 };

    static dsd_opts opts;
    static dsd_state state;
    float block[960];
    for (int m = 0; m < MODES; m++) {
        install_fake_rtl_hooks(0);
        init_analog_monitor_fixture(&opts, &state);
        opts.analog_only = 0;
        opts.monitor_input_audio = 0;
        if (m == 0) {
            opts.frame_dstar = opts.frame_x2tdma = opts.frame_p25p1 = opts.frame_p25p2 = opts.frame_nxdn48 = 1;
            opts.frame_nxdn96 = opts.frame_dmr = opts.frame_dpmr = opts.frame_provoice = opts.frame_ysf = 1;
            opts.frame_m17 = 1;
        } else if (m == 1) {
            opts.frame_nxdn48 = 1;
        } else {
            opts.frame_p25p1 = 1;
        }
        char raw_path[DSD_TEST_PATH_MAX];
        opts.wav_out_raw = open_raw_wav_out(raw_path, sizeof(raw_path), RAW_WAV_SINK_RATE);
        assert(opts.wav_out_raw != NULL);
        g_tone_phase = 0.0;
        g_tone_fs = 48000.0;
        fill_tone_block(block, 960U, 700.0, 3000.0);
        assert(dsd_symbol_test_finalize_unsynced_analog_block(&opts, &state, block, 960U) == 960U);
        sf_close(opts.wav_out_raw);
        opts.wav_out_raw = NULL;
        SF_INFO info;
        DSD_MEMSET(&info, 0, sizeof(info));
        SNDFILE* wav = sf_open(raw_path, SFM_READ, &info);
        assert(wav != NULL);
        sf_close(wav);
        if (info.frames != 960) {
            DSD_FPRINTF(stderr, "raw WAV in mode %d: %lld frames, want 960\n", m, (long long)info.frames);
        }
        assert(info.frames == 960);
        (void)remove(raw_path);
        dsd_state_ext_free_all(&state);
    }
}

/* The -6 raw WAV across the same events: every block is written, and the converter starts over only where input was
   dropped (a dropped part-collected block) or the stream moved (a retune), never at a reception boundary. */
static void
test_raw_wav_runs_on_across_a_reception_boundary(void) {
    enum { IN_RATE = 44100, BLOCKS = 8 };

    static dsd_opts opts;
    static dsd_state state;
    static float in[BLOCKS * 960];
    install_fake_rtl_hooks(0);
    init_analog_monitor_fixture(&opts, &state);
    opts.wav_sample_rate = IN_RATE;
    char raw_path[DSD_TEST_PATH_MAX];
    opts.wav_out_raw = open_raw_wav_out(raw_path, sizeof(raw_path), SINK_RATE);
    assert(opts.wav_out_raw != NULL);
    g_tone_phase = 0.0;
    g_tone_fs = IN_RATE;
    for (int b = 0; b < BLOCKS; b++) {
        fill_tone_block(in + (size_t)b * 960U, 960U, 700.0, 3000.0);
    }
    /* Blocks 0-1 | drop | 2-4 (a reception boundary before 4) | retune | 5-7. */
    for (int b = 0; b < BLOCKS; b++) {
        if (b == 2) {
            dsd_symbol_analog_block_reset(&state);
        } else if (b == 4) {
            dsd_analog_rx_reset(&state);
        } else if (b == 5) {
            dsd_trunk_tuning_generation_advance();
        }
        assert(dsd_symbol_test_finalize_unsynced_analog_block(&opts, &state, in + (size_t)b * 960U, 960U) == 960U);
    }
    sf_close(opts.wav_out_raw);
    opts.wav_out_raw = NULL;

    static short want[16384];
    size_t want_len = 0;
    static const int seg_start[] = {0, 2, 5};
    static const int seg_blocks[] = {2, 3, 3};
    for (int s = 0; s < 3; s++) {
        want_len += sink_reference(IN_RATE, in + (size_t)seg_start[s] * 960U, (size_t)seg_blocks[s] * 960U,
                                   want + want_len, sizeof(want) / sizeof(want[0]) - want_len);
    }
    SF_INFO info;
    DSD_MEMSET(&info, 0, sizeof(info));
    SNDFILE* wav = sf_open(raw_path, SFM_READ, &info);
    assert(wav != NULL);
    static short got[16384];
    const sf_count_t n = sf_read_short(wav, got, (sf_count_t)(sizeof(got) / sizeof(got[0])));
    sf_close(wav);
    assert(n == (sf_count_t)want_len && memcmp(got, want, want_len * sizeof(short)) == 0);
    (void)remove(raw_path);
    dsd_state_ext_free_all(&state);
    g_tone_fs = 48000.0;
}

/* Push @p n samples of a tone through the unsynced path, one at a time as getSymbol() does. */
static void
push_sink_samples(dsd_opts* opts, dsd_state* state, int n) {
    float s[1];
    for (int i = 0; i < n; i++) {
        fill_tone_block(s, 1U, 300.0, 3000.0);
        dsd_symbol_test_push_unsynced_analog_sample(opts, state, s[0]);
    }
}

/* Issue #574: whether the audible-audio stamp holds a note since its last reset is @p want; a FAIL line names @p what
   when it is not. */
static int
sink_stamp_is(int want, const char* what) {
    uint64_t stamp = 0U;
    dsd_audio_activity_read(&stamp, NULL);
    const int stamped = stamp != 0U;
    if (stamped != want) {
        DSD_FPRINTF(stderr, "FAIL: %s: stamp %d want %d\n", what, stamped, want);
    }
    return stamped == want;
}

/* A monitor at @p in_hz with the UDP socket and a -6 raw WAV capturing. */
static void
start_mixed_rate_case(dsd_opts* opts, dsd_state* state, int audio_in_type, int in_hz, char* raw_path,
                      size_t raw_path_size) {
    install_fake_rtl_hooks(0);
    init_analog_monitor_fixture(opts, state);
    opts->audio_in_type = audio_in_type;
    opts->wav_sample_rate = in_hz;
    opts->pulse_digi_rate_in = 48000;
    opts->rtl_squelch_level = -100.0;
    g_chain_removes_tone = 0;
    g_tone_phase = 0.0;
    g_tone_fs = in_hz;
    start_sink_capture(opts);
    opts->wav_out_raw = open_raw_wav_out(raw_path, raw_path_size, SINK_RATE);
    assert(opts->wav_out_raw != NULL);
}

static sf_count_t
finish_mixed_rate_case(dsd_opts* opts, dsd_state* state, const char* raw_path) {
    sf_close(opts->wav_out_raw);
    opts->wav_out_raw = NULL;
    const sf_count_t frames = raw_wav_frames(raw_path, NULL);
    (void)remove(raw_path);
    stop_sink_capture();
    dsd_state_ext_free_all(state);
    g_chain_removes_tone = 1;
    g_tone_fs = 48000.0;
    return frames;
}

/*
 * A rate change that lands while a block fills, with no reception boundary announced (a config apply, an input
 * switch), leaves a block whose samples ran at two rates: at either rate part of it would play at the wrong speed, so
 * it is neither played nor written to the -6 WAV, and the next block, wholly at the new rate, starts the converters
 * over. Before the fix the mixed block played. The same holds for a round trip inside one block, which leaves the
 * finishing rate where it started, and for a backend switch that leaves the configured PCM rate alone (TCP at 2500 Hz,
 * Pulse at 48 kHz, TCP again).
 */
static void
test_mixed_rate_block_neither_plays_nor_records(void) {
    static dsd_opts opts;
    static dsd_state state;
    char raw_path[DSD_TEST_PATH_MAX];

    start_mixed_rate_case(&opts, &state, AUDIO_IN_WAV, 2500, raw_path, sizeof(raw_path));
    push_sink_samples(&opts, &state, 960);
    const size_t first = sink_outputs(2500, 960U);
    assert(g_sink_len == first);
    push_sink_samples(&opts, &state, 959);
    dsd_opts_apply_input_sample_rate(&opts, 44100);
    g_tone_fs = 44100.0;
    push_sink_samples(&opts, &state, 1);
    assert(state.analog_sample_counter == 0 && g_sink_len == first);
    push_sink_samples(&opts, &state, 960);
    assert(g_sink_len == first + sink_outputs(44100, 960U));
    assert(finish_mixed_rate_case(&opts, &state, raw_path) == (sf_count_t)(first + sink_outputs(44100, 960U)));

    start_mixed_rate_case(&opts, &state, AUDIO_IN_WAV, 2500, raw_path, sizeof(raw_path));
    push_sink_samples(&opts, &state, 300);
    dsd_opts_apply_input_sample_rate(&opts, 4000);
    push_sink_samples(&opts, &state, 300);
    dsd_opts_apply_input_sample_rate(&opts, 2500);
    push_sink_samples(&opts, &state, 360);
    assert(state.analog_sample_counter == 0 && g_sink_len == 0U);
    assert(finish_mixed_rate_case(&opts, &state, raw_path) == 0);

    start_mixed_rate_case(&opts, &state, AUDIO_IN_TCP, 2500, raw_path, sizeof(raw_path));
    push_sink_samples(&opts, &state, 300);
    opts.audio_in_type = AUDIO_IN_PULSE;
    dsd_opts_note_pcm_stream(&opts);
    push_sink_samples(&opts, &state, 300);
    opts.audio_in_type = AUDIO_IN_TCP;
    dsd_opts_note_pcm_stream(&opts);
    push_sink_samples(&opts, &state, 360);
    assert(opts.wav_sample_rate == 2500 && state.analog_sample_counter == 0 && g_sink_len == 0U);
    assert(finish_mixed_rate_case(&opts, &state, raw_path) == 0);
}

/* A rate a transaction sets and restores before another sample is read (a config apply onto the same open file, a
   failed switch rolling back) leaves the block whole: it plays and is recorded, at 48 kHz unconverted. */
static void
test_provisional_rate_keeps_the_block(void) {
    static dsd_opts opts;
    static dsd_state state;
    char raw_path[DSD_TEST_PATH_MAX];
    start_mixed_rate_case(&opts, &state, AUDIO_IN_WAV, 48000, raw_path, sizeof(raw_path));
    push_sink_samples(&opts, &state, 500);
    dsd_opts_apply_input_sample_rate(&opts, 96000);
    dsd_opts_apply_input_sample_rate(&opts, 48000);
    push_sink_samples(&opts, &state, 200);
    dsd_opts_apply_input_sample_rate(&opts, 44100);
    dsd_opts_note_pcm_stream(&opts);
    dsd_opts_apply_input_sample_rate(&opts, 48000);
    dsd_opts_note_pcm_stream(&opts);
    push_sink_samples(&opts, &state, 260);
    assert(state.analog_sample_counter == 0 && g_sink_len == 960U && g_sink_writes == 1U);
    assert(finish_mixed_rate_case(&opts, &state, raw_path) == 960);
}

/* A rate the converter cannot take (below 1 kHz) is not written at the wrong speed: the analog outputs stay silent,
   with one error naming the rate, and the audible-audio stamp (issue #574) notes nothing, as no output received a
   sample. 1 kHz converts, plays and stamps. */
static void
test_unconvertible_rate_stays_silent(void) {
    static dsd_opts opts;
    static dsd_state state;
    char raw_path[DSD_TEST_PATH_MAX];
    dsd_audio_activity_arm();
    start_mixed_rate_case(&opts, &state, AUDIO_IN_WAV, 999, raw_path, sizeof(raw_path));
    dsd_audio_activity_reset();
    g_analog_output_errors_seen = 0;
    push_sink_samples(&opts, &state, 3 * 960);
    assert(g_sink_len == 0U && g_analog_output_errors_seen == 1);
    assert(sink_stamp_is(0, "999 Hz, muted at the sink"));
    assert(finish_mixed_rate_case(&opts, &state, raw_path) == 0);

    start_mixed_rate_case(&opts, &state, AUDIO_IN_WAV, 1000, raw_path, sizeof(raw_path));
    dsd_audio_activity_reset();
    push_sink_samples(&opts, &state, 960);
    assert(g_sink_len == sink_outputs(1000, 960U) && g_sink_len == (size_t)960U * 48U);
    assert(sink_stamp_is(1, "1 kHz, converted and written"));
    assert(finish_mixed_rate_case(&opts, &state, raw_path) == (sf_count_t)(960 * 48));
    dsd_audio_activity_reset();
}

/* With no memory for the converters, a block to convert is muted with one error for its rate: the same rate does not
   say it again, another rate or a later session does. Once the memory is there, blocks convert again. A muted block
   notes no audible audio (issue #574); a converted one does. */
static void
test_sink_allocation_failure_is_said_once_per_rate(void) {
    static dsd_opts opts;
    static dsd_state state;
    char raw_path[DSD_TEST_PATH_MAX];
    dsd_audio_activity_arm();
    start_mixed_rate_case(&opts, &state, AUDIO_IN_WAV, 44100, raw_path, sizeof(raw_path));
    dsd_audio_activity_reset();
    dsd_analog_sink_test_fail_alloc(1);
    g_analog_output_errors_seen = 0;
    push_sink_samples(&opts, &state, 2 * 960);
    assert(g_sink_len == 0U && g_analog_output_errors_seen == 1);
    assert(sink_stamp_is(0, "44.1 kHz, no memory to convert"));
    dsd_opts_apply_input_sample_rate(&opts, 96000);
    g_tone_fs = 96000.0;
    push_sink_samples(&opts, &state, 960);
    assert(g_sink_len == 0U && g_analog_output_errors_seen == 2);
    assert(sink_stamp_is(0, "96 kHz, no memory to convert"));
    dsd_analog_sink_test_fail_alloc(0);
    push_sink_samples(&opts, &state, 960);
    assert(g_sink_len == 480U && g_analog_output_errors_seen == 2);
    assert(sink_stamp_is(1, "96 kHz, memory back, converted and written"));
    assert(finish_mixed_rate_case(&opts, &state, raw_path) == 480);

    /* A later decoder session at a rate an earlier one named says it again. */
    start_mixed_rate_case(&opts, &state, AUDIO_IN_WAV, 96000, raw_path, sizeof(raw_path));
    dsd_audio_activity_reset();
    dsd_analog_sink_test_fail_alloc(1);
    push_sink_samples(&opts, &state, 960);
    assert(g_sink_len == 0U && g_analog_output_errors_seen == 3);
    assert(sink_stamp_is(0, "a later session at 96 kHz, no memory to convert"));
    dsd_analog_sink_test_fail_alloc(0);
    assert(finish_mixed_rate_case(&opts, &state, raw_path) == 0);
    dsd_audio_activity_reset();
}

/* --- Issue #756: the NFM call's block input --- */

/* One 960-sample block of a @p hz tone (digital silence for 0) through the partial-block collection the symbol reader
   takes, sample by sample, the tap reading as the block fills. Returns what the NFM call was handed for it. */
static const call_block_seen*
push_call_block(dsd_opts* opts, dsd_state* state, double hz) {
    float block[960];
    if (hz > 0.0) {
        fill_tone_block(block, 960U, hz, 3000.0);
    } else {
        DSD_MEMSET(block, 0, sizeof(block));
    }
    const int before = g_call_blocks;
    assert(state->analog_sample_counter == 0);
    for (unsigned int i = 0; i < 960U; i++) {
        dsd_symbol_test_push_unsynced_analog_sample(opts, state, block[i]);
    }
    assert(g_call_blocks == before + 1);
    return last_call_block();
}

/* The same with every sample carrying the auto squelch's @p flag. */
static const call_block_seen*
push_flagged_call_block(dsd_opts* opts, dsd_state* state, float value, uint8_t flag) {
    const int before = g_call_blocks;
    assert(state->analog_sample_counter == 0);
    for (unsigned int i = 0; i < 960U; i++) {
        dsd_symbol_test_push_unsynced_analog_sample_flag(opts, state, value, flag);
    }
    assert(g_call_blocks == before + 1);
    return last_call_block();
}

/* Blocks [@p first, g_call_blocks) after a carrier went: RECEPTION while the hangover still holds it, then HOLDABLE
   once it has closed, and the hangover lasting its 200 ms to within a block. None crossed a hard boundary, though the
   hangover's end moved the publication's generation. */
static void
expect_hangover_then_holdable(int first, uint32_t boundaries) {
    int hangover = 0;
    for (int i = first; i < g_call_blocks; i++) {
        const call_block_seen* seen = call_block_at(i);
        assert(seen->boundaries == boundaries);
        if (seen->carrier_open) {
            assert(seen->input == DSD_ANALOG_CALL_RECEPTION);
            assert(hangover == i - first); /* the carrier never comes back */
            hangover++;
        } else {
            assert(seen->input == DSD_ANALOG_CALL_HOLDABLE);
        }
    }
    const int hangover_blocks = DSD_ANALOG_CARRIER_HANGOVER_MS / 20;
    assert(hangover >= hangover_blocks - 1 && hangover <= hangover_blocks + 1);
    assert(g_call_blocks - first - hangover >= 5);
    assert(last_call_block()->generation != call_block_at(first)->generation);
}

enum { CALL_WAV_TONE_BLOCKS = 10, CALL_WAV_QUIET_BLOCKS = 25, CALL_WAV_SAMPLES = 960 * 35 };

/* The level squelch, read from a 48 kHz WAV through getSymbol(): tone blocks are the call's reception, and so are the
   hangover's blocks after the tone stops; once the carrier closes, every block is one the call may hold through. The
   hangover's end is an ordinary reset of the core (the generation moves), never a hard boundary. */
static void
test_call_input_follows_the_level_squelch(void) {
    static short samples[CALL_WAV_SAMPLES];
    for (int n = 0; n < CALL_WAV_SAMPLES; n++) {
        samples[n] = n < CALL_WAV_TONE_BLOCKS * 960 ? tone_100_sample(n, 48000) : 0;
    }
    char wav_path[DSD_TEST_PATH_MAX];
    assert(write_mono_wav(wav_path, sizeof(wav_path), "dsdneo_call_input_level", 48000, samples, CALL_WAV_SAMPLES)
           == 0);
    static dsd_opts opts;
    static dsd_state state;
    open_monitor_wav(&opts, &state, wav_path, 48000);
    start_call_capture();
    for (int n = 0; n < CALL_WAV_SAMPLES; n++) {
        (void)getSymbol(&opts, &state, 0);
        assert(exitflag == 0);
    }
    assert(g_call_blocks == CALL_WAV_TONE_BLOCKS + CALL_WAV_QUIET_BLOCKS);
    const uint32_t boundaries = call_block_at(0)->boundaries;
    for (int i = 0; i < CALL_WAV_TONE_BLOCKS; i++) {
        assert(call_block_at(i)->input == DSD_ANALOG_CALL_RECEPTION && call_block_at(i)->boundaries == boundaries);
    }
    expect_hangover_then_holdable(CALL_WAV_TONE_BLOCKS, boundaries);
    stop_call_capture();
    close_monitor_wav(&opts, &state, wav_path);
}

/* The auto squelch's per-sample flags on the RTL monitor: the same, the carrier following the flags rather than the
   level, and an open carrier after the quiet is the call's reception again at once. */
static void
test_call_input_follows_the_flag_squelch(void) {
    static dsd_opts opts;
    static dsd_state state;
    install_fake_rtl_hooks(1);
    init_analog_monitor_fixture(&opts, &state);
    opts.audio_in_type = AUDIO_IN_RTL;
    opts.rtl_squelch_mode = DSD_SQUELCH_MODE_AUTO;
    opts.rtl_squelch_margin_db = 10;
    opts.rtl_squelch_level = 2.0; /* above rtl_pwr: the level squelch would close */
    g_chain_removes_tone = 0;
    dsd_trunk_tuning_requests_reset();
    start_call_capture();
    for (int b = 0; b < 5; b++) {
        assert(push_flagged_call_block(&opts, &state, 1000.0f, 0U)->input == DSD_ANALOG_CALL_RECEPTION);
    }
    const int quiet = g_call_blocks;
    const uint32_t boundaries = last_call_block()->boundaries;
    for (int b = 0; b < 25; b++) {
        (void)push_flagged_call_block(&opts, &state, 1000.0f, (uint8_t)DSD_SQUELCH_FLAG_CLOSED);
    }
    expect_hangover_then_holdable(quiet, boundaries);
    const call_block_seen* seen = push_flagged_call_block(&opts, &state, 1000.0f, 0U);
    assert(seen->input == DSD_ANALOG_CALL_RECEPTION && seen->boundaries == boundaries);
    stop_call_capture();
    opts.rtl_squelch_mode = DSD_SQUELCH_MODE_LEVEL;
    g_chain_removes_tone = 1;
    install_fake_rtl_hooks(0);
    dsd_state_ext_free_all(&state);
}

/* Issue #667 D8: the AM monitor's blocks are calls' inputs as the FM monitor's are (the tracker admits the monitor tap,
   FM or AM): an open carrier is the call's reception, and so is its hangover, then blocks it may hold through; a
   carrier that comes back is the reception again. The tone policy never runs on AM, so no block waits on it. */
static void
test_call_input_on_the_am_monitor(void) {
    static dsd_opts opts;
    static dsd_state state;
    install_fake_rtl_hooks(1);
    init_analog_monitor_fixture(&opts, &state);
    opts.audio_in_type = AUDIO_IN_RTL;
    set_monitor_kind(&opts, DSD_ANALOG_DEMOD_AM);
    opts.rtl_squelch_mode = DSD_SQUELCH_MODE_AUTO;
    opts.rtl_squelch_margin_db = 10;
    opts.rtl_squelch_level = 2.0;
    g_chain_removes_tone = 0;
    dsd_trunk_tuning_requests_reset();
    start_call_capture();
    for (int b = 0; b < 5; b++) {
        assert(push_flagged_call_block(&opts, &state, 1000.0f, 0U)->input == DSD_ANALOG_CALL_RECEPTION);
    }
    const int quiet = g_call_blocks;
    const uint32_t boundaries = last_call_block()->boundaries;
    for (int b = 0; b < 25; b++) {
        (void)push_flagged_call_block(&opts, &state, 1000.0f, (uint8_t)DSD_SQUELCH_FLAG_CLOSED);
    }
    expect_hangover_then_holdable(quiet, boundaries);
    const call_block_seen* seen = push_flagged_call_block(&opts, &state, 1000.0f, 0U);
    assert(seen->input == DSD_ANALOG_CALL_RECEPTION && seen->boundaries == boundaries);
    stop_call_capture();
    opts.rtl_squelch_mode = DSD_SQUELCH_MODE_LEVEL;
    set_monitor_kind(&opts, DSD_ANALOG_DEMOD_FM);
    g_chain_removes_tone = 1;
    install_fake_rtl_hooks(0);
    dsd_state_ext_free_all(&state);
}

/* @p blocks blocks of a @p hz tone under a list policy: a carrier still being checked is PENDING (a block a call may
   hold through, and a reception's lead-in before it is a call, issue #667), one the policy passed is its reception,
   and one it rejected breaks it. Returns how many blocks were checked. */
static int
push_policy_call_blocks(dsd_opts* opts, dsd_state* state, int blocks, double hz) {
    int checked = 0;
    for (int b = 0; b < blocks; b++) {
        const call_block_seen* seen = push_call_block(opts, state, hz);
        assert(seen->carrier_open == 1 || b == 0);
        if (!seen->carrier_open) {
            assert(seen->input == DSD_ANALOG_CALL_HOLDABLE);
        } else if (seen->gate == DSD_ANALOG_TONE_GATE_PENDING) {
            assert(seen->input == DSD_ANALOG_CALL_PENDING);
            checked++;
        } else if (seen->gate == DSD_ANALOG_TONE_GATE_ALLOWED) {
            assert(seen->input == DSD_ANALOG_CALL_RECEPTION);
        } else {
            assert(seen->gate == DSD_ANALOG_TONE_GATE_REJECTED && seen->input == DSD_ANALOG_CALL_BREAK);
        }
    }
    return checked;
}

/* The real tone detector and policy: PENDING is PENDING, ALLOWED is reception, REJECTED is a break, and a block list
   that passes a carrier for carrying no tone at all makes it reception like any other pass. */
static void
test_call_input_follows_the_tone_policy(void) {
    static dsd_opts opts;
    static dsd_state state;
    const int window_blocks = DSD_ANALOG_TONE_WINDOW_MS / 20;

    install_fake_rtl_hooks(0);
    init_analog_monitor_fixture(&opts, &state);
    set_tone_policy(&opts, DSD_TONE_FILTER_ALLOW, "100.0");
    start_call_capture();
    assert(push_policy_call_blocks(&opts, &state, 40, 100.0) >= 1);
    assert(state.analog_rx.gate == DSD_ANALOG_TONE_GATE_ALLOWED
           && last_call_block()->input == DSD_ANALOG_CALL_RECEPTION);
    dsd_state_ext_free_all(&state);

    init_analog_monitor_fixture(&opts, &state);
    set_tone_policy(&opts, DSD_TONE_FILTER_ALLOW, "67.0");
    g_call_blocks = 0;
    assert(push_policy_call_blocks(&opts, &state, 40, 100.0) >= 1);
    assert(state.analog_rx.gate == DSD_ANALOG_TONE_GATE_REJECTED && last_call_block()->input == DSD_ANALOG_CALL_BREAK);
    dsd_state_ext_free_all(&state);

    init_analog_monitor_fixture(&opts, &state);
    set_tone_policy(&opts, DSD_TONE_FILTER_BLOCK, "100.0");
    g_call_blocks = 0;
    assert(push_policy_call_blocks(&opts, &state, window_blocks + 10, 1000.0) >= window_blocks - 1);
    assert(state.analog_rx.gate == DSD_ANALOG_TONE_GATE_ALLOWED && state.analog_rx.gate_no_tone == 1);
    assert(last_call_block()->input == DSD_ANALOG_CALL_RECEPTION);

    opts.analog_tone_filter = DSD_TONE_FILTER_OFF;
    stop_call_capture();
    dsd_state_ext_free_all(&state);
}

/* Hard boundaries on 48 kHz PCM. A retune unresolved, or a rigctl passband change the tap has not read past yet, leaves
   the receiver on a channel other than the one the tap judged: dsd_analog_rx_boundaries_current() says so at once, and
   the block completing then breaks the call, the published carrier open or not. Each boundary the tap then reads
   past, and an announced reset at a block boundary with nothing collected, moves the published boundaries epoch. */
static void
test_call_input_breaks_at_a_hard_boundary(void) {
    static dsd_opts opts;
    static dsd_state state;
    install_fake_rtl_hooks(0);
    init_analog_monitor_fixture(&opts, &state);
    dsd_trunk_tuning_requests_reset();
    g_pcm_passband_hz = 25000;
    dsd_rigctl_query_hooks hooks = {0};
    hooks.get_passband_hz = fake_pcm_passband;
    dsd_rigctl_query_hooks_set(hooks);
    start_call_capture();
    /* Before the tap has run there is nothing to compare. */
    assert(dsd_analog_rx_boundaries_current(&opts, &state) == 1);
    assert(dsd_analog_rx_boundaries_current(NULL, &state) == 0 && dsd_analog_rx_boundaries_current(&opts, NULL) == 0);
    for (int b = 0; b < 5; b++) {
        (void)push_call_block(&opts, &state, 100.0);
    }
    assert(last_call_block()->input == DSD_ANALOG_CALL_RECEPTION);
    assert(dsd_analog_rx_boundaries_current(&opts, &state) == 1);
    uint32_t boundaries = state.analog_rx.boundaries;

    /* A retune in flight: the carrier the tap published is still open, but it is the channel being left. */
    const uint64_t request = dsd_trunk_tuning_request_begin();
    assert(dsd_analog_rx_boundaries_current(&opts, &state) == 0 && dsd_analog_rx_carrier_open_now(&opts, &state) == 0);
    const call_block_seen* seen = push_call_block(&opts, &state, 100.0);
    assert(seen->input == DSD_ANALOG_CALL_BREAK && seen->carrier_open == 1 && seen->boundaries == boundaries);
    /* Landed: the block that straddles its completion breaks too, and the tap has read past the move. */
    dsd_trunk_tuning_request_complete(request, DSD_TRUNK_TUNE_RESULT_OK);
    assert(dsd_analog_rx_boundaries_current(&opts, &state) == 0);
    seen = push_call_block(&opts, &state, 100.0);
    assert(seen->input == DSD_ANALOG_CALL_BREAK && seen->boundaries != boundaries);
    boundaries = seen->boundaries;
    assert(dsd_analog_rx_boundaries_current(&opts, &state) == 1);
    seen = push_call_block(&opts, &state, 100.0);
    assert(seen->input == DSD_ANALOG_CALL_RECEPTION && seen->boundaries == boundaries);

    /* A width-only change on the rigctl peer (a scan row's width edited live, issue #628). */
    g_pcm_passband_hz = 12500;
    assert(dsd_analog_rx_boundaries_current(&opts, &state) == 0 && dsd_analog_rx_carrier_open_now(&opts, &state) == 0);
    seen = push_call_block(&opts, &state, 100.0);
    assert(seen->input == DSD_ANALOG_CALL_BREAK && seen->boundaries != boundaries);
    boundaries = seen->boundaries;
    seen = push_call_block(&opts, &state, 100.0);
    assert(seen->input == DSD_ANALOG_CALL_RECEPTION && seen->boundaries == boundaries);

    /* An announced reset (a TCP reconnect, a scan row commit) at a block boundary, nothing collected: no block straddles
       it, but the epoch moves with it, and the next block carries the move. */
    assert(state.analog_sample_counter == 0);
    dsd_analog_rx_reset(&state);
    assert(state.analog_rx.boundaries != boundaries);
    boundaries = state.analog_rx.boundaries;
    seen = push_call_block(&opts, &state, 100.0);
    assert(seen->boundaries == boundaries);

    stop_call_capture();
    g_pcm_passband_hz = 25000;
    dsd_rigctl_query_hooks_set((dsd_rigctl_query_hooks){0});
    dsd_trunk_tuning_requests_reset();
    dsd_state_ext_free_all(&state);
}

/* An analog profile the RTL stream applied (a width-only change) is a hard boundary as well. */
static void
test_call_input_breaks_at_an_rtl_profile_change(void) {
    static dsd_opts opts;
    static dsd_state state;
    install_fake_rtl_hooks(1);
    init_analog_monitor_fixture(&opts, &state);
    opts.audio_in_type = AUDIO_IN_RTL;
    g_fake_rtl_analog_width_hz = 12500;
    dsd_trunk_tuning_requests_reset();
    start_call_capture();
    for (int b = 0; b < 5; b++) {
        (void)push_call_block(&opts, &state, 100.0);
    }
    assert(last_call_block()->input == DSD_ANALOG_CALL_RECEPTION);
    const uint32_t boundaries = state.analog_rx.boundaries;
    g_fake_rtl_analog_width_hz = 8000;
    assert(dsd_analog_rx_boundaries_current(&opts, &state) == 0);
    const call_block_seen* seen = push_call_block(&opts, &state, 100.0);
    assert(seen->input == DSD_ANALOG_CALL_BREAK && seen->boundaries != boundaries);
    const uint32_t moved = seen->boundaries;
    assert(dsd_analog_rx_boundaries_current(&opts, &state) == 1);
    seen = push_call_block(&opts, &state, 100.0);
    assert(seen->input == DSD_ANALOG_CALL_RECEPTION && seen->boundaries == moved);
    stop_call_capture();
    g_fake_rtl_analog_width_hz = 12500;
    install_fake_rtl_hooks(0);
    dsd_state_ext_free_all(&state);
}

/* Push live 8192 Hz samples of seeded noise (a carrier with no tone) until the monitor block in hand is complete. */
static void
complete_live_noise_block(dsd_opts* opts, dsd_state* state, uint32_t* rng) {
    const int before = g_call_blocks;
    do {
        push_stream_sample(opts, state, noise_sample(rng));
    } while (g_call_blocks == before);
}

/*
 * A pause in a live stream moves the boundaries epoch, also where nothing else could show it (issue #756, B6). On
 * 8192 Hz UDP one 960-sample block is about 117 ms, read by the tap about every 20 ms. The stream pauses for a second
 * part-way through a block: the read the pause is seen on is dropped and resets the carrier, but a carrier arriving
 * after the pause opens it again on the next read, and the block ends with the carrier open and no straddle marked.
 * Today that block is RECEPTION -- the old reception's last samples and the new one's first in one block -- so only
 * the epoch, which moved inside it, tells the engine the input crossed a boundary. A pause at a block boundary moves
 * it the same way.
 */
static void
test_call_input_epoch_moves_at_a_stream_pause(void) {
    static dsd_opts opts;
    static dsd_state state;
    install_fake_rtl_hooks(0);
    init_analog_monitor_fixture(&opts, &state);
    opts.audio_in_type = AUDIO_IN_UDP;
    opts.wav_sample_rate = MID_PAUSE_RATE;
    dsd_analog_rx_test_set_clock(fake_now_ms);
    g_stream_base_ms = 500000U;
    g_stream_samples = 0U;
    start_call_capture();

    int n = 0;
    for (; n < 9 * RESET_WAV_BLOCK; n++) {
        push_stream_sample(&opts, &state, tone_100_sample(n, MID_PAUSE_RATE));
    }
    assert(g_call_blocks == 9 && last_call_block()->input == DSD_ANALOG_CALL_RECEPTION);
    const uint32_t boundaries = last_call_block()->boundaries;
    /* Part of a block arrives (one read's worth and a little more), then the producer goes quiet for a second. */
    for (int i = 0; i < 200; i++, n++) {
        push_stream_sample(&opts, &state, tone_100_sample(n, MID_PAUSE_RATE));
    }
    assert(state.analog_rx.boundaries == boundaries && state.analog_rx.carrier_open == 1);
    g_stream_base_ms += 1000U;
    uint32_t rng = 0x756U;
    complete_live_noise_block(&opts, &state, &rng);
    const call_block_seen* seen = last_call_block();
    assert(seen->input == DSD_ANALOG_CALL_RECEPTION && seen->carrier_open == 1);
    assert(seen->boundaries != boundaries);
    const uint32_t after_pause = seen->boundaries;
    complete_live_noise_block(&opts, &state, &rng);
    assert(last_call_block()->input == DSD_ANALOG_CALL_RECEPTION && last_call_block()->boundaries == after_pause);

    /* A pause at a block boundary. */
    assert(state.analog_sample_counter == 0);
    g_stream_base_ms += 1000U;
    complete_live_noise_block(&opts, &state, &rng);
    assert(last_call_block()->boundaries != after_pause);

    stop_call_capture();
    dsd_analog_rx_test_set_clock(NULL);
    dsd_state_ext_free_all(&state);
}

/* --- Issue #668: the NFM call's block descriptor, tone eligibility inside a block (B6), the sink lanes' generation --- */

/* Floating-point closeness for samples the stub chain passes through or the real AGC computes the same way twice. */
static int
sample_near(float got, float want) {
    return fabsf(got - want) <= 1e-3f;
}

/* The verdict each publication of the tap is replaced with while a test scripts it (DSD_ANALOG_TONE_GATE_*), or -1 for
   the policy's own (dsd_analog_rx_test_set_gate()). */
static int g_scripted_gate = -1;

static int
scripted_gate(int published) {
    return g_scripted_gate >= 0 ? g_scripted_gate : published;
}

/* 8192 Hz input: a 960-sample monitor block is about 117 ms, read by the tap every 164 samples (20 ms), its sixth read
   (140 samples, from 820) taken by the finalize step. B6_AT_READn is where read n starts. */
enum {
    B6_RATE = 8192,
    B6_READ = 164,
    B6_READS = 6,
    B6_AT_READ2 = 2 * B6_READ,
    B6_AT_READ3 = 3 * B6_READ,
    B6_AT_READ5 = 5 * B6_READ,
};

/* Sample @p n of a 1 kHz tone of @p amp at 8192 Hz: voice-band audio the stub chain passes as it is. */
static float
b6_sample(int n, double amp) {
    return (float)(amp * sin(2.0 * M_PI * 1000.0 * (double)n / (double)B6_RATE));
}

/* One 960-sample block at 8192 Hz, sample by sample as the symbol reader takes it, auto-squelch flags open when
   @p flagged: read r carries @p amps[r] of tone (0: silence) and publishes @p gates[r]. Returns what the NFM call was
   handed. */
static const call_block_seen*
push_scripted_block(dsd_opts* opts, dsd_state* state, const int* gates, const double* amps, int flagged) {
    const int before = g_call_blocks;
    assert(state->analog_sample_counter == 0);
    for (int i = 0; i < 960; i++) {
        const int read = i / B6_READ;
        g_scripted_gate = gates[read];
        if (flagged) {
            dsd_symbol_test_push_unsynced_analog_sample_flag(opts, state, b6_sample(i, amps[read]), 0U);
        } else {
            dsd_symbol_test_push_unsynced_analog_sample(opts, state, b6_sample(i, amps[read]));
        }
    }
    g_scripted_gate = -1;
    assert(g_call_blocks == before + 1);
    return last_call_block();
}

/* A block whose every read publishes @p gate, @p amp of tone throughout: the gate the next block begins under. */
static const call_block_seen*
push_gated_block(dsd_opts* opts, dsd_state* state, int gate, double amp, int flagged) {
    const int gates[B6_READS] = {gate, gate, gate, gate, gate, gate};
    const double amps[B6_READS] = {amp, amp, amp, amp, amp, amp};
    return push_scripted_block(opts, state, gates, amps, flagged);
}

/* The FM monitor on 8192 Hz PCM under the level squelch (open over any audio), the stub chain passing audio as it is,
   the verdicts scripted and the NFM call's blocks captured. */
static void
start_b6_case(dsd_opts* opts, dsd_state* state) {
    install_fake_rtl_hooks(0);
    init_analog_monitor_fixture(opts, state);
    opts->wav_sample_rate = B6_RATE;
    g_chain_removes_tone = 0;
    dsd_analog_rx_test_set_gate(scripted_gate);
    start_call_capture();
}

/* The same on the RTL monitor at 8192 Hz under the auto squelch, whose per-sample flags gate each run. */
static void
start_b6_flagged_case(dsd_opts* opts, dsd_state* state) {
    start_b6_case(opts, state);
    install_fake_rtl_hooks(1);
    g_fake_rtl_rate_hz = B6_RATE;
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->rtl_squelch_mode = DSD_SQUELCH_MODE_AUTO;
    opts->rtl_squelch_margin_db = 10;
    opts->rtl_squelch_level = 2.0; /* above rtl_pwr: only the flags open it */
    dsd_trunk_tuning_requests_reset();
}

static void
finish_b6_case(dsd_opts* opts, dsd_state* state) {
    stop_call_capture();
    dsd_analog_rx_test_set_gate(NULL);
    g_scripted_gate = -1;
    g_chain_removes_tone = 1;
    g_chain_agc = NULL;
    g_fake_rtl_rate_hz = 48000U;
    opts->rtl_squelch_mode = DSD_SQUELCH_MODE_LEVEL;
    install_fake_rtl_hooks(0);
    dsd_udp_audio_hooks_set((dsd_udp_audio_hooks){0});
    dsd_state_ext_free_all(state);
}

/* Every sample of @p seen before @p end is silence. */
static int
call_block_silent_before(const call_block_seen* seen, size_t end) {
    for (size_t i = 0; i < end && i < seen->count; i++) {
        if (!sample_near(seen->samples[i], 0.0f)) {
            return 0;
        }
    }
    return 1;
}

/* The 48 kHz speaker output of an 8192 Hz block whose first @p prefix samples are silence: silent over the converted
   prefix (past the converter's history of the block before, which may still ring into its first outputs), and
   sounding after it. */
static int
played_silent_over_prefix(size_t prefix) {
    const size_t played = g_played_len / sizeof(short);
    const size_t out_prefix = (prefix * 48000U) / (size_t)B6_RATE;
    static short out[64U * 960U];
    DSD_MEMCPY(out, g_played, g_played_len);
    if (played <= out_prefix + 96U) {
        return 0;
    }
    for (size_t i = out_prefix / 2U; i + 48U < out_prefix; i++) {
        if (out[i] != 0) {
            return 0;
        }
    }
    int sounding = 0;
    for (size_t i = out_prefix + 96U; i < played; i++) {
        sounding |= abs(out[i]) > 100;
    }
    return sounding;
}

typedef struct {
    const char* what;
    size_t eligible_from;
    int entry;
    int input;
    int gates[B6_READS];
} b6_case;

/* B6: a block whose tone verdict changes while it fills. Each verdict a read publishes describes that read's samples
   (from the read's start), so the block is eligible from the start of the read after which the gate stayed OFF or
   ALLOWED; the gate the block began under covers it only until its first read. The samples before that point are
   silence in what the NFM call is handed and in what the speaker plays; the rest plays and records as before. A block
   that ends PENDING is not eligible at all (eligible_from = count) and stays as the call's holdable block was. */
static void
test_tone_verdict_inside_a_block_cuts_its_ineligible_start(void) {
    enum { P = DSD_ANALOG_TONE_GATE_PENDING, A = DSD_ANALOG_TONE_GATE_ALLOWED, R = DSD_ANALOG_TONE_GATE_REJECTED };

    static const b6_case cases[] = {
        {"pending from block entry, allowed at read 2", B6_AT_READ2, P, DSD_ANALOG_CALL_RECEPTION, {P, P, A, A, A, A}},
        {"pending from block entry, allowed at read 0", 0, P, DSD_ANALOG_CALL_RECEPTION, {A, A, A, A, A, A}},
        {"rejected, then allowed at read 3", B6_AT_READ3, R, DSD_ANALOG_CALL_RECEPTION, {R, R, R, A, A, A}},
        {"allowed, tone lost, allowed again", B6_AT_READ3, A, DSD_ANALOG_CALL_RECEPTION, {A, P, P, A, A, A}},
        {"allowed only at the finalize read", B6_AT_READ5, P, DSD_ANALOG_CALL_RECEPTION, {P, P, P, P, P, A}},
        {"allowed throughout", 0, A, DSD_ANALOG_CALL_RECEPTION, {A, A, A, A, A, A}},
        /* A tone checked again under the open carrier: PENDING, a hold or a lead-in to the call (issue #667). */
        {"tone lost at the last read", 960, A, DSD_ANALOG_CALL_PENDING, {A, A, A, A, A, P}},
    };
    static const double loud[B6_READS] = {3000.0, 3000.0, 3000.0, 3000.0, 3000.0, 3000.0};
    for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        const b6_case* tc = &cases[c];
        static dsd_opts opts;
        static dsd_state state;
        start_b6_case(&opts, &state);
        start_monitor_capture(&opts);
        (void)push_gated_block(&opts, &state, tc->entry, 3000.0, 0);
        g_played_len = 0;
        const call_block_seen* seen = push_scripted_block(&opts, &state, tc->gates, loud, 0);
        int ok = seen->input == tc->input && seen->eligible_from == tc->eligible_from && seen->count == 960U
                 && seen->sample_rate == B6_RATE;
        if (tc->input == DSD_ANALOG_CALL_RECEPTION) {
            ok = ok && call_block_silent_before(seen, tc->eligible_from) && seen->qualified_carrier == 1;
            ok = ok && sample_near(seen->samples[959], b6_sample(959, 3000.0));
            ok = ok && (tc->eligible_from == 0U || played_silent_over_prefix(tc->eligible_from));
        } else {
            /* Not eligible at all: nothing plays, and the block is handed on as it was. */
            ok = ok && g_played_len == 0U && seen->qualified_carrier == 0
                 && sample_near(seen->samples[100], b6_sample(100, 3000.0));
        }
        if (!ok) {
            DSD_FPRINTF(stderr, "FAIL: B6 %s: input %d eligible_from %zu qualified %d played %zu\n", tc->what,
                        seen->input, seen->eligible_from, seen->qualified_carrier, g_played_len);
        }
        assert(ok);
        finish_b6_case(&opts, &state);
    }
}

/* B6 where the chain's runs are chosen: the ineligible start goes through the chain as a run that does not play, on
   the level path and per sample under the auto squelch, with or without the speaker; the rest keeps its own rules. The
   start is silence in the NFM call's block even when nothing plays or records. */
static void
test_tone_verdict_inside_a_block_splits_the_chain_runs(void) {
    enum { P = DSD_ANALOG_TONE_GATE_PENDING, A = DSD_ANALOG_TONE_GATE_ALLOWED };

    static const int gates[B6_READS] = {P, P, A, A, A, A};
    static const double loud[B6_READS] = {3000.0, 3000.0, 3000.0, 3000.0, 3000.0, 3000.0};
    const size_t prefix = B6_AT_READ2;
    for (int flagged = 0; flagged <= 1; flagged++) {
        static dsd_opts opts;
        static dsd_state state;
        if (flagged) {
            start_b6_flagged_case(&opts, &state);
        } else {
            start_b6_case(&opts, &state);
        }
        start_monitor_capture(&opts);
        (void)push_gated_block(&opts, &state, P, 3000.0, flagged);
        g_chain_runs = 0;
        const call_block_seen* seen = push_scripted_block(&opts, &state, gates, loud, flagged);
        assert(g_chain_runs == 2);
        assert(g_chain_run_len[0] == prefix && g_chain_run_flags[0] == 0U);
        assert(g_chain_run_len[1] == 960U - prefix && g_chain_run_flags[1] == DSD_ANALOG_AUDIO_LEARN);
        assert(seen->input == DSD_ANALOG_CALL_RECEPTION && call_block_silent_before(seen, prefix));
        if (flagged) {
            /* The sink gate ramps in from silence at the eligible point (5 ms), not from the gain before it. */
            assert(fabsf(seen->samples[prefix]) < 100.0f && fabsf(seen->samples[prefix + 41U]) > 0.0f);
        }

        /* Muted, -P recording or not: the same runs, since what the AGC learns does not depend on the output (issue
           #518), and the start is still silence for the call. */
        opts.audio_out = 0;
        for (int recording = 1; recording >= 0; recording--) {
            opts.dmr_stereo_wav = recording;
            (void)push_gated_block(&opts, &state, P, 3000.0, flagged);
            g_chain_runs = 0;
            seen = push_scripted_block(&opts, &state, gates, loud, flagged);
            assert(g_chain_runs == 2 && g_chain_run_len[0] == prefix && g_chain_run_flags[0] == 0U);
            assert(g_chain_run_flags[1] == DSD_ANALOG_AUDIO_LEARN && call_block_silent_before(seen, prefix));
        }
        assert(seen->input == DSD_ANALOG_CALL_RECEPTION && call_block_silent_before(seen, prefix));
        assert(sample_near(seen->samples[959], b6_sample(959, 3000.0)));
        finish_b6_case(&opts, &state);
    }
}

/* The level path's ramp-in after a block's ineligible start (issue #668), on @p x from @p from to @p end: the gain the
   sink gate's 5 ms ramp gives each sample at 8192 Hz, from silence, added up as the DSP adds it. */
static void
level_ramp_in(float* x, size_t from, size_t end) {
    const float up = (float)(1.0 / ((double)B6_RATE * 0.005));
    float gain = 0.0f;
    for (size_t i = from; i < end && gain < 1.0f; i++) {
        gain = fminf(1.0f, gain + up);
        x[i] *= gain;
    }
}

/* Whether two speech AGCs stand at the same point: what they learned and the frame they are in the middle of (the
   samples of it that learn and their power). */
static int
agc_states_match(const dsd_speech_agc* a, const dsd_speech_agc* b) {
    const float sumsq_tol = 1e-6f * fmaxf(1.0f, fmaxf(a->frame_sumsq, b->frame_sumsq));
    return a->frames == b->frames && a->frame_pos == b->frame_pos && a->frame_learn == b->frame_learn
           && fabsf(a->frame_sumsq - b->frame_sumsq) <= sumsq_tol && a->learned.run_len == b->learned.run_len
           && a->learned.commits == b->learned.commits && a->learned.steps == b->learned.steps
           && fabsf(a->learned.gain_db - b->learned.gain_db) <= 1e-6f
           && fabsf(a->learned.noise_floor_db - b->learned.noise_floor_db) <= 1e-6f
           && fabsf(a->learned.atten_db - b->learned.atten_db) <= 1e-6f;
}

/* B6 at the gain stage, through the real speech AGC: a loud start the tone policy rejected, then quiet speech it
   allowed, in one block. The AGC learns nothing from the rejected start: its whole state, and the speech it plays, are
   exactly those of an AGC handed the same samples with the start not learning, and not those of one the start taught
   (which the comparison would tell apart: the partial frame's level counts the start). */
static void
test_tone_rejected_start_leaves_the_agc_alone(void) {
    enum { R = DSD_ANALOG_TONE_GATE_REJECTED, A = DSD_ANALOG_TONE_GATE_ALLOWED };

    static const int gates[B6_READS] = {R, R, R, A, A, A};
    static const double amps[B6_READS] = {20000.0, 20000.0, 20000.0, 300.0, 300.0, 300.0};
    const size_t prefix = B6_AT_READ3;
    static dsd_opts opts;
    static dsd_state state;
    static dsd_speech_agc agc;
    static dsd_speech_agc reference;
    static dsd_speech_agc taught;
    dsd_speech_agc* const agcs[] = {&agc, &reference, &taught};
    for (size_t k = 0; k < sizeof agcs / sizeof agcs[0]; k++) {
        assert(dsd_speech_agc_init(agcs[k], B6_RATE, 0.0f, DSD_SPEECH_AGC_TARGET_DBFS, DSD_SPEECH_AGC_CEILING_DBFS)
               == 0);
    }
    start_b6_case(&opts, &state);
    start_monitor_capture(&opts);
    g_chain_agc = &agc;
    (void)push_gated_block(&opts, &state, R, 0.0, 0);
    const call_block_seen* seen = push_scripted_block(&opts, &state, gates, amps, 0);
    assert(seen->input == DSD_ANALOG_CALL_RECEPTION && seen->eligible_from == prefix);

    /* The reference: the same input, the rejected block and start not learning, the allowed speech learning. */
    static float ref[960];
    static float other[960];
    static uint8_t learn[960];
    DSD_MEMSET(ref, 0, sizeof(ref));
    DSD_MEMSET(other, 0, sizeof(other));
    dsd_speech_agc_process_runs(&reference, ref, 960U, NULL);
    dsd_speech_agc_process_runs(&taught, other, 960U, NULL);
    for (int i = 0; i < 960; i++) {
        ref[i] = b6_sample(i, amps[i / B6_READ]);
        other[i] = ref[i];
        learn[i] = (size_t)i >= prefix ? 1U : 0U;
    }
    dsd_speech_agc_process_runs(&reference, ref, 960U, learn);
    DSD_MEMSET(learn, 1, sizeof(learn));
    dsd_speech_agc_process_runs(&taught, other, 960U, learn);
    assert(agc_states_match(&agc, &reference));
    assert(!agc_states_match(&agc, &taught));
    /* After the gain stage the speech ramps in from silence over 5 ms (issue #668), as under the auto squelch. */
    level_ramp_in(ref, prefix, 960U);
    for (size_t i = prefix; i < 960U; i++) {
        if (!sample_near(seen->samples[i], ref[i])) {
            DSD_FPRINTF(stderr, "FAIL: AGC after a rejected start: sample %zu is %f, held reference %f\n", i,
                        (double)seen->samples[i], (double)ref[i]);
            assert(0);
        }
    }
    assert(call_block_silent_before(seen, prefix));
    finish_b6_case(&opts, &state);
}

enum { LEVEL_CASE_BLOCKS = 100 };

/* What the chain hands the NFM call (and the speaker) for 2 s of a quiet talker on PCM input, through the real speech
   AGC, with the output switches @p audio_out, @p monitor and -P (@p recording). Writes the AGC's learned gain to
   @p gain_db. */
static void
call_audio_through_agc(int audio_out, int monitor, int recording, float* out, float* gain_db) {
    static dsd_opts opts;
    static dsd_state state;
    static dsd_speech_agc agc;
    static float speech[960 * LEVEL_CASE_BLOCKS];
    dsd_test_speech_params p;
    dsd_test_speech_defaults(&p, 91U);
    p.level_dbfs = -40.0;
    assert(dsd_test_synth_speech(speech, sizeof speech / sizeof speech[0], 48000, &p) == 0);
    assert(dsd_speech_agc_init(&agc, 48000, 0.0f, DSD_SPEECH_AGC_TARGET_DBFS, DSD_SPEECH_AGC_CEILING_DBFS) == 0);
    install_fake_rtl_hooks(0);
    init_analog_monitor_fixture(&opts, &state);
    g_chain_removes_tone = 0;
    g_chain_agc = &agc;
    start_call_capture();
    opts.audio_out = audio_out;
    opts.monitor_input_audio = monitor;
    opts.dmr_stereo_wav = recording;
    for (int b = 0; b < LEVEL_CASE_BLOCKS; b++) {
        for (unsigned int i = 0; i < 960U; i++) {
            dsd_symbol_test_push_unsynced_analog_sample(&opts, &state, speech[(size_t)b * 960U + i]);
        }
        DSD_MEMCPY(out + (size_t)b * 960U, last_call_block()->samples, 960U * sizeof(float));
    }
    *gain_db = agc.learned.gain_db;
    stop_call_capture();
    g_chain_agc = NULL;
    g_chain_removes_tone = 1;
    dsd_state_ext_free_all(&state);
}

/* Issue #518: what the AGC learns, and so the level a per-call recording and the speaker get, does not depend on the
   output switches. A quiet talker through the real speech AGC comes out the same, sample for sample, with audio out
   on, with -o null or a muted UI (with and without -P) and with the monitor switch off; the AGC did move the gain, so
   the comparison is not between untouched copies. Before, a muted output without -P froze the AGC. */
static void
test_call_audio_level_ignores_the_output(void) {
    static float want[960 * LEVEL_CASE_BLOCKS];
    static float got[960 * LEVEL_CASE_BLOCKS];
    float want_gain = 0.0f;
    float got_gain = 0.0f;
    call_audio_through_agc(1, 1, 0, want, &want_gain);
    assert(want_gain > 5.0f);
    const int cases[][3] = {{0, 1, 1}, {0, 1, 0}, {1, 0, 0}, {1, 1, 1}};
    for (size_t c = 0; c < sizeof cases / sizeof cases[0]; c++) {
        call_audio_through_agc(cases[c][0], cases[c][1], cases[c][2], got, &got_gain);
        int same = fabsf(got_gain - want_gain) <= 1e-6f;
        for (size_t i = 0; same && i < sizeof want / sizeof want[0]; i++) {
            same = sample_near(got[i], want[i]);
        }
        if (!same) {
            DSD_FPRINTF(stderr, "FAIL: audio_out %d monitor %d -P %d: the call audio differs (gain %.2f, want %.2f)\n",
                        cases[c][0], cases[c][1], cases[c][2], (double)got_gain, (double)want_gain);
            assert(0);
        }
    }
}

/* How many samples a ramp-in at @p up per sample that stands at @p gain still takes to reach full level: the sink gate's
   ramp, added up as the DSP adds it. */
static size_t
ramp_left(float gain, float up) {
    size_t n = 0;
    while (gain < 1.0f) {
        gain = fminf(1.0f, gain + up);
        n++;
    }
    return n;
}

/* Final review I1: the sink gate's ramp-in runs on into the block after the one it began in, and the NFM call is told
   how far (ramp_end): the block's samples are still fading in there (below the block as heard), and from ramp_end on
   they are the block as heard exactly. A block that begins at full gain or from silence has none, and a gate that
   closes before the ramp is done ends it there. */
static void
test_sink_gate_ramp_end_follows_the_ramp(void) {
    static dsd_opts opts;
    static dsd_state state;
    install_fake_rtl_hooks(1);
    init_analog_monitor_fixture(&opts, &state);
    opts.audio_in_type = AUDIO_IN_RTL;
    opts.rtl_squelch_mode = DSD_SQUELCH_MODE_AUTO;
    opts.rtl_squelch_margin_db = 10;
    opts.rtl_squelch_level = 2.0;
    opts.dmr_stereo_wav = 1;
    opts.analog_record_preroll_ms = 200;
    g_chain_removes_tone = 0;
    dsd_trunk_tuning_requests_reset();
    start_call_capture();
    const float up = (float)(1.0 / (48000.0 * 0.005));
    float gain = 0.0f;
    for (int i = 0; i < 5; i++) {
        gain = fminf(1.0f, gain + up);
    }
    const size_t want = ramp_left(gain, up);
    for (int closes = 0; closes < 2; closes++) {
        feed_flagged_block(&opts, &state, 1000.0f, 0U, 960U);
        feed_flagged_block(&opts, &state, 1000.0f, 0U, 955U); /* the gate opens on the block's last 5 samples */
        assert(last_call_block()->has_heard && last_call_block()->ramp_end == 0U);
        feed_flagged_block(&opts, &state, 1000.0f, closes ? 10U : 960U, 960U);
        const call_block_seen* seen = last_call_block();
        const size_t end = closes ? 10U : want;
        if (seen->ramp_end != end) {
            DSD_FPRINTF(stderr, "FAIL: ramp_end %zu, want %zu\n", seen->ramp_end, end);
            assert(0);
        }
        /* Fading in up to the ramp's last sample, which reaches full level. */
        for (size_t i = 0; i + (closes ? 0U : 1U) < end; i++) {
            assert(fabsf(seen->samples[i]) < fabsf(seen->heard[i]));
        }
        for (size_t i = end; !closes && i < 960U; i++) {
            assert(sample_near(seen->samples[i], seen->heard[i]));
        }
        if (!closes) {
            feed_flagged_block(&opts, &state, 1000.0f, 960U, 960U);
            assert(last_call_block()->ramp_end == 0U);
        }
    }
    stop_call_capture();
    opts.dmr_stereo_wav = 0;
    g_chain_removes_tone = 1;
    install_fake_rtl_hooks(0);
    dsd_udp_audio_hooks_set((dsd_udp_audio_hooks){0});
    dsd_state_ext_free_all(&state);
}

/* Final review M2: on the level path a tone verdict part-way through a block ramps the audio in from silence after the
   block's ineligible start, over the sink gate's 5 ms, as under the auto squelch, instead of stepping from silence to
   full level, for the speaker and the NFM call's samples alike; the call is handed the block before the ramp as heard.
   The ramp began in this block, so the block has no ramp_end. */
static void
test_level_path_ramps_in_after_a_mid_block_verdict(void) {
    enum { P = DSD_ANALOG_TONE_GATE_PENDING, A = DSD_ANALOG_TONE_GATE_ALLOWED };

    static const int gates[B6_READS] = {P, P, A, A, A, A};
    static const double loud[B6_READS] = {3000.0, 3000.0, 3000.0, 3000.0, 3000.0, 3000.0};
    const size_t prefix = B6_AT_READ2;
    for (int preroll = 0; preroll < 2; preroll++) {
        static dsd_opts opts;
        static dsd_state state;
        start_b6_case(&opts, &state);
        start_monitor_capture(&opts);
        opts.dmr_stereo_wav = preroll;
        opts.analog_record_preroll_ms = preroll ? 200 : 0;
        (void)push_gated_block(&opts, &state, P, 3000.0, 0);
        const call_block_seen* seen = push_scripted_block(&opts, &state, gates, loud, 0);
        assert(seen->input == DSD_ANALOG_CALL_RECEPTION && seen->eligible_from == prefix && seen->ramp_end == 0U);
        static float want[960];
        for (size_t i = 0; i < 960U; i++) {
            want[i] = i < prefix ? 0.0f : b6_sample((int)i, 3000.0);
        }
        level_ramp_in(want, prefix, 960U);
        for (size_t i = 0; i < 960U; i++) {
            if (!sample_near(seen->samples[i], want[i])) {
                DSD_FPRINTF(stderr, "FAIL: level ramp-in, sample %zu is %f, want %f\n", i, (double)seen->samples[i],
                            (double)want[i]);
                assert(0);
            }
        }
        assert(fabsf(seen->samples[prefix]) < 100.0f && played_silent_over_prefix(prefix));
        assert(seen->has_heard == preroll);
        for (size_t i = prefix; preroll && i < 960U; i++) {
            assert(sample_near(seen->heard[i], b6_sample((int)i, 3000.0)));
        }
        /* The ramp is done inside the block: the next block plays whole. */
        seen = push_gated_block(&opts, &state, A, 3000.0, 0);
        assert(seen->ramp_end == 0U && sample_near(seen->samples[0], b6_sample(0, 3000.0)));
        finish_b6_case(&opts, &state);
    }
}

/* The same at 44.1 kHz, where a 960-sample block's last tap read is only its last 78 samples: a verdict on that read
   starts the ramp there, and it runs on into the next block, which plays as heard from its ramp_end. */
static void
test_level_path_ramp_runs_on_into_the_next_block(void) {
    enum { P = DSD_ANALOG_TONE_GATE_PENDING, A = DSD_ANALOG_TONE_GATE_ALLOWED, RATE = 44100, READ = 882 };

    static dsd_opts opts;
    static dsd_state state;
    start_b6_case(&opts, &state);
    opts.wav_sample_rate = RATE;
    opts.dmr_stereo_wav = 1;
    opts.analog_record_preroll_ms = 200;
    const int gates[3][2] = {{P, P}, {P, A}, {A, A}};
    const call_block_seen* seen = NULL;
    for (int b = 0; b < 3; b++) {
        for (int i = 0; i < 960; i++) {
            g_scripted_gate = gates[b][i < READ ? 0 : 1];
            dsd_symbol_test_push_unsynced_analog_sample(&opts, &state, 3000.0f);
        }
        g_scripted_gate = -1;
        seen = last_call_block();
        if (b == 1) {
            assert(seen->input == DSD_ANALOG_CALL_RECEPTION && seen->eligible_from == READ && seen->ramp_end == 0U);
        }
    }
    const float up = (float)(1.0 / ((double)RATE * 0.005));
    float gain = 0.0f;
    for (int i = READ; i < 960; i++) {
        gain = fminf(1.0f, gain + up);
    }
    const size_t end = ramp_left(gain, up);
    if (seen->ramp_end != end) {
        DSD_FPRINTF(stderr, "FAIL: level ramp_end %zu, want %zu\n", seen->ramp_end, end);
        assert(0);
    }
    assert(seen->has_heard && seen->ramp_end > 0U);
    for (size_t i = 0; i < 960U; i++) {
        assert(sample_near(seen->heard[i], 3000.0f));
        assert(i + 1U < end ? seen->samples[i] < 3000.0f : sample_near(seen->samples[i], 3000.0f));
    }
    finish_b6_case(&opts, &state);
}

/* Final review M4: the NFM call is handed `heard` only where a block can be its reception, -P and a pre-roll on all the
   same: the FM monitor without trunking, not the AM monitor, a digital mode's source monitor (-8) nor with trunking
   on. */
static void
test_call_heard_only_where_a_call_can_be(void) {
    for (int c = 0; c < 4; c++) {
        static dsd_opts opts;
        static dsd_state state;
        start_b6_case(&opts, &state);
        opts.dmr_stereo_wav = 1;
        opts.analog_record_preroll_ms = 200;
        opts.analog_demod = c == 1 ? DSD_ANALOG_DEMOD_AM : DSD_ANALOG_DEMOD_FM;
        opts.trunk_enable = c == 2;
        opts.analog_only = c == 3 ? 0 : 1;
        const call_block_seen* seen = push_gated_block(&opts, &state, DSD_ANALOG_TONE_GATE_OFF, 3000.0, 0);
        if (seen->has_heard != (c == 0)) {
            DSD_FPRINTF(stderr, "FAIL: heard handed in case %d: %d\n", c, seen->has_heard);
            assert(0);
        }
        opts.trunk_enable = 0;
        opts.analog_demod = DSD_ANALOG_DEMOD_FM;
        opts.analog_only = 1;
        finish_b6_case(&opts, &state);
    }
}

/* qualified_carrier: some read at or after the eligible point found the carrier itself. Not the carrier's hangover (a
   RECEPTION block after the carrier went), not a carrier heard only before the eligible point, but a carrier found
   part-way through the eligible span or only on the block's last read. */
static void
test_qualified_carrier_needs_an_eligible_read_of_the_carrier(void) {
    enum { P = DSD_ANALOG_TONE_GATE_PENDING, A = DSD_ANALOG_TONE_GATE_ALLOWED };

    static dsd_opts opts;
    static dsd_state state;
    static const int allowed[B6_READS] = {A, A, A, A, A, A};
    static const double loud[B6_READS] = {3000.0, 3000.0, 3000.0, 3000.0, 3000.0, 3000.0};
    static const double silent[B6_READS] = {0.0, 0.0, 0.0, 0.0, 0.0, 0.0};

    start_b6_case(&opts, &state);
    const call_block_seen* seen = push_scripted_block(&opts, &state, allowed, loud, 0);
    assert(seen->input == DSD_ANALOG_CALL_RECEPTION && seen->qualified_carrier == 1 && seen->eligible_from == 0U);
    seen = push_scripted_block(&opts, &state, allowed, silent, 0);
    assert(seen->input == DSD_ANALOG_CALL_RECEPTION && seen->carrier_open == 1);
    assert(seen->qualified_carrier == 0);
    finish_b6_case(&opts, &state);

    static const struct {
        int gates[B6_READS];
        double amps[B6_READS];
        size_t eligible_from;
        int qualified;
    } cases[] = {
        {{P, P, P, A, A, A}, {3000.0, 3000.0, 3000.0, 0.0, 0.0, 0.0}, B6_AT_READ3, 0},
        {{P, P, A, A, A, A}, {0.0, 0.0, 3000.0, 0.0, 0.0, 0.0}, B6_AT_READ2, 1},
        {{P, P, P, P, P, A}, {0.0, 0.0, 0.0, 0.0, 0.0, 3000.0}, B6_AT_READ5, 1},
        {{P, P, A, A, A, A}, {3000.0, 3000.0, 3000.0, 3000.0, 3000.0, 3000.0}, B6_AT_READ2, 1},
    };

    for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        start_b6_case(&opts, &state);
        (void)push_gated_block(&opts, &state, P, 3000.0, 0);
        seen = push_scripted_block(&opts, &state, cases[c].gates, cases[c].amps, 0);
        assert(seen->input == DSD_ANALOG_CALL_RECEPTION && seen->eligible_from == cases[c].eligible_from);
        assert(seen->qualified_carrier == cases[c].qualified);
        finish_b6_case(&opts, &state);
    }
}

/* found_carrier (issue #834): a read that found the carrier itself marks the block whatever the tone gate made of it,
   so a carrier heard while the tone check is pending, or one the policy rejects, is activity to a scan quiet check
   though it never qualifies the block. A block whose reads found no carrier, the hangover after it included, is not
   marked. */
static void
test_found_carrier_under_any_tone_verdict(void) {
    enum { P = DSD_ANALOG_TONE_GATE_PENDING, A = DSD_ANALOG_TONE_GATE_ALLOWED, R = DSD_ANALOG_TONE_GATE_REJECTED };

    static dsd_opts opts;
    static dsd_state state;
    static const double loud[B6_READS] = {3000.0, 3000.0, 3000.0, 3000.0, 3000.0, 3000.0};
    static const double silent[B6_READS] = {0.0, 0.0, 0.0, 0.0, 0.0, 0.0};

    static const struct {
        const char* what;
        int gates[B6_READS];
        const double* amps;
        int qualified;
        int found;
    } cases[] = {
        {"pending throughout, carrier", {P, P, P, P, P, P}, loud, 0, 1},
        {"rejected throughout, carrier", {R, R, R, R, R, R}, loud, 0, 1},
        {"allowed throughout, carrier", {A, A, A, A, A, A}, loud, 1, 1},
        {"pending throughout, no carrier", {P, P, P, P, P, P}, silent, 0, 0},
    };

    for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        start_b6_case(&opts, &state);
        (void)push_gated_block(&opts, &state, cases[c].gates[0], 0.0, 0);
        (void)push_gated_block(&opts, &state, cases[c].gates[0], 0.0, 0);
        const call_block_seen* seen = push_scripted_block(&opts, &state, cases[c].gates, cases[c].amps, 0);
        if (seen->qualified_carrier != cases[c].qualified || seen->found_carrier != cases[c].found) {
            DSD_FPRINTF(stderr, "FAIL #834: found carrier, %s: qualified %d found %d\n", cases[c].what,
                        seen->qualified_carrier, seen->found_carrier);
        }
        assert(seen->qualified_carrier == cases[c].qualified && seen->found_carrier == cases[c].found);
        finish_b6_case(&opts, &state);
    }
}

/* Flags for one 960-sample block: the gate closed over [@p closed_from, @p closed_to) and over [@p closed2_from, 960),
   open elsewhere. */
static void
fill_gate_runs(uint8_t* flags, unsigned int closed_from, unsigned int closed_to, unsigned int closed2_from) {
    for (unsigned int i = 0; i < 960U; i++) {
        const int closed = (i >= closed_from && i < closed_to) || i >= closed2_from;
        flags[i] = closed ? (uint8_t)DSD_SQUELCH_FLAG_CLOSED : (uint8_t)0U;
    }
}

/* qualified_carrier (B1, issue #668): under a per-sample squelch a read finds the carrier itself when the gate is open
   at its end or opens inside it (a closed sample, or the last read's closed end, before an open one). A per-sample
   squelch keeps its own 20 ms grid, which a monitor block need not share (44.1 kHz input, or 48 kHz audio input, whose
   noise squelch never sees the stream's first sample), so a read can carry an open gate a few samples to its close:
   that is the carrier going, which leaves its hangover, not a carrier found. A flicker that opens and closes inside
   one read is a carrier found. */
static void
test_qualified_carrier_ends_open_or_opens_in_its_read(void) {
    static dsd_opts opts;
    static dsd_state state;

    enum { OPEN = 960, NONE = 960 };

    /* Each case: the block before (closed over [prev_from, 960), OPEN for none), whether a reset comes between, the
       read's closed runs (fill_gate_runs()), and the verdict. */
    static const struct {
        unsigned int prev_from;
        int reset;
        unsigned int c1, c2, c3;
        int qualified;
    } cases[] = {
        {OPEN, 0, 1U, 960U, NONE, 0},   /* open at sample 0 only, after an open read: the squelch closed one in */
        {OPEN, 0, 240U, 960U, NONE, 0}, /* open for 5 ms after an open read, then closed */
        {0U, 0, 1U, 960U, NONE, 1},     /* open at sample 0 only after a closed read: it opened at the first sample */
        {OPEN, 1, 1U, 960U, NONE, 1},   /* the same after a reset, which leaves the gate closed */
        {0U, 0, 0U, 300U, 600U, 1},     /* a flicker: opens at 300, closes at 600, all inside the read */
        {OPEN, 0, 200U, 300U, 600U, 1}, /* open, closed, open again, closed: it opened inside */
        {0U, 0, 0U, 1U, NONE, 1},       /* closed at sample 0 only: the squelch opened one in */
        {OPEN, 0, 300U, 600U, NONE, 1}, /* closed in the middle, open at the end */
        {OPEN, 0, NONE, NONE, NONE, 1}, /* open throughout */
    };

    for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        install_fake_rtl_hooks(1);
        init_analog_monitor_fixture(&opts, &state);
        opts.audio_in_type = AUDIO_IN_RTL;
        opts.rtl_squelch_mode = DSD_SQUELCH_MODE_AUTO;
        opts.rtl_squelch_margin_db = 10;
        opts.rtl_squelch_level = 2.0;
        g_chain_removes_tone = 0;
        dsd_trunk_tuning_requests_reset();
        start_monitor_capture(&opts);
        start_call_capture();
        feed_flagged_block(&opts, &state, 1000.0f, 0U, 960U);
        assert(last_call_block()->carrier_open == 0);
        feed_flagged_block(&opts, &state, 1000.0f, cases[c].prev_from, 960U);
        if (cases[c].reset) {
            dsd_analog_rx_reset(&state);
        }
        float block[960];
        uint8_t flags[960];
        for (int i = 0; i < 960; i++) {
            block[i] = 1000.0f;
        }
        fill_gate_runs(flags, cases[c].c1, cases[c].c2, cases[c].c3);
        assert(dsd_symbol_test_finalize_unsynced_analog_block_flags(&opts, &state, block, flags, 960U) == 960U);
        const call_block_seen* seen = last_call_block();
        if (seen->input != DSD_ANALOG_CALL_RECEPTION || seen->qualified_carrier != cases[c].qualified) {
            DSD_FPRINTF(stderr, "FAIL: qualified carrier, case %zu: input %d, qualified %d, want %d\n", c,
                        (int)seen->input, seen->qualified_carrier, cases[c].qualified);
            assert(0);
        }
        stop_call_capture();
        dsd_udp_audio_hooks_set((dsd_udp_audio_hooks){0});
        dsd_state_ext_free_all(&state);
    }
}

static double
fake_scaled_deemph(void) {
    return 4.3562;
}

/* Issue #1183: the carrier's silence floor stands against what a changed de-emphasis left on the radio's audio, and
   against nothing on audio input, though a radio runs on behind it: a quiet block between the two floors is a carrier
   there alone. */
static void
test_carrier_floor_takes_the_radio_scale_on_radio_input_alone(void) {
    static const struct {
        int input;
        int carrier;
    } k_cases[] = {{AUDIO_IN_WAV, 1}, {AUDIO_IN_RTL, 0}};

    static dsd_opts opts;
    static dsd_state state;
    static float block[960];
    static uint8_t flags[960];
    for (int i = 0; i < 960; i++) {
        block[i] = (i & 1) != 0 ? -1e-4f : 1e-4f; /* mean square 1e-8: over 1e-9, under 1e-9 x 4.3562 squared */
    }
    for (size_t c = 0; c < sizeof(k_cases) / sizeof(k_cases[0]); c++) {
        init_analog_monitor_fixture(&opts, &state);
        opts.audio_in_type = k_cases[c].input;
        dsd_rtl_stream_metrics_hooks hooks;
        DSD_MEMSET(&hooks, 0, sizeof(hooks));
        hooks.output_rate_hz = fake_rtl_output_rate_hz;
        hooks.output_kind = fake_rtl_output_kind;
        hooks.stream_generation = fake_rtl_stream_generation;
        hooks.analog_profile = fake_rtl_analog_profile;
        hooks.monitor_deemph_scale = fake_scaled_deemph;
        dsd_rtl_stream_metrics_hooks_set(&hooks);
        int found = 0;
        for (int b = 0; b < 4; b++) {
            dsd_analog_rx_block_begin(&opts, &state);
            dsd_analog_rx_tap_flags(&opts, &state, block, flags, 960U);
            found = dsd_analog_rx_block_found_carrier(&state);
        }
        if (found != k_cases[c].carrier) {
            DSD_FPRINTF(stderr, "FAIL: a quiet block on input %d reads carrier %d, want %d\n", k_cases[c].input, found,
                        k_cases[c].carrier);
            assert(0);
        }
        dsd_rtl_stream_metrics_hooks_set(NULL);
        dsd_state_ext_free_all(&state);
    }
}

/* The same rule where a block is read in parts (dsd_analog_rx_tap_partial_flags()): 44.1 kHz audio input under the
   PCM noise squelch, whose 960-sample block is read as its first 882 samples (20 ms) and, when it is finalized, the
   rest. Each part is judged on its own last flag, and the gate where the first part ended is the second's start. */
static void
test_qualified_carrier_across_the_reads_of_a_block(void) {
    enum { RATE = 44100, PART = 882, OPEN = 960 };

    static dsd_opts opts;
    static dsd_state state;

    /* Each case: the block before (closed over [prev_from, 960)), this block's closed runs, the verdict. */
    static const struct {
        unsigned int prev_from;
        unsigned int c1, c2, c3;
        int qualified;
    } cases[] = {
        {OPEN, 882U, 960U, OPEN, 1}, /* the first part ends open on its last sample, 881 */
        {OPEN, 881U, 960U, OPEN, 0}, /* closed from 881: neither part ends open or opens */
        {OPEN, 870U, 882U, 900U, 1}, /* the first part ends closed, the second opens on its first sample, 882 */
        {OPEN, 900U, 960U, OPEN, 1}, /* the first part ends open; the second only closes */
        {OPEN, 0U, 0U, 100U, 0},     /* the open gate carried 100 samples to its close: the carrier going */
        {950U, 0U, 0U, 100U, 1},     /* the same after a block that ended closed: it opened at sample 0 */
    };

    for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        init_analog_monitor_fixture(&opts, &state);
        opts.wav_sample_rate = RATE;
        opts.rtl_squelch_mode = DSD_SQUELCH_MODE_NOISE;
        state.squelch_noise_state = (uint8_t)DSD_SQUELCH_NOISE_STATE_KNOWN;
        assert(dsd_squelch_dynamic_in_force(&opts, &state));
        static float block[960];
        static uint8_t flags[960];
        for (int i = 0; i < 960; i++) {
            block[i] = 1000.0f;
        }
        /* The session starts at the first sample, so the first block is read whole from there. */
        fill_gate_runs(flags, OPEN, OPEN, OPEN);
        dsd_analog_rx_block_begin(&opts, &state);
        dsd_analog_rx_tap_partial_flags(&opts, &state, block, flags, 1U);
        dsd_analog_rx_tap_partial_flags(&opts, &state, block, flags, PART);
        dsd_analog_rx_tap_flags(&opts, &state, block, flags, 960U);
        fill_gate_runs(flags, cases[c].prev_from, 960U, OPEN);
        dsd_analog_rx_block_begin(&opts, &state);
        dsd_analog_rx_tap_partial_flags(&opts, &state, block, flags, PART);
        dsd_analog_rx_tap_flags(&opts, &state, block, flags, 960U);
        fill_gate_runs(flags, cases[c].c1, cases[c].c2, cases[c].c3);
        dsd_analog_rx_block_begin(&opts, &state);
        dsd_analog_rx_tap_partial_flags(&opts, &state, block, flags, PART);
        dsd_analog_rx_tap_flags(&opts, &state, block, flags, 960U);
        const int qualified = dsd_analog_rx_block_qualified_carrier(&opts, &state);
        if (qualified != cases[c].qualified) {
            DSD_FPRINTF(stderr, "FAIL: qualified carrier over two reads, case %zu: %d, want %d\n", c, qualified,
                        cases[c].qualified);
            assert(0);
        }
        dsd_state_ext_free_all(&state);
    }
}

/* The same rule across a read the tap drops at a boundary (here the input rate moving, as a retune, a stream pause or
   the backlog skip drop one): the gate the tap remembers is where the squelch's own gate stood at the dropped read's
   last sample, never a closed gate the drop made up. So a read that starts with the open gate the squelch carried
   through the drop and closes it is the carrier going, and one that opens after a closed drop opens it. */
static void
test_qualified_carrier_across_a_dropped_read(void) {
    enum { OPEN = 960 };

    static dsd_opts opts;
    static dsd_state state;

    /* Each case: where the gate closes in the block before and in the dropped one, this block's closed runs, the
       verdict. */
    static const struct {
        unsigned int prev_from;
        unsigned int dropped_from;
        unsigned int c1, c2, c3;
        int qualified;
    } cases[] = {
        {OPEN, OPEN, 0U, 0U, 100U, 0}, /* open through the drop, then carried 100 samples to its close */
        {0U, 0U, 0U, 0U, 100U, 1},     /* closed through the drop, then open from sample 0: it opened */
        {0U, 0U, 0U, 300U, 600U, 1},   /* closed through the drop, then a flicker inside the read */
        {OPEN, 0U, 0U, 0U, 100U, 1},   /* the gate closed during the dropped read, then opened at sample 0 */
    };

    for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        init_analog_monitor_fixture(&opts, &state);
        opts.rtl_squelch_mode = DSD_SQUELCH_MODE_NOISE;
        state.squelch_noise_state = (uint8_t)DSD_SQUELCH_NOISE_STATE_KNOWN;
        static float block[960];
        static uint8_t flags[960];
        for (int i = 0; i < 960; i++) {
            block[i] = 1000.0f;
        }
        fill_gate_runs(flags, cases[c].prev_from, 960U, OPEN);
        dsd_analog_rx_block_begin(&opts, &state);
        dsd_analog_rx_tap_flags(&opts, &state, block, flags, 960U);
        /* The rate moves: the tap drops its next read. */
        opts.wav_sample_rate = 44100;
        fill_gate_runs(flags, cases[c].dropped_from, 960U, OPEN);
        dsd_analog_rx_block_begin(&opts, &state);
        dsd_analog_rx_tap_flags(&opts, &state, block, flags, 960U);
        assert(dsd_analog_rx_block_qualified_carrier(&opts, &state) == 0);
        fill_gate_runs(flags, cases[c].c1, cases[c].c2, cases[c].c3);
        dsd_analog_rx_block_begin(&opts, &state);
        dsd_analog_rx_tap_flags(&opts, &state, block, flags, 960U);
        const int qualified = dsd_analog_rx_block_qualified_carrier(&opts, &state);
        if (qualified != cases[c].qualified) {
            DSD_FPRINTF(stderr, "FAIL: qualified carrier after a dropped read, case %zu: %d, want %d\n", c, qualified,
                        cases[c].qualified);
            assert(0);
        }
        dsd_state_ext_free_all(&state);
    }
}

/* The descriptor the NFM call is handed: the block after the sink gate as before, and -- only while -P records with a
   pre-roll -- the same block before the gate, which reads the same whether the speaker plays, is muted or is the null
   output. The wall-time stamp only while -P records. */
static void
run_descriptor_mode(dsd_opts* opts, dsd_state* state, int mode, float* samples_out, float* heard_out) {
    install_fake_rtl_hooks(1);
    init_analog_monitor_fixture(opts, state);
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->rtl_squelch_mode = DSD_SQUELCH_MODE_AUTO;
    opts->rtl_squelch_margin_db = 10;
    opts->rtl_squelch_level = 2.0;
    opts->dmr_stereo_wav = 1;
    opts->analog_record_preroll_ms = 200;
    g_chain_removes_tone = 0;
    dsd_trunk_tuning_requests_reset();
    start_monitor_capture(opts);
    opts->audio_out = mode == 0 ? 1 : 0;
    opts->audio_out_type = mode == 2 ? 9 : 8;
    start_call_capture();
    feed_flagged_block(opts, state, 1000.0f, 960U, 960U);
    feed_flagged_block(opts, state, 1000.0f, 240U, 960U);
    const call_block_seen* seen = last_call_block();
    assert(seen->input == DSD_ANALOG_CALL_RECEPTION && seen->count == 960U && seen->sample_rate == 48000);
    /* The carrier went 5 ms into this read: it continues the call, but found no carrier to begin one (B1). */
    assert(seen->eligible_from == 0U && seen->qualified_carrier == 0 && seen->has_heard == 1);
    assert(fabs(seen->wall_end_s - 1700000000.25) < 1e-6);
    for (int i = 0; i < 960; i++) {
        assert(sample_near(seen->heard[i], 1000.0f));
    }
    /* The sink gate closed the recording's samples 10 ms after the flags did. */
    assert(sample_near(seen->samples[100], 1000.0f) && sample_near(seen->samples[800], 0.0f));
    DSD_MEMCPY(samples_out, seen->samples, sizeof(seen->samples));
    DSD_MEMCPY(heard_out, seen->heard, sizeof(seen->heard));
    stop_call_capture();
    dsd_udp_audio_hooks_set((dsd_udp_audio_hooks){0});
    dsd_state_ext_free_all(state);
}

static void
test_call_block_descriptor_follows_the_recording_not_the_speaker(void) {
    static dsd_opts opts;
    static dsd_state state;
    static float samples[3][960];
    static float heard[3][960];
    dsd_decode_clock_use_test(1700000000250000000ULL);
    for (int mode = 0; mode < 3; mode++) {
        run_descriptor_mode(&opts, &state, mode, samples[mode], heard[mode]);
    }
    for (int mode = 1; mode < 3; mode++) {
        for (int i = 0; i < 960; i++) {
            assert(sample_near(samples[mode][i], samples[0][i]) && sample_near(heard[mode][i], heard[0][i]));
        }
    }

    /* No pre-roll, or no -P: no copy before the gate; no -P: no wall-time read either. */
    for (int variant = 0; variant < 2; variant++) {
        install_fake_rtl_hooks(0);
        init_analog_monitor_fixture(&opts, &state);
        opts.dmr_stereo_wav = variant == 0 ? 1 : 0;
        opts.analog_record_preroll_ms = variant == 0 ? 0 : 200;
        start_call_capture();
        feed_hz_blocks(&opts, &state, 1, 1000.0);
        assert(last_call_block()->input == DSD_ANALOG_CALL_RECEPTION && last_call_block()->has_heard == 0);
        assert(variant == 0 ? fabs(last_call_block()->wall_end_s - 1700000000.25) < 1e-6
                            : fabs(last_call_block()->wall_end_s) < 1e-9);
        stop_call_capture();
        dsd_state_ext_free_all(&state);
    }

    /* The level path runs no sink gate: what is handed before it is the block itself. */
    install_fake_rtl_hooks(0);
    init_analog_monitor_fixture(&opts, &state);
    opts.dmr_stereo_wav = 1;
    opts.analog_record_preroll_ms = 200;
    g_chain_removes_tone = 0;
    start_call_capture();
    feed_hz_blocks(&opts, &state, 1, 1000.0);
    const call_block_seen* seen = last_call_block();
    assert(seen->has_heard == 1);
    for (int i = 0; i < 960; i++) {
        assert(sample_near(seen->heard[i], seen->samples[i]));
    }
    stop_call_capture();
    g_chain_removes_tone = 1;
    dsd_state_ext_free_all(&state);
    dsd_decode_clock_use_system();
}

/* The block's wall-time stamp is read before the -6 raw WAV's write and its sync to disk, which can hold the decoder:
   a sync that takes 3 s of the decode clock's time moves the next block's stamp, never the stamp of the block it
   followed. */
static void
test_call_block_wall_time_is_read_before_the_raw_wav(void) {
    static dsd_opts opts;
    static dsd_state state;
    const uint64_t start_ns = 1700000000000000000ULL;
    install_fake_rtl_hooks(0);
    init_analog_monitor_fixture(&opts, &state);
    opts.dmr_stereo_wav = 1;
    dsd_decode_clock_use_test(start_ns);
    g_raw_wav_stall_decode_ns = start_ns;
    raw_wav_stall_begin(&opts, 3000U);
    start_call_capture();
    feed_hz_blocks(&opts, &state, 1, 1000.0);
    assert(fabs(last_call_block()->wall_end_s - 1700000000.0) < 1e-6);
    assert(fabs(dsd_decode_now_realtime_s() - 1700000003.0) < 1e-6);
    feed_hz_blocks(&opts, &state, 1, 1000.0);
    assert(fabs(last_call_block()->wall_end_s - 1700000003.0) < 1e-6);
    stop_call_capture();
    raw_wav_stall_end(&opts);
    g_raw_wav_stall_decode_ns = 0U;
    dsd_decode_clock_use_system();
    dsd_state_ext_free_all(&state);
}

/* What the per-call WAV lane was handed. */
static size_t g_call_lane_samples = 0U;

static void
count_call_lane_write(const void* ctx, const short* samples, size_t count) {
    (void)ctx;
    (void)samples;
    g_call_lane_samples += count;
}

static uint32_t
call_lane_generation(dsd_state* state, dsd_analog_sink sink) {
    uint32_t generation = 0U;
    assert(dsd_analog_sink_generation(state, sink, &generation) == 1);
    return generation;
}

/* The per-call WAV lane is handed a block at @p rate_hz. */
static void
call_lane_write(dsd_opts* opts, dsd_state* state, int rate_hz) {
    static float block[960];
    for (int i = 0; i < 960; i++) {
        block[i] = 1000.0f;
    }
    (void)dsd_analog_sink_write(opts, state, DSD_ANALOG_SINK_CALL_WAV, block, 960U, 1.0, rate_hz, 48000,
                                count_call_lane_write, NULL);
}

/* A block starts, and the per-call WAV lane is handed it. */
static void
call_lane_block(dsd_opts* opts, dsd_state* state, int rate_hz) {
    dsd_analog_sink_block_begin(state);
    call_lane_write(opts, state, rate_hz);
}

/* The sink lanes' continuity generation (issue #668) moves at every break in what a lane writes, as soon as it is
   known, and never while the lane runs on unbroken -- at the sink rate, where the per-call WAV is written past the
   converter, as at any other. */
static void
test_sink_generation_moves_at_every_break(void) {
    static dsd_opts opts;
    static dsd_state state;
    install_fake_rtl_hooks(0);
    init_analog_monitor_fixture(&opts, &state);
    dsd_analog_sink_test_fail_alloc(1);
    uint32_t unused = 0U;
    assert(dsd_analog_sink_generation(&state, DSD_ANALOG_SINK_CALL_WAV, &unused) == 0);
    dsd_analog_sink_test_fail_alloc(0);
    assert(dsd_analog_sink_generation(NULL, DSD_ANALOG_SINK_CALL_WAV, &unused) == 0);

    uint32_t call = call_lane_generation(&state, DSD_ANALOG_SINK_CALL_WAV);
    /* Written at the sink rate, block after block: unbroken. */
    for (int b = 0; b < 3; b++) {
        call_lane_block(&opts, &state, 48000);
    }
    assert(g_call_lane_samples == (size_t)3U * 960U && call_lane_generation(&state, DSD_ANALOG_SINK_CALL_WAV) == call);
    /* A block the lane did not write: the next block's start marks the break at once, before any conversion. */
    dsd_analog_sink_block_begin(&state);
    assert(call_lane_generation(&state, DSD_ANALOG_SINK_CALL_WAV) == call);
    dsd_analog_sink_block_begin(&state);
    call++;
    assert(call_lane_generation(&state, DSD_ANALOG_SINK_CALL_WAV) == call);
    call_lane_write(&opts, &state, 48000);
    dsd_analog_sink_block_begin(&state);
    assert(call_lane_generation(&state, DSD_ANALOG_SINK_CALL_WAV) == call);
    uint32_t monitor = call_lane_generation(&state, DSD_ANALOG_SINK_MONITOR);
    uint32_t raw = call_lane_generation(&state, DSD_ANALOG_SINK_RAW_WAV);

    dsd_analog_sink_break(&state);
    call++;
    assert(call_lane_generation(&state, DSD_ANALOG_SINK_CALL_WAV) == call);
    monitor++;
    assert(call_lane_generation(&state, DSD_ANALOG_SINK_MONITOR) == monitor);
    raw++;
    assert(call_lane_generation(&state, DSD_ANALOG_SINK_RAW_WAV) == raw);
    dsd_symbol_analog_block_reset(&state);
    call++;
    assert(call_lane_generation(&state, DSD_ANALOG_SINK_CALL_WAV) == call);
    dsd_analog_sink_note_reception(&state);
    call++;
    assert(call_lane_generation(&state, DSD_ANALOG_SINK_CALL_WAV) == call);
    assert(call_lane_generation(&state, DSD_ANALOG_SINK_MONITOR) == monitor + 2U);
    assert(call_lane_generation(&state, DSD_ANALOG_SINK_RAW_WAV) == raw + 1U);
    monitor = call_lane_generation(&state, DSD_ANALOG_SINK_MONITOR);
    dsd_analog_sink_end_call(&state);
    call++;
    assert(call_lane_generation(&state, DSD_ANALOG_SINK_CALL_WAV) == call);
    assert(call_lane_generation(&state, DSD_ANALOG_SINK_MONITOR) == monitor);

    /* Converted: the first conversion after the sink rate's writes starts the converter over, inside the write. */
    call_lane_block(&opts, &state, 48000);
    call = call_lane_generation(&state, DSD_ANALOG_SINK_CALL_WAV);
    call_lane_block(&opts, &state, 44100);
    call++;
    assert(call_lane_generation(&state, DSD_ANALOG_SINK_CALL_WAV) == call);
    for (int b = 0; b < 3; b++) {
        call_lane_block(&opts, &state, 44100);
    }
    assert(call_lane_generation(&state, DSD_ANALOG_SINK_CALL_WAV) == call);
    /* A new PCM input stream, then a new rate: each restarts the converter. */
    opts.pcm_input_generation++;
    call_lane_block(&opts, &state, 44100);
    call++;
    assert(call_lane_generation(&state, DSD_ANALOG_SINK_CALL_WAV) == call);
    call_lane_block(&opts, &state, 32000);
    call++;
    assert(call_lane_generation(&state, DSD_ANALOG_SINK_CALL_WAV) == call);
    call_lane_block(&opts, &state, 32000);
    assert(call_lane_generation(&state, DSD_ANALOG_SINK_CALL_WAV) == call);
    g_call_lane_samples = 0U;
    dsd_state_ext_free_all(&state);
}

#ifdef USE_RADIO
/* With the demod resampler overridden (DSD_NEO_RESAMP), the RTL monitor runs at the demod rate: 24 kHz blocks of 480
   go out as 960 samples at 48 kHz, not as 480. */
static void
test_rtl_monitor_rate_override_is_converted(void) {
    static dsd_opts opts;
    static dsd_state state;
    install_fake_rtl_hooks(1);
    g_fake_rtl_rate_hz = 24000U;
    init_analog_monitor_fixture(&opts, &state);
    opts.audio_in_type = AUDIO_IN_RTL;
    opts.rtl_squelch_level = -100.0;
    g_chain_removes_tone = 0;
    g_tone_phase = 0.0;
    g_tone_fs = 24000.0;
    start_sink_capture(&opts);
    float block[480];
    size_t played = 0;
    for (int b = 0; b < 6; b++) {
        fill_tone_block(block, 480U, 1000.0, 3000.0);
        const size_t before = g_sink_len;
        assert(dsd_symbol_test_finalize_unsynced_analog_block(&opts, &state, block, 480U) == 480U);
        if (g_sink_len != before) {
            assert(g_sink_len - before == 960U);
            played++;
        }
    }
    assert(played >= 4U);
    stop_sink_capture();
    dsd_state_ext_free_all(&state);
    g_fake_rtl_rate_hz = 48000U;
    g_chain_removes_tone = 1;
    g_tone_fs = 48000.0;
}

/* An RTL rate round trip inside one block (24, 48, 24 kHz with the resampler off), each step a new stream generation:
   the finishing rate matches the start, but the samples in between ran at 48 kHz, so the block is neither recorded nor
   played. */
static void
test_rtl_rate_round_trip_block_is_mixed(void) {
    static dsd_opts opts;
    static dsd_state state;
    install_fake_rtl_hooks(1);
    init_analog_monitor_fixture(&opts, &state);
    opts.audio_in_type = AUDIO_IN_RTL;
    opts.rtl_squelch_level = -100.0;
    char raw_path[DSD_TEST_PATH_MAX];
    opts.wav_out_raw = open_raw_wav_out(raw_path, sizeof(raw_path), SINK_RATE);
    assert(opts.wav_out_raw != NULL);
    start_sink_capture(&opts);
    g_fake_rtl_rate_hz = 24000U;
    uint32_t generation = 10U;
    for (int i = 0; i < 200; i++) {
        dsd_symbol_test_push_unsynced_analog_sample_rtl(&opts, &state, 1000.0f, generation);
    }
    g_fake_rtl_rate_hz = 48000U;
    generation++;
    for (int i = 0; i < 200; i++) {
        dsd_symbol_test_push_unsynced_analog_sample_rtl(&opts, &state, 1000.0f, generation);
    }
    g_fake_rtl_rate_hz = 24000U;
    generation++;
    /* The block completes at 960 samples (no stream context sizes it to 20 ms here). */
    for (int i = 0; i < 560 && state.analog_sample_counter != 0; i++) {
        dsd_symbol_test_push_unsynced_analog_sample_rtl(&opts, &state, 1000.0f, generation);
    }
    assert(state.analog_sample_counter == 0 && g_sink_len == 0U);
    sf_close(opts.wav_out_raw);
    opts.wav_out_raw = NULL;
    assert(raw_wav_frames(raw_path, NULL) == 0);
    (void)remove(raw_path);
    stop_sink_capture();
    dsd_state_ext_free_all(&state);
    g_fake_rtl_rate_hz = 48000U;
}
#endif

int
main(void) {
    exitflag = 0;
    dsd_neo_log_set_tap(count_rx_tone_log_lines, NULL);
    test_soft_symbol_replay_record();
    test_short_file_falls_back_to_legacy_replay();
    test_ended_legacy_capture_reads_unusable_symbols();
    test_symbol_count_wraps_instead_of_overflowing();
    test_debug_replay_reopens_and_reprobes();
    test_debug_replay_that_cannot_reopen_ends_the_session();
    test_missing_symbol_file_returns_error_symbol();
    test_unsupported_soft_headers_are_rejected();
    test_replay_header_check_result_is_kept_for_the_stream();
    test_replay_header_check_refuses_read_and_rewind_failures();
    test_soft_header_without_record_cleans_up_at_eof();
    test_float_symbol_replay_scales_values();
    test_float_symbol_replay_keeps_tetra_symbols();
    test_float_symbol_replay_eof_sets_exitflag();
    test_soft_symbol_replay_bounds_stored_symbols();
    test_float_symbol_replay_bounds_stored_symbols();
    test_symbol_helper_window_sync_and_timing_contracts();
    test_2400_grid_rules_scale_by_time();
    test_symbol_helper_analog_i16_conversion_contract();
    test_symbol_matched_filter_uses_active_nxdn_variant();
    test_symbol_matched_filter_runs_m17_rrc_after_an_m17_sync();
    test_symbol_helper_rtl_cache_and_center_contract();
    test_rx_tone_tap_reads_raw_block_before_voice_filters();
    test_carrier_stamp_does_not_need_audio_out();
    test_carrier_stamp_at_an_unusable_tap_rate();
    test_monitor_muted_across_a_retune();
    test_monitor_drops_the_block_detection_starts_in();
    test_rx_tone_tap_is_fm_only();
    test_am_monitor_keeps_its_carrier_and_boundaries();
    test_rx_tone_clears_on_unannounced_retune();
    test_rx_tone_clears_on_applied_analog_profile_change();
    test_rx_tone_reset_sets_the_pending_block_aside();
    test_rx_tone_detection_starting_mid_block_skips_older_samples();
    test_rx_tone_keeps_pace_with_a_long_pcm_block();
    test_rx_tone_unusable_rate_is_unavailable();
    test_rx_tone_unusable_rate_warns_once_per_stretch();
    test_rx_tone_usable_rate_change_drops_lock();
    test_rx_tone_rate_drop_mid_stream_keeps_pace();
    test_rx_tone_rate_change_drops_the_unread_samples();
    test_input_switch_block_publishes_no_old_level();
    test_input_switch_block_keeps_the_squelch_power();
    test_first_block_of_a_run_publishes_its_level();
    test_rx_tone_logs_on_change_only();
    test_rx_tone_dcs_through_the_tap();
    test_rx_tone_dcs_is_fm_only();
    test_rx_tone_paused_stream_starts_a_new_reception();
    test_rx_tone_pause_mid_block_inherits_nothing();
    test_rx_tone_pcm_squelch_follows_each_read();
    test_rx_tone_dropped_block_restarts_the_tap();
    test_rx_tone_stalled_radio_stream_goes_stale();
    test_rx_tone_tcp_reconnect_starts_a_new_reception();
    test_pcm_tcp_reconnect_is_a_new_stream();
    test_tcp_reconnect_tail_publishes_no_old_level();
    test_pcm_tcp_reconnect_scales_the_first_sample();
    test_rx_tone_retune_skips_the_input_backlog();
    test_rx_tone_backlog_skip_is_bounded();
    test_rx_tone_backlog_skip_ignores_playback_time();
    test_rx_tone_backlog_skip_hears_a_stalled_live_input();
    test_rx_tone_backlog_skip_survives_preempted_reads();
    test_rx_tone_backlog_skip_through_getsymbol();
    test_tone_policy_allow_match_unmutes_after_the_lock();
    test_tone_policy_reject_mutes_every_sink_but_the_raw_wav();
    test_tone_policy_no_tone_decides_at_the_window();
    test_tone_policy_off_is_byte_identical();
    test_tone_policy_only_on_the_fm_monitor();
    test_tone_policy_change_is_no_tone_lost();
    test_tone_policy_no_tone_rejection_names_a_later_tone();
    test_tone_policy_rejection_outlives_its_carrier();
    test_tone_policy_check_is_no_scan_activity();
    test_chain_learns_from_reception_not_output();
    test_auto_squelch_gates_each_sample();
    test_speaker_ramps_in_after_recording_only_blocks();
    test_monitor_stamps_analog_reception();
    test_pcm_noise_squelch_gates_each_sample();
    test_pcm_noise_squelch_follows_the_passband();
    test_pcm_noise_squelch_no_band_keeps_the_block_edge();
    test_pcm_noise_squelch_holds_the_backlog();
    test_monitor_plays_a_44100_hz_wav_at_48_khz();
    test_monitor_at_48_khz_is_unconverted();
    test_monitor_converter_starts_over_where_the_stream_breaks();
    test_raw_wav_runs_on_across_a_reception_boundary();
    test_raw_wav_records_unsynced_blocks_in_every_mode();
    test_mixed_rate_block_neither_plays_nor_records();
    test_provisional_rate_keeps_the_block();
    test_unconvertible_rate_stays_silent();
    test_sink_allocation_failure_is_said_once_per_rate();
    test_call_input_follows_the_level_squelch();
    test_call_input_follows_the_flag_squelch();
    test_call_input_on_the_am_monitor();
    test_call_input_follows_the_tone_policy();
    test_call_input_breaks_at_a_hard_boundary();
    test_call_input_breaks_at_an_rtl_profile_change();
    test_call_input_epoch_moves_at_a_stream_pause();
    test_tone_verdict_inside_a_block_cuts_its_ineligible_start();
    test_tone_verdict_inside_a_block_splits_the_chain_runs();
    test_tone_rejected_start_leaves_the_agc_alone();
    test_call_audio_level_ignores_the_output();
    test_sink_gate_ramp_end_follows_the_ramp();
    test_level_path_ramps_in_after_a_mid_block_verdict();
    test_level_path_ramp_runs_on_into_the_next_block();
    test_call_heard_only_where_a_call_can_be();
    test_qualified_carrier_needs_an_eligible_read_of_the_carrier();
    test_found_carrier_under_any_tone_verdict();
    test_qualified_carrier_ends_open_or_opens_in_its_read();
    test_qualified_carrier_across_the_reads_of_a_block();
    test_carrier_floor_takes_the_radio_scale_on_radio_input_alone();
    test_qualified_carrier_across_a_dropped_read();
    test_call_block_descriptor_follows_the_recording_not_the_speaker();
    test_call_block_wall_time_is_read_before_the_raw_wav();
    test_sink_generation_moves_at_every_break();
#ifdef USE_RADIO
    test_rtl_monitor_rate_override_is_converted();
    test_rtl_rate_round_trip_block_is_mixed();
#endif
    if (g_probe_check_failures != 0) {
        DSD_FPRINTF(stderr, "%d symbol capture header check(s) failed\n", g_probe_check_failures);
        return 1;
    }
    return 0;
}

// NOLINTEND(bugprone-unsafe-functions,cert-msc24-c,cert-msc33-c)
