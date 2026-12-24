// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <dsd-neo/core/audio.h>
#include <dsd-neo/core/audio_activity.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/dibit.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/core/talkgroup_policy.h>
#include <dsd-neo/core/voice_chain.h>
#include <dsd-neo/platform/audio.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/runtime/udp_audio_hooks.h>
#include <errno.h>
#include <math.h>
#include <sndfile.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>

#include "../../src/core/audio/dsd_audio_internal.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "test_support.h"

enum { DSD_AUDIO_TEST_PATH_MAX = 512 };

#ifdef DSD_NEO_TEST_AUDIO_WRAP
enum {
    DSD_AUDIO_WRAP_EVENT_DRAIN = 1,
    DSD_AUDIO_WRAP_EVENT_CLOSE = 2,
    DSD_AUDIO_WRAP_EVENT_OPEN = 3,
};

typedef struct audio_wrap_event {
    dsd_audio_stream* stream;
    int kind;
    int async_output;
} audio_wrap_event;

static uintptr_t g_audio_wrap_existing_streams[4];
static uintptr_t g_audio_wrap_open_streams[4];
static audio_wrap_event g_audio_wrap_events[16];
static int g_audio_wrap_event_count;
static int g_audio_wrap_open_count;
static int g_audio_wrap_start_at_once; /* the last open's */

// GNU ld --wrap requires these exact external symbol names.
// NOLINTBEGIN(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp,misc-use-internal-linkage)
dsd_audio_stream* __wrap_dsd_audio_open_output(const dsd_audio_params* params);
void __wrap_dsd_audio_close(dsd_audio_stream* stream);
int __wrap_dsd_audio_drain(dsd_audio_stream* stream);

// NOLINTEND(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp,misc-use-internal-linkage)

static dsd_audio_stream*
audio_wrap_existing_stream(int index) {
    return (dsd_audio_stream*)&g_audio_wrap_existing_streams[index];
}

static void
audio_wrap_reset(void) {
    DSD_MEMSET(g_audio_wrap_events, 0, sizeof g_audio_wrap_events);
    g_audio_wrap_event_count = 0;
    g_audio_wrap_open_count = 0;
}

static void
audio_wrap_record(int kind, dsd_audio_stream* stream, int async_output) {
    if (g_audio_wrap_event_count >= (int)(sizeof g_audio_wrap_events / sizeof g_audio_wrap_events[0])) {
        return;
    }
    g_audio_wrap_events[g_audio_wrap_event_count].kind = kind;
    g_audio_wrap_events[g_audio_wrap_event_count].stream = stream;
    g_audio_wrap_events[g_audio_wrap_event_count].async_output = async_output;
    g_audio_wrap_event_count++;
}

// NOLINTBEGIN(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp,misc-use-internal-linkage)
dsd_audio_stream*
__wrap_dsd_audio_open_output(const dsd_audio_params* params) {
    int index = g_audio_wrap_open_count;
    if (index >= (int)(sizeof g_audio_wrap_open_streams / sizeof g_audio_wrap_open_streams[0])) {
        index = (int)(sizeof g_audio_wrap_open_streams / sizeof g_audio_wrap_open_streams[0]) - 1;
    }
    dsd_audio_stream* stream = (dsd_audio_stream*)&g_audio_wrap_open_streams[index];
    g_audio_wrap_open_count++;
    g_audio_wrap_start_at_once = params ? params->start_at_once : -1;
    audio_wrap_record(DSD_AUDIO_WRAP_EVENT_OPEN, stream, params ? params->async_output : 0);
    return stream;
}

void
__wrap_dsd_audio_close(dsd_audio_stream* stream) {
    audio_wrap_record(DSD_AUDIO_WRAP_EVENT_CLOSE, stream, 0);
}

int
__wrap_dsd_audio_drain(dsd_audio_stream* stream) {
    audio_wrap_record(DSD_AUDIO_WRAP_EVENT_DRAIN, stream, 0);
    return 0;
}

// NOLINTEND(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp,misc-use-internal-linkage)
#endif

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
expect_float_close(const char* label, float got, float want, float tol) {
    if (fabsf(got - want) > tol) {
        DSD_FPRINTF(stderr, "FAIL: %s (got %.6f want %.6f tol %.6f)\n", label, got, want, tol);
        return 1;
    }
    return 0;
}

static int
create_temp_wav_path(const char* prefix, char* out_path, size_t out_path_sz) {
    int fd = dsd_test_mkstemp(out_path, out_path_sz, prefix);
    if (fd < 0) {
        DSD_FPRINTF(stderr, "FAIL: dsd_test_mkstemp failed for %s: %s\n", prefix, strerror(errno));
        return 1;
    }
    (void)dsd_close(fd);
    (void)remove(out_path);
    return 0;
}

static int
create_temp_file_fd(const char* prefix, char* out_path, size_t out_path_sz) {
    int fd = dsd_test_mkstemp(out_path, out_path_sz, prefix);
    if (fd < 0) {
        DSD_FPRINTF(stderr, "FAIL: dsd_test_mkstemp failed for %s: %s\n", prefix, strerror(errno));
    }
    return fd;
}

/* A private temp file named with @p suffix and holding @p data: written and closed under its mkstemp name first,
 * then renamed, because Windows refuses to rename a file that is still open. Returns 0, or 1 after reporting why. */
static int
create_temp_file_with_suffix(const char* prefix, const char* suffix, const void* data, size_t len, char* out_path,
                             size_t out_path_sz) {
    char base_path[DSD_AUDIO_TEST_PATH_MAX] = {0};
    int fd = create_temp_file_fd(prefix, base_path, sizeof base_path);
    if (fd < 0) {
        return 1;
    }
    const int written = dsd_write(fd, data, len) == (ssize_t)len;
    if (dsd_close(fd) != 0 || !written) {
        DSD_FPRINTF(stderr, "FAIL: write temp file for %s\n", prefix);
        (void)remove(base_path);
        return 1;
    }

    if (DSD_SNPRINTF(out_path, out_path_sz, "%s%s", base_path, suffix) >= (int)out_path_sz) {
        DSD_FPRINTF(stderr, "FAIL: suffixed temp path too long for %s\n", prefix);
        (void)remove(base_path);
        return 1;
    }
    if (rename(base_path, out_path) != 0) {
        DSD_FPRINTF(stderr, "FAIL: rename temp file to %s failed: %s\n", out_path, strerror(errno));
        (void)remove(base_path);
        return 1;
    }
    return 0;
}

static int
create_temp_dir_with_suffix(const char* prefix, const char* suffix, char* out_path, size_t out_path_sz) {
    char base_path[DSD_AUDIO_TEST_PATH_MAX] = {0};
    if (dsd_test_mkdtemp(base_path, sizeof base_path, prefix) == NULL) {
        DSD_FPRINTF(stderr, "FAIL: dsd_test_mkdtemp failed for %s: %s\n", prefix, strerror(errno));
        return 1;
    }
    if (DSD_SNPRINTF(out_path, out_path_sz, "%s%s", base_path, suffix) >= (int)out_path_sz) {
        DSD_FPRINTF(stderr, "FAIL: suffixed temp dir path too long for %s\n", prefix);
        (void)dsd_test_rmdir(base_path);
        return 1;
    }
    if (rename(base_path, out_path) != 0) {
        DSD_FPRINTF(stderr, "FAIL: rename temp dir to %s failed: %s\n", out_path, strerror(errno));
        (void)dsd_test_rmdir(base_path);
        return 1;
    }
    return 0;
}

static SNDFILE*
open_temp_wav_writer(const char* path, int channels) {
    SF_INFO info;
    DSD_MEMSET(&info, 0, sizeof info);
    info.samplerate = 8000;
    info.channels = channels;
    info.format = SF_FORMAT_WAV | SF_FORMAT_PCM_16;
    return sf_open(path, SFM_WRITE, &info);
}

static int
read_wav_samples(const char* path, int channels, short* out, size_t out_count) {
    SF_INFO info;
    DSD_MEMSET(&info, 0, sizeof info);
    SNDFILE* file = sf_open(path, SFM_READ, &info);
    if (!file) {
        DSD_FPRINTF(stderr, "FAIL: sf_open read failed for %s: %s\n", path, sf_strerror(NULL));
        return 1;
    }

    int rc = 0;
    rc |= expect_int_eq("wav read channel count", info.channels, channels);
    sf_count_t nread = sf_read_short(file, out, (sf_count_t)out_count);
    rc |= expect_int_eq("wav read sample count", (int)nread, (int)out_count);
    sf_close(file);
    return rc;
}

static int
read_short_file_samples(const char* path, short* out, size_t out_count) {
    FILE* file = dsd_fopen_existing_regular_file(path, "rb");
    if (!file) {
        DSD_FPRINTF(stderr, "FAIL: fopen read failed for %s\n", path);
        return 1;
    }

    size_t nread = fread(out, sizeof(short), out_count, file);
    fclose(file);
    return expect_int_eq("short file read sample count", (int)nread, (int)out_count);
}

static int
test_audio_mono_to_stereo_duplicates_samples(void) {
    const short in_s[3] = {-4, 0, 1234};
    short out_s[6] = {0};
    audio_mono_to_stereo_s16(in_s, out_s, 3);

    int rc = 0;
    for (int i = 0; i < 3; i++) {
        const size_t out_idx = (size_t)i * 2U;
        char label[64];
        DSD_SNPRINTF(label, sizeof label, "mono s16 left %d", i);
        rc |= expect_int_eq(label, out_s[out_idx], in_s[i]);
        DSD_SNPRINTF(label, sizeof label, "mono s16 right %d", i);
        rc |= expect_int_eq(label, out_s[out_idx + 1U], in_s[i]);
    }

    short guard_s[2] = {7, 8};
    audio_mono_to_stereo_s16(NULL, guard_s, 1);
    audio_mono_to_stereo_s16(in_s, NULL, 1);
    rc |= expect_int_eq("mono s16 null input guard", guard_s[0], 7);
    rc |= expect_int_eq("mono s16 null output guard", guard_s[1], 8);
    return rc;
}

static int
test_audio_mix_helpers_apply_channel_gates(void) {
    const short left_s[2] = {1, 2};
    const short right_s[2] = {10, 20};
    short stereo_s[4] = {-1, -1, -1, -1};
    audio_mix_interleave_stereo_s16(left_s, right_s, 2, 1, 0, stereo_s);

    short mono[2] = {-1, -1};
    audio_mix_mono_sum_s16(left_s, right_s, 2, 1, 1, NULL, mono);

    int rc = 0;
    rc |= expect_int_eq("mix s16 muted left 0", stereo_s[0], 0);
    rc |= expect_int_eq("mix s16 right 0", stereo_s[1], 10);
    rc |= expect_int_eq("mix s16 muted left 1", stereo_s[2], 0);
    rc |= expect_int_eq("mix s16 right 1", stereo_s[3], 20);
    // Two talkers are summed, not averaged (issue #518): each keeps its own level.
    rc |= expect_int_eq("mono sum 0", mono[0], 11);
    rc |= expect_int_eq("mono sum 1", mono[1], 22);

    audio_mix_mono_sum_s16(left_s, right_s, 2, 1, 0, NULL, mono);
    rc |= expect_int_eq("mono left only", mono[0], 1);
    audio_mix_mono_sum_s16(left_s, right_s, 2, 0, 1, NULL, mono);
    rc |= expect_int_eq("mono right only", mono[0], 10);
    audio_mix_mono_sum_s16(left_s, right_s, 2, 0, 0, NULL, mono);
    rc |= expect_int_eq("mono neither slot", mono[0], 0);

    short guard_s[2] = {7, 8};
    audio_mix_interleave_stereo_s16(NULL, right_s, 1, 0, 0, guard_s);
    rc |= expect_int_eq("mix s16 null guard left", guard_s[0], 7);
    rc |= expect_int_eq("mix s16 null guard right", guard_s[1], 8);
    return rc;
}

static int
test_upsample_repeats_into_selected_slot_buffer(void) {
    static dsd_state state;
    DSD_MEMSET(&state, 0, sizeof(state));

    static float left[6];
    static float right[6];
    for (int i = 0; i < 6; i++) {
        left[i] = -1.0f;
        right[i] = -2.0f;
    }
    state.audio_out_float_buf_p = left;
    state.audio_out_float_buf_pR = right;
    upsample(&state, 1.25f);

    int rc = 0;
    for (int i = 0; i < 6; i++) {
        char label[64];
        DSD_SNPRINTF(label, sizeof label, "upsample left repeat %d", i);
        rc |= expect_float_close(label, left[i], 1.25f, 1e-6f);
        DSD_SNPRINTF(label, sizeof label, "upsample right unchanged %d", i);
        rc |= expect_float_close(label, right[i], -2.0f, 1e-6f);
    }

    DSD_MEMSET(&state, 0, sizeof(state));
    for (int i = 0; i < 6; i++) {
        left[i] = -1.0f;
        right[i] = -2.0f;
    }
    state.audio_out_float_buf_p = left;
    state.audio_out_float_buf_pR = right;
    state.dmr_stereo = 1;
    state.currentslot = 1;
    upsample(&state, -0.5f);

    for (int i = 0; i < 6; i++) {
        char label[64];
        DSD_SNPRINTF(label, sizeof label, "upsample stereo left unchanged %d", i);
        rc |= expect_float_close(label, left[i], -1.0f, 1e-6f);
        DSD_SNPRINTF(label, sizeof label, "upsample stereo right repeat %d", i);
        rc |= expect_float_close(label, right[i], -0.5f, 1e-6f);
    }

    upsample(NULL, 9.0f);
    state.audio_out_float_buf_pR = NULL;
    upsample(&state, 9.0f);
    return rc;
}

static int
test_manual_analog_gain_helper(void) {
    static dsd_opts opts = {0};
    static dsd_state state = {0};
    int rc = 0;

    opts.audio_gainA = 40.0f;
    short short_samples[3] = {100, -200, 0};
    analog_gain(&opts, &state, short_samples, 3);
    rc |= expect_int_eq("analog gain short positive", short_samples[0], 200);
    rc |= expect_int_eq("analog gain short negative", short_samples[1], -400);
    rc |= expect_int_eq("analog gain short zero", short_samples[2], 0);

    /* 50% is 2.5x, so any sample past +/-13107 leaves the int16 range; it must saturate,
       not wrap through an out-of-range conversion. */
    opts.audio_gainA = 50.0f;
    short loud_samples[6] = {20000, -20000, 13107, 13108, -13108, 32767};
    analog_gain(&opts, &state, loud_samples, 6);
    rc |= expect_int_eq("analog gain saturates positive", loud_samples[0], 32767);
    rc |= expect_int_eq("analog gain saturates negative", loud_samples[1], -32768);
    rc |= expect_int_eq("analog gain largest in range", loud_samples[2], 32767);
    rc |= expect_int_eq("analog gain first past the top", loud_samples[3], 32767);
    rc |= expect_int_eq("analog gain first past the bottom", loud_samples[4], -32768);
    rc |= expect_int_eq("analog gain full scale", loud_samples[5], 32767);

    return rc;
}

/* What a decoder does with its left (right) frame: the slot's voice chain, then short staging. */
static void
chain_and_stage_left(const dsd_opts* opts, dsd_state* state) {
    dsd_voice_chain_run(opts, state, 0, state->audio_out_temp_buf, NULL);
    dsd_voice_stage_short_left(opts, state);
}

static void
chain_and_stage_right(const dsd_opts* opts, dsd_state* state) {
    dsd_voice_chain_run(opts, state, 1, state->audio_out_temp_bufR, NULL);
    dsd_voice_stage_short_right(opts, state);
}

static int
test_process_audio_native_left_clamps_and_tracks_output(void) {
    static dsd_opts opts = {0};
    static dsd_state state = {0};
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);

    // A gain setting below 0 passes the frame at unity, so the chain's own int16 saturation is what reaches staging.
    opts.audio_gain = -1.0f;
    opts.pulse_digi_rate_out = 8000;
    static short out[200];
    static float out_float[200];
    DSD_MEMSET(out, 0, sizeof(out));
    DSD_MEMSET(out_float, 0, sizeof(out_float));
    state.audio_out_buf = out;
    state.audio_out_float_buf = out_float;
    state.audio_out_temp_buf[0] = 40000.0f;
    state.audio_out_temp_buf[1] = -40000.0f;
    state.audio_out_temp_buf[2] = 100.0f;
    state.audio_out_buf_p = state.audio_out_buf;
    state.audio_out_float_buf_p = state.audio_out_float_buf;
    // Samples an earlier frame counted and no mixer played (issue #654): the count is this frame's alone.
    state.audio_out_idx = 480;

    chain_and_stage_left(&opts, &state);

    int rc = 0;
    rc |= expect_int_eq("left clamp positive output", out[0], 32767);
    rc |= expect_int_eq("left clamp negative output", out[1], -32768);
    rc |= expect_int_eq("left unity sample output", out[2], 100);
    rc |= expect_int_eq("left mirror positive", state.s_l[0], 32767);
    rc |= expect_int_eq("left mirror negative", state.s_l[1], -32768);
    rc |= expect_int_eq("left native index", state.audio_out_idx, 160);
    rc |= expect_int_eq("left native long index", state.audio_out_idx2, 160);
    rc |= expect_true("left output pointer advanced", state.audio_out_buf_p == out + 160);
    rc |= expect_float_close("left unity reads 0 dB", state.aout_gain, 0.0f, 1e-6f);
    return rc;
}

static int
test_process_audio_native_right_clamps_and_tracks_output(void) {
    static dsd_opts opts = {0};
    static dsd_state state = {0};
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);

    // A fixed -g is a plain multiplier, the setting itself (issue #653), under the speech AGC's ceiling (issue #518).
    opts.audio_gainR = 3.0f;
    opts.pulse_digi_rate_out = 8000;
    static short out[200];
    static float out_float[200];
    DSD_MEMSET(out, 0, sizeof(out));
    DSD_MEMSET(out_float, 0, sizeof(out_float));
    state.audio_out_bufR = out;
    state.audio_out_float_bufR = out_float;
    state.audio_out_temp_bufR[0] = 9000.0f;
    state.audio_out_temp_bufR[1] = -9000.0f;
    state.audio_out_temp_bufR[2] = 100.0f;
    state.audio_out_buf_pR = state.audio_out_bufR;
    state.audio_out_float_buf_pR = state.audio_out_float_bufR;

    chain_and_stage_right(&opts, &state);

    int rc = 0;
    rc |= expect_int_eq("right scaled positive output", out[0], 27000);
    rc |= expect_int_eq("right scaled negative output", out[1], -27000);
    rc |= expect_int_eq("right scaled sample output", out[2], 300);
    rc |= expect_int_eq("right mirror positive", state.s_r[0], 27000);
    rc |= expect_int_eq("right mirror negative", state.s_r[1], -27000);
    rc |= expect_int_eq("right native index", state.audio_out_idxR, 160);
    rc |= expect_int_eq("right native long index", state.audio_out_idx2R, 160);
    rc |= expect_true("right output pointer advanced", state.audio_out_buf_pR == out + 160);
    rc |= expect_float_close("right fixed gain reads in dB", state.aout_gainR, 9.5424f, 1e-3f);
    dsd_state_ext_free_all(&state);
    return rc;
}

/* The int16 sample the auto gain's opening (DSD_VOICE_LEVEL_OPEN_GAIN_DB over the -g 1 level) stages @p x at. */
static short
at_open_gain(double x) {
    return (short)lrint(x * pow(10.0, (double)DSD_VOICE_LEVEL_OPEN_GAIN_DB / 20.0));
}

/* Auto gain (issue #518) opens a reception at its opening gain on a fresh state, on either slot: the first frame stages
   at that gain from its first sample and reads it in dB. */
static int
test_process_audio_auto_gain_opens_at_the_opening_gain(void) {
    static dsd_opts opts = {0};
    static dsd_state state = {0};
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);

    opts.audio_gain = 0.0f;
    opts.pulse_digi_rate_out = 8000;
    static short out[200];
    static float out_float[200];
    DSD_MEMSET(out, 0, sizeof(out));
    DSD_MEMSET(out_float, 0, sizeof(out_float));
    state.audio_out_buf = out;
    state.audio_out_float_buf = out_float;
    for (int i = 0; i < 160; i++) {
        state.audio_out_temp_buf[i] = 1000.0f;
    }
    state.audio_out_buf_p = state.audio_out_buf;
    state.audio_out_float_buf_p = state.audio_out_float_buf;

    chain_and_stage_left(&opts, &state);

    int rc = 0;
    rc |= expect_int_eq("auto gain first sample at the opening gain", out[0], at_open_gain(1000.0));
    rc |= expect_int_eq("auto gain last sample at the opening gain", out[159], at_open_gain(1000.0));
    rc |= expect_float_close("auto gain reads the opening gain", state.aout_gain, DSD_VOICE_LEVEL_OPEN_GAIN_DB, 1e-6f);
    rc |= expect_int_eq("auto gain output index", state.audio_out_idx, 160);
    dsd_state_ext_free_all(&state);
    return rc;
}

static int
test_process_audio_right_auto_gain_opens_at_the_opening_gain(void) {
    static dsd_opts opts = {0};
    static dsd_state state = {0};
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);

    opts.audio_gainR = 0.0f;
    opts.pulse_digi_rate_out = 8000;
    static short out[200];
    static float out_float[200];
    DSD_MEMSET(out, 0, sizeof(out));
    DSD_MEMSET(out_float, 0, sizeof(out_float));
    state.audio_out_bufR = out;
    state.audio_out_float_bufR = out_float;
    state.audio_out_temp_bufR[0] = 1000.0f;
    state.audio_out_temp_bufR[1] = -2000.0f;
    state.audio_out_temp_bufR[2] = 250.0f;
    state.audio_out_temp_bufR[3] = -4000.0f;
    state.audio_out_buf_pR = state.audio_out_bufR;
    state.audio_out_float_buf_pR = state.audio_out_float_bufR;

    chain_and_stage_right(&opts, &state);

    int rc = 0;
    rc |= expect_int_eq("right auto gain first sample", out[0], at_open_gain(1000.0));
    rc |= expect_int_eq("right auto gain negative sample", out[1], at_open_gain(-2000.0));
    rc |= expect_int_eq("right auto gain small sample", out[2], at_open_gain(250.0));
    rc |= expect_int_eq("right auto gain peak sample", out[3], at_open_gain(-4000.0));
    rc |= expect_int_eq("right auto gain mirror sample", state.s_r[0], at_open_gain(1000.0));
    rc |= expect_float_close("right auto gain reads the opening gain", state.aout_gainR, DSD_VOICE_LEVEL_OPEN_GAIN_DB,
                             1e-6f);
    rc |= expect_int_eq("right auto gain output index", state.audio_out_idxR, 160);
    rc |= expect_int_eq("right auto gain long output index", state.audio_out_idx2R, 160);
    rc |= expect_true("right auto gain output pointer advanced", state.audio_out_buf_pR == out + 160);
    dsd_state_ext_free_all(&state);
    return rc;
}

static int
test_stage_short_left_upsampled_clamps_and_tracks_output(void) {
    static dsd_opts opts = {0};
    static dsd_state state = {0};
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);

    opts.audio_gain = 1.0f;
    opts.pulse_digi_rate_out = 48000;
    static short out[1000];
    static float out_float[1000];
    DSD_MEMSET(out, 0, sizeof(out));
    DSD_MEMSET(out_float, 0, sizeof(out_float));
    state.audio_out_buf = out;
    state.audio_out_float_buf = out_float;
    state.audio_out_buf_p = state.audio_out_buf;
    state.audio_out_float_buf_p = state.audio_out_float_buf;
    state.audio_out_temp_buf[0] = 40000.0f;
    state.audio_out_temp_buf[1] = -40000.0f;
    state.audio_out_temp_buf[2] = 123.0f;
    state.audio_out_idx = 160; // a stale count (issue #654)

    dsd_voice_stage_short_left(&opts, &state);

    int rc = 0;
    rc |= expect_int_eq("left upsample clamp positive first", out[0], 32767);
    rc |= expect_int_eq("left upsample clamp positive repeat", out[5], 32767);
    rc |= expect_int_eq("left upsample clamp negative first", out[6], -32768);
    rc |= expect_int_eq("left upsample clamp negative repeat", out[11], -32768);
    rc |= expect_int_eq("left upsample repeated sample", out[12], 123);
    rc |= expect_int_eq("left upsample mirror positive", state.s_lu[0], 32767);
    rc |= expect_int_eq("left upsample mirror negative", state.s_lu[6], -32768);
    rc |= expect_int_eq("left upsample index", state.audio_out_idx, 960);
    rc |= expect_int_eq("left upsample long index", state.audio_out_idx2, 960);
    rc |= expect_true("left upsample output pointer advanced", state.audio_out_buf_p == out + 960);
    rc |= expect_true("left upsample float pointer advanced", state.audio_out_float_buf_p == out_float + 960);
    return rc;
}

static int
test_process_audio_upsampled_right_clamps_and_tracks_output(void) {
    static dsd_opts opts = {0};
    static dsd_state state = {0};
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);

    // Unity through the chain's int16 saturation (a setting below 0): the samples staging clamps and repeats.
    opts.audio_gainR = -1.0f;
    opts.pulse_digi_rate_out = 48000;
    state.dmr_stereo = 1;
    state.currentslot = 1;
    static short out[1000];
    static float out_float[1000];
    DSD_MEMSET(out, 0, sizeof(out));
    DSD_MEMSET(out_float, 0, sizeof(out_float));
    state.audio_out_bufR = out;
    state.audio_out_float_bufR = out_float;
    state.audio_out_buf_pR = state.audio_out_bufR;
    state.audio_out_float_buf_pR = state.audio_out_float_bufR;
    state.audio_out_temp_bufR[0] = 50000.0f;
    state.audio_out_temp_bufR[1] = -50000.0f;
    state.audio_out_temp_bufR[2] = -321.0f;

    chain_and_stage_right(&opts, &state);

    int rc = 0;
    rc |= expect_int_eq("right upsample clamp positive first", out[0], 32767);
    rc |= expect_int_eq("right upsample clamp positive repeat", out[5], 32767);
    rc |= expect_int_eq("right upsample clamp negative first", out[6], -32768);
    rc |= expect_int_eq("right upsample clamp negative repeat", out[11], -32768);
    rc |= expect_int_eq("right upsample repeated sample", out[12], -321);
    rc |= expect_int_eq("right upsample mirror positive", state.s_ru[0], 32767);
    rc |= expect_int_eq("right upsample mirror negative", state.s_ru[6], -32768);
    rc |= expect_int_eq("right upsample index", state.audio_out_idxR, 960);
    rc |= expect_int_eq("right upsample long index", state.audio_out_idx2R, 960);
    rc |= expect_true("right upsample output pointer advanced", state.audio_out_buf_pR == out + 960);
    rc |= expect_true("right upsample float pointer advanced", state.audio_out_float_buf_pR == out_float + 960);
    return rc;
}

/* Issue #861: every 16-bit voice output rounds the int16-scale float to nearest, as mbelib-neo's own D-STAR and AMBE+2
 * short output does, instead of truncating toward zero. A truncating cast would turn sub-step mute noise into digital
 * silence and bias every sample toward zero. */
static const float k_round_in[5] = {0.6f, -0.6f, 1.4f, -1.6f, 0.4f};
static const short k_round_want[5] = {1, -1, 1, -2, 0};

static void
seed_round_frame(float* frame) {
    DSD_MEMSET(frame, 0, 160U * sizeof(float));
    for (size_t i = 0; i < 5U; i++) {
        frame[i] = k_round_in[i];
    }
}

static int
expect_rounded(const char* label, const short* got, size_t stride) {
    int rc = 0;
    for (size_t i = 0; i < 5U; i++) {
        if (got[i * stride] != k_round_want[i]) {
            DSD_FPRINTF(stderr, "FAIL: %s sample %zu: got %d want %d\n", label, i, got[i * stride], k_round_want[i]);
            rc = 1;
        }
    }
    return rc;
}

static int
test_voice_outputs_round_to_nearest(void) {
    static dsd_opts opts;
    static dsd_state state;
    static short out[1000];
    static float out_float[1000];
    static short outR[1000];
    static float out_floatR[1000];
    int rc = 0;

    for (int rate = 8000; rate <= 48000; rate += 40000) {
        DSD_MEMSET(&opts, 0, sizeof opts);
        DSD_MEMSET(&state, 0, sizeof state);
        DSD_MEMSET(out, 0, sizeof out);
        DSD_MEMSET(out_float, 0, sizeof out_float);
        DSD_MEMSET(outR, 0, sizeof outR);
        DSD_MEMSET(out_floatR, 0, sizeof out_floatR);
        // A gain setting below 0 passes the frame at unity, so the samples reach staging as given.
        opts.audio_gain = -1.0f;
        opts.audio_gainR = -1.0f;
        opts.pulse_digi_rate_out = rate;
        state.audio_out_buf = out;
        state.audio_out_float_buf = out_float;
        state.audio_out_buf_p = out;
        state.audio_out_float_buf_p = out_float;
        state.audio_out_bufR = outR;
        state.audio_out_float_bufR = out_floatR;
        state.audio_out_buf_pR = outR;
        state.audio_out_float_buf_pR = out_floatR;
        seed_round_frame(state.audio_out_temp_buf);
        seed_round_frame(state.audio_out_temp_bufR);

        chain_and_stage_left(&opts, &state);
        // upsample() picks its buffer from the current slot on a two-slot decode.
        state.dmr_stereo = 1;
        state.currentslot = 1;
        chain_and_stage_right(&opts, &state);

        const size_t stride = rate > 8000 ? 6U : 1U;
        rc |= expect_rounded(rate > 8000 ? "upsampled left" : "native left", out, stride);
        rc |= expect_rounded(rate > 8000 ? "upsampled right" : "native right", outR, stride);
        rc |= expect_rounded(rate > 8000 ? "upsampled left mirror" : "native left mirror",
                             rate > 8000 ? state.s_lu : state.s_l, stride);
        rc |= expect_rounded(rate > 8000 ? "upsampled right mirror" : "native right mirror",
                             rate > 8000 ? state.s_ru : state.s_r, stride);
        dsd_state_ext_free_all(&state);
    }

    char path[DSD_AUDIO_TEST_PATH_MAX] = {0};
    short samples[320] = {0};
    for (int writer = 0; writer < 3; writer++) {
        DSD_MEMSET(&opts, 0, sizeof opts);
        DSD_MEMSET(&state, 0, sizeof state);
        if (create_temp_wav_path("dsdneo_audio_round", path, sizeof path) != 0) {
            return 1;
        }
        SNDFILE* file = open_temp_wav_writer(path, writer == 2 ? 2 : 1);
        if (!file) {
            DSD_FPRINTF(stderr, "FAIL: sf_open write failed for %s: %s\n", path, sf_strerror(NULL));
            (void)remove(path);
            return 1;
        }
        seed_round_frame(state.audio_out_temp_buf);
        seed_round_frame(state.audio_out_temp_bufR);
        if (writer == 1) {
            opts.wav_out_fR = file;
            writeSynthesizedVoiceR(&opts, &state);
        } else {
            opts.wav_out_f = file;
            if (writer == 0) {
                writeSynthesizedVoice(&opts, &state);
            } else {
                writeSynthesizedVoiceMS(&opts, &state);
            }
        }
        sf_close(file);
        DSD_MEMSET(samples, 0, sizeof samples);
        rc |= read_wav_samples(path, writer == 2 ? 2 : 1, samples, writer == 2 ? 320U : 160U);
        static const char* const k_labels[3] = {"wav left", "wav right", "wav mono-to-stereo"};
        rc |= expect_rounded(k_labels[writer], samples, writer == 2 ? 2U : 1U);
        (void)remove(path);
    }
    return rc;
}

static int
test_play_synthesized_voice_slot_off_clears_pending_output(void) {
    static dsd_opts opts = {0};
    static dsd_state state = {0};
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);

    opts.slot1_on = 0;
    static short out[200];
    static float out_float[200];
    for (int i = 0; i < 200; i++) {
        out[i] = (short)(i + 1);
        out_float[i] = (float)(i + 1);
    }
    state.audio_out_buf = out;
    state.audio_out_float_buf = out_float;
    state.audio_out_buf_p = out + 55;
    state.audio_out_float_buf_p = out_float + 55;
    state.audio_out_idx = 55;
    state.audio_out_idx2 = 77;

    playSynthesizedVoice(&opts, &state);

    int rc = 0;
    for (int i = 0; i < 100; i++) {
        char label[64];
        DSD_SNPRINTF(label, sizeof label, "slot-off clears short %d", i);
        rc |= expect_int_eq(label, out[i], 0);
        DSD_SNPRINTF(label, sizeof label, "slot-off clears float %d", i);
        rc |= expect_float_close(label, out_float[i], 0.0f, 1e-6f);
    }
    rc |= expect_true("slot-off short pointer reset", state.audio_out_buf_p == out + 100);
    rc |= expect_true("slot-off float pointer reset", state.audio_out_float_buf_p == out_float + 100);
    rc |= expect_int_eq("slot-off index reset", state.audio_out_idx, 0);
    rc |= expect_int_eq("slot-off long index reset", state.audio_out_idx2, 0);
    return rc;
}

static int
test_play_synthesized_voice_fd_writes_pending_pcm_and_resets_index(void) {
    static dsd_opts opts = {0};
    static dsd_state state = {0};
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);

    char path[DSD_AUDIO_TEST_PATH_MAX] = {0};
    int fd = create_temp_file_fd("dsdneo_audio_fd", path, sizeof path);
    if (fd < 0) {
        return 1;
    }

    opts.slot1_on = 1;
    opts.audio_out = 1;
    opts.audio_out_type = 1;
    opts.audio_out_fd = fd;
    opts.delay = 2;
    // The legacy short output is reached only by SDRTrunk JSON playback.
    state.mbe_file_type = 3;
    static short out[8];
    static float out_float[8];
    static const short initial_out[8] = {101, -202, 303, -404, 505, -606, 707, -808};
    DSD_MEMCPY(out, initial_out, sizeof(out));
    DSD_MEMSET(out_float, 0, sizeof(out_float));
    state.audio_out_buf = out;
    state.audio_out_float_buf = out_float;
    state.audio_out_buf_p = out + 4;
    state.audio_out_float_buf_p = out_float + 4;
    state.audio_out_idx = 4;
    state.audio_out_idx2 = 4;

    playSynthesizedVoice(&opts, &state);
    (void)dsd_close(fd);
    opts.audio_out_fd = -1;

    short samples[4] = {0};
    int rc = read_short_file_samples(path, samples, 4);
    rc |= expect_int_eq("fd write sample 0", samples[0], 101);
    rc |= expect_int_eq("fd write sample 1", samples[1], -202);
    rc |= expect_int_eq("fd write sample 2", samples[2], 303);
    rc |= expect_int_eq("fd write sample 3", samples[3], -404);
    rc |= expect_int_eq("fd write resets index", state.audio_out_idx, 0);
    rc |= expect_int_eq("fd write leaves long index", state.audio_out_idx2, 4);
    (void)remove(path);
    return rc;
}

/* Issue #652: under float output (-y) the legacy short output, which SDRTrunk JSON playback uses while a WAV is
 * written, writes its pending samples to the raw fd as f32, each the 16-bit sample / 32768, as every mixer does. */
static int
test_play_synthesized_voice_float_output_writes_f32(void) {
    static dsd_opts opts = {0};
    static dsd_state state = {0};
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);

    char path[DSD_AUDIO_TEST_PATH_MAX] = {0};
    int fd = create_temp_file_fd("dsdneo_audio_f32", path, sizeof path);
    if (fd < 0) {
        return 1;
    }
    opts.slot1_on = 1;
    opts.audio_out = 1;
    opts.audio_out_type = 1;
    opts.audio_out_fd = fd;
    opts.floating_point = 1;
    state.mbe_file_type = 3;
    static short out[8];
    static const short initial_out[8] = {16384, -8192, 32767, -32768, 505, -606, 707, -808};
    DSD_MEMCPY(out, initial_out, sizeof(out));
    state.audio_out_buf = out;
    state.audio_out_buf_p = out + 4;
    state.audio_out_idx = 4;
    state.audio_out_idx2 = 4;

    playSynthesizedVoice(&opts, &state);
    (void)dsd_close(fd);
    opts.audio_out_fd = -1;

    float samples[5] = {0.0f};
    size_t got = 0;
    FILE* file = dsd_fopen_existing_regular_file(path, "rb");
    int rc = expect_true("f32 legacy output readable", file != NULL);
    if (file) {
        got = fread(samples, sizeof(float), 5, file);
        fclose(file);
    }
    rc |= expect_int_eq("f32 legacy output sample count", (int)got, 4);
    rc |= expect_float_close("f32 legacy output sample 0", samples[0], 0.5f, 1e-9f);
    rc |= expect_float_close("f32 legacy output sample 1", samples[1], -0.25f, 1e-9f);
    rc |= expect_float_close("f32 legacy output sample 2", samples[2], 32767.0f / 32768.0f, 1e-9f);
    rc |= expect_float_close("f32 legacy output sample 3", samples[3], -1.0f, 1e-9f);
    rc |= expect_int_eq("f32 legacy output resets index", state.audio_out_idx, 0);
    (void)remove(path);
    return rc;
}

/* The legacy short output, which SDRTrunk JSON playback uses while a WAV is
 * being written, applies the talkgroup gate like every other output path: a
 * blocked call's pending samples are dropped, not written. */
static int
test_play_synthesized_voice_drops_blocked_talkgroup(void) {
    static dsd_opts opts = {0};
    static dsd_state state = {0};
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);

    char path[DSD_AUDIO_TEST_PATH_MAX] = {0};
    int fd = create_temp_file_fd("dsdneo_audio_gate", path, sizeof path);
    if (fd < 0) {
        return 1;
    }
    opts.slot1_on = 1;
    opts.audio_out = 1;
    opts.audio_out_type = 1;
    opts.audio_out_fd = fd;
    opts.delay = 0;
    // SDRTrunk JSON playback of a DMR call, the legacy output's only caller.
    state.mbe_file_type = 3;
    state.synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    static short out[8];
    static const short initial_out[8] = {101, -202, 303, -404, 505, -606, 707, -808};
    DSD_MEMCPY(out, initial_out, sizeof(out));
    state.audio_out_buf = out;
    state.audio_out_buf_p = out + 4;
    state.audio_out_idx = 4;
    state.audio_out_idx2 = 4;

    int rc = expect_int_eq("blocked talkgroup row", dsd_tg_policy_set_mode(&state, 123, 123, "B"), 0);
    const dsd_call_observation call = {.protocol = DSD_SYNC_DMR_BS_VOICE_POS,
                                       .slot = 0U,
                                       .kind = DSD_CALL_KIND_GROUP_VOICE,
                                       .ota_target_id = 123U,
                                       .policy_target_id = 123U,
                                       .ota_source_id = 1U};
    rc |= expect_int_eq("blocked talkgroup call", dsd_call_state_observe(&state, &call, DSD_CALL_BOUNDARY_BEGIN), 1);

    playSynthesizedVoice(&opts, &state);
    (void)dsd_close(fd);
    opts.audio_out_fd = -1;

    FILE* file = dsd_fopen_existing_regular_file(path, "rb");
    rc |= expect_true("blocked talkgroup output readable", file != NULL);
    if (file) {
        rc |= expect_int_eq("blocked talkgroup writes no pcm", fgetc(file), EOF);
        fclose(file);
    }
    rc |= expect_int_eq("blocked talkgroup drops pending index", state.audio_out_idx, 0);
    dsd_state_ext_free_all(&state);
    (void)remove(path);
    return rc;
}

static int g_psv_udp_blasts;

static void
psv_count_udp_blast(const dsd_opts* opts, dsd_state* state, size_t nsam, const void* data) {
    (void)opts;
    (void)state;
    (void)nsam;
    (void)data;
    g_psv_udp_blasts++;
}

/* Issue #574: the legacy short output, which SDRTrunk JSON playback uses, stamps audible audio when it writes its
 * pending samples, on the raw fd and on UDP; nothing is stamped for a muted output, slot 1 switched off, a blocked
 * talkgroup or samples still under the output delay, nor where no output receives them: the null output (-o null,
 * which keeps output type 9 once unmuted) and a local stream that is not open. */
static int
test_play_synthesized_voice_stamps_what_it_writes(void) {
    static const struct {
        const char* tag;
        int out_type;
        int audio_out;
        int slot1_on;
        int blocked;
        int delay;
        int want;
    } cases[] = {
        {"fd write", 1, 1, 1, 0, 2, 1},
        {"udp write", 8, 1, 1, 0, 2, 1},
        {"fd output muted", 1, 0, 1, 0, 2, 0},
        {"udp output muted", 8, 0, 1, 0, 2, 0},
        {"slot 1 switched off", 1, 1, 0, 0, 2, 0},
        {"blocked talkgroup", 1, 1, 1, 1, 2, 0},
        {"samples under the delay", 1, 1, 1, 0, 8, 0},
        {"null output", 9, 1, 1, 0, 2, 0},
        {"local stream not open", 0, 1, 1, 0, 2, 0},
    };

    static dsd_opts opts;
    static dsd_state state;

    /* The slot-off row clears the first 100 samples of both buffers and rewinds their write pointers there, the
     * pre-roll dsd_init.c leaves ahead of the write pointer, so each fixture holds that many. */
    enum { PSV_PREROLL_SAMPLES = 100 };

    static short out[PSV_PREROLL_SAMPLES];
    static float out_float[PSV_PREROLL_SAMPLES];
    int rc = 0;
    dsd_audio_activity_arm();
    dsd_udp_audio_hooks_set((dsd_udp_audio_hooks){.blast = psv_count_udp_blast});
    for (size_t c = 0U; c < sizeof(cases) / sizeof(cases[0]); c++) {
        DSD_MEMSET(&opts, 0, sizeof opts);
        DSD_MEMSET(&state, 0, sizeof state);
        char path[DSD_AUDIO_TEST_PATH_MAX] = {0};
        int fd = -1;
        if (cases[c].out_type == 1) {
            fd = create_temp_file_fd("dsdneo_audio_stamp", path, sizeof path);
            if (fd < 0) {
                rc = 1;
                continue;
            }
        }
        opts.slot1_on = cases[c].slot1_on;
        opts.audio_out = cases[c].audio_out;
        opts.audio_out_type = cases[c].out_type;
        opts.audio_out_fd = fd;
        opts.delay = cases[c].delay;
        state.mbe_file_type = 3;
        state.synctype = DSD_SYNC_DMR_BS_VOICE_POS;
        DSD_MEMSET(out, 0, sizeof(out));
        DSD_MEMSET(out_float, 0, sizeof(out_float));
        state.audio_out_buf = out;
        state.audio_out_float_buf = out_float;
        state.audio_out_buf_p = out + 4;
        state.audio_out_float_buf_p = out_float + 4;
        state.audio_out_idx = 4;
        if (cases[c].blocked) {
            rc |= expect_int_eq("stamp blocked row", dsd_tg_policy_set_mode(&state, 123, 123, "B"), 0);
            const dsd_call_observation call = {.protocol = DSD_SYNC_DMR_BS_VOICE_POS,
                                               .slot = 0U,
                                               .kind = DSD_CALL_KIND_GROUP_VOICE,
                                               .ota_target_id = 123U,
                                               .policy_target_id = 123U,
                                               .ota_source_id = 1U};
            rc |=
                expect_int_eq("stamp blocked call", dsd_call_state_observe(&state, &call, DSD_CALL_BOUNDARY_BEGIN), 1);
        }
        g_psv_udp_blasts = 0;
        dsd_audio_activity_reset();

        playSynthesizedVoice(&opts, &state);

        int written = g_psv_udp_blasts;
        if (fd >= 0) {
            dsd_stat_t st;
            DSD_MEMSET(&st, 0, sizeof(st));
            written = dsd_fstat(fd, &st) == 0 && st.st_size > 0 ? 1 : 0;
            (void)dsd_close(fd);
            (void)remove(path);
        }
        uint64_t stamp = 0U;
        dsd_audio_activity_read(&stamp, NULL);
        char tag[96];
        DSD_SNPRINTF(tag, sizeof(tag), "legacy output %s: written", cases[c].tag);
        rc |= expect_int_eq(tag, written, cases[c].want);
        DSD_SNPRINTF(tag, sizeof(tag), "legacy output %s: stamp", cases[c].tag);
        rc |= expect_int_eq(tag, stamp != 0U, cases[c].want);
        dsd_state_ext_free_all(&state);
    }
    dsd_udp_audio_hooks_set((dsd_udp_audio_hooks){0});
    dsd_audio_activity_reset();
    return rc;
}

static int
test_play_synthesized_voice_bad_fd_drops_pending_pcm(void) {
    static dsd_opts opts = {0};
    static dsd_state state = {0};
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);

    opts.slot1_on = 1;
    opts.audio_out = 1;
    opts.audio_out_type = 1;
    opts.audio_out_fd = -1;
    opts.delay = 0;
    // The legacy short output is reached only by SDRTrunk JSON playback.
    state.mbe_file_type = 3;
    static short out[4];
    static const short initial_out[4] = {1, 2, 3, 4};
    DSD_MEMCPY(out, initial_out, sizeof(out));
    state.audio_out_buf = out;
    state.audio_out_buf_p = out + 4;
    state.audio_out_idx = 4;

    playSynthesizedVoice(&opts, &state);

    return expect_int_eq("bad fd drops pending index", state.audio_out_idx, 0);
}

static int
test_drain_audio_output_guards_and_fd_sink(void) {
    dsd_drain_audio_output(NULL);

    static dsd_opts opts = {0};
    DSD_MEMSET(&opts, 0, sizeof opts);
    opts.audio_out = 0;
    opts.audio_out_type = 1;
    opts.audio_out_fd = -1;
    dsd_drain_audio_output(&opts);

    char path[DSD_AUDIO_TEST_PATH_MAX] = {0};
    int fd = create_temp_file_fd("dsdneo_audio_drain", path, sizeof path);
    if (fd < 0) {
        return 1;
    }

    opts.audio_out = 1;
    opts.audio_out_type = 1;
    opts.audio_out_fd = fd;
    dsd_drain_audio_output(&opts);
    (void)dsd_close(fd);
    (void)remove(path);
    return 0;
}

static int
test_drain_audio_output_drains_all_local_streams(void) {
#ifndef DSD_NEO_TEST_AUDIO_WRAP
    return 0;
#else
    static dsd_opts opts = {0};
    DSD_MEMSET(&opts, 0, sizeof opts);
    opts.audio_out = 1;
    opts.audio_out_type = 0;
    opts.audio_out_stream = audio_wrap_existing_stream(0);
    opts.audio_out_streamR = audio_wrap_existing_stream(1);
    opts.audio_raw_out = audio_wrap_existing_stream(2);

    audio_wrap_reset();
    dsd_drain_audio_output(&opts);

    int rc = expect_int_eq("local drain event count", g_audio_wrap_event_count, 3);
    rc |= expect_int_eq("primary stream drained", g_audio_wrap_events[0].kind, DSD_AUDIO_WRAP_EVENT_DRAIN);
    rc |= expect_true("primary drain stream", g_audio_wrap_events[0].stream == opts.audio_out_stream);
    rc |= expect_int_eq("right stream drained", g_audio_wrap_events[1].kind, DSD_AUDIO_WRAP_EVENT_DRAIN);
    rc |= expect_true("right drain stream", g_audio_wrap_events[1].stream == opts.audio_out_streamR);
    rc |= expect_int_eq("raw stream drained", g_audio_wrap_events[2].kind, DSD_AUDIO_WRAP_EVENT_DRAIN);
    rc |= expect_true("raw drain stream", g_audio_wrap_events[2].stream == opts.audio_raw_out);

    /* The end of a playback waits for the stream it wrote and no other (issue #1093); an output that is off or no sound
       device is not waited for. */
    audio_wrap_reset();
    dsd_drain_digital_output(&opts);
    rc |= expect_int_eq("digital drain event count", g_audio_wrap_event_count, 1);
    rc |= expect_int_eq("digital stream drained", g_audio_wrap_events[0].kind, DSD_AUDIO_WRAP_EVENT_DRAIN);
    rc |= expect_true("digital drain stream", g_audio_wrap_events[0].stream == opts.audio_out_stream);
    audio_wrap_reset();
    opts.audio_out = 0;
    dsd_drain_digital_output(&opts);
    opts.audio_out = 1;
    opts.audio_out_type = 8;
    dsd_drain_digital_output(&opts);
    dsd_drain_digital_output(NULL);
    rc |= expect_int_eq("no digital drain", g_audio_wrap_event_count, 0);
    return rc;
#endif
}

/* Issue #1093: a playback's output plays from the first block on, so a file of one voice frame is not held back behind
   the silent file that follows it; any other output keeps its cushion. */
static int
test_playback_output_starts_at_once(void) {
#ifndef DSD_NEO_TEST_AUDIO_WRAP
    return 0;
#else
    static const int k_types[] = {AUDIO_IN_PULSE, AUDIO_IN_STDIN};
    static dsd_opts opts = {0};
    int rc = 0;
    for (size_t i = 0; i < sizeof k_types / sizeof k_types[0]; i++) {
        for (int plays = 0; plays <= 1; plays++) {
            DSD_MEMSET(&opts, 0, sizeof opts);
            opts.audio_out = 1;
            opts.audio_in_type = k_types[i];
            opts.pulse_digi_rate_out = 8000;
            opts.pulse_digi_out_channels = 1;
            opts.playfiles = plays;
            audio_wrap_reset();
            g_audio_wrap_start_at_once = -1;
            rc |= expect_int_eq("output opens", openAudioOutput(&opts, NULL), 0);
            rc |= expect_int_eq("output starts at once", g_audio_wrap_start_at_once, plays);
        }
    }
    return rc;
#endif
}

static int
test_reconfigure_drains_sync_output_before_policy_close(void) {
#ifndef DSD_NEO_TEST_AUDIO_WRAP
    return 0;
#else
    static dsd_opts opts = {0};
    DSD_MEMSET(&opts, 0, sizeof opts);
    opts.audio_out = 1;
    opts.audio_out_type = 0;
    opts.analog_only = 0;
    opts.audio_output_async_policy = 0;
    opts.audio_in_type = AUDIO_IN_PULSE;
    opts.pulse_digi_rate_out = 8000;
    opts.pulse_digi_out_channels = 1;
    opts.audio_out_stream = audio_wrap_existing_stream(0);

    audio_wrap_reset();
    int rc =
        expect_int_eq("reconfigure sync to async succeeds", dsd_audio_reconfigure_output_for_input_policy(&opts), 0);
    rc |= expect_int_eq("sync reconfigure event count", g_audio_wrap_event_count, 3);
    rc |= expect_int_eq("sync stream drained first", g_audio_wrap_events[0].kind, DSD_AUDIO_WRAP_EVENT_DRAIN);
    rc |= expect_true("sync drain uses old stream", g_audio_wrap_events[0].stream == audio_wrap_existing_stream(0));
    rc |= expect_int_eq("sync stream closed after drain", g_audio_wrap_events[1].kind, DSD_AUDIO_WRAP_EVENT_CLOSE);
    rc |= expect_true("sync close uses old stream", g_audio_wrap_events[1].stream == audio_wrap_existing_stream(0));
    rc |= expect_int_eq("async stream reopened", g_audio_wrap_events[2].kind, DSD_AUDIO_WRAP_EVENT_OPEN);
    rc |= expect_int_eq("new open is async", g_audio_wrap_events[2].async_output, 1);
    rc |= expect_int_eq("async policy recorded", opts.audio_output_async_policy, 1);
    rc |= expect_true("new stream installed", opts.audio_out_stream == g_audio_wrap_events[2].stream);
    return rc;
#endif
}

static int
test_write_synthesized_voice_clamps_and_writes_left_mono(void) {
    static dsd_opts opts = {0};
    static dsd_state state = {0};
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);

    char path[DSD_AUDIO_TEST_PATH_MAX] = {0};
    if (create_temp_wav_path("dsdneo_audio_left", path, sizeof path) != 0) {
        return 1;
    }
    opts.wav_out_f = open_temp_wav_writer(path, 1);
    if (!opts.wav_out_f) {
        DSD_FPRINTF(stderr, "FAIL: sf_open write failed for %s: %s\n", path, sf_strerror(NULL));
        (void)remove(path);
        return 1;
    }

    state.audio_out_temp_buf[0] = 40000.0f;
    state.audio_out_temp_buf[1] = -40000.0f;
    state.audio_out_temp_buf[2] = 1234.0f;
    writeSynthesizedVoice(&opts, &state);
    sf_close(opts.wav_out_f);
    opts.wav_out_f = NULL;

    short samples[160] = {0};
    int rc = read_wav_samples(path, 1, samples, 160);
    rc |= expect_int_eq("write left clamp high", samples[0], 32767);
    rc |= expect_int_eq("write left clamp low", samples[1], -32768);
    rc |= expect_int_eq("write left normal sample", samples[2], 1234);
    rc |= expect_float_close("write left temp clamped high", state.audio_out_temp_buf[0], 32767.0f, 1e-6f);
    rc |= expect_float_close("write left temp clamped low", state.audio_out_temp_buf[1], -32768.0f, 1e-6f);
    (void)remove(path);
    return rc;
}

/* Issue #654: X2-TDMA stages either timeslot in the mono buffer, so its per-call WAV block for a timeslot comes from
 * audio_out_temp_buf and lands in that timeslot's file; slot 2 never reads audio_out_temp_bufR and slot 1's file never
 * receives it. */
static int
test_write_mono_voice_to_slot_wav_reads_left_buffer(void) {
    static dsd_opts opts = {0};
    static dsd_state state = {0};
    int rc = 0;
    for (int slot = 0; slot < 2; slot++) {
        DSD_MEMSET(&opts, 0, sizeof opts);
        DSD_MEMSET(&state, 0, sizeof state);
        char path[DSD_AUDIO_TEST_PATH_MAX] = {0};
        if (create_temp_wav_path("dsdneo_audio_slot", path, sizeof path) != 0) {
            return 1;
        }
        SNDFILE* wav = open_temp_wav_writer(path, 1);
        if (!wav) {
            (void)remove(path);
            return 1;
        }
        if (slot == 1) {
            opts.wav_out_fR = wav;
        } else {
            opts.wav_out_f = wav;
        }
        state.audio_out_temp_buf[0] = 40000.0f;
        state.audio_out_temp_buf[1] = 1111.0f;
        state.audio_out_temp_bufR[0] = -2222.0f;
        state.audio_out_temp_bufR[1] = -2222.0f;
        // The other slot's file is closed: the write goes to this slot's alone.
        dsd_write_mono_voice_to_slot_wav(&opts, &state, slot);
        sf_close(wav);
        opts.wav_out_f = NULL;
        opts.wav_out_fR = NULL;

        short samples[160] = {0};
        rc |= read_wav_samples(path, 1, samples, 160);
        rc |= expect_int_eq(slot ? "slot 2 wav takes left clamp" : "slot 1 wav takes left clamp", samples[0], 32767);
        rc |= expect_int_eq(slot ? "slot 2 wav takes left sample" : "slot 1 wav takes left sample", samples[1], 1111);
        (void)remove(path);
    }
    return rc;
}

static int
test_write_synthesized_voice_r_clamps_and_writes_right_mono(void) {
    static dsd_opts opts = {0};
    static dsd_state state = {0};
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);

    char path[DSD_AUDIO_TEST_PATH_MAX] = {0};
    if (create_temp_wav_path("dsdneo_audio_right", path, sizeof path) != 0) {
        return 1;
    }
    opts.wav_out_fR = open_temp_wav_writer(path, 1);
    if (!opts.wav_out_fR) {
        DSD_FPRINTF(stderr, "FAIL: sf_open write failed for %s: %s\n", path, sf_strerror(NULL));
        (void)remove(path);
        return 1;
    }

    state.audio_out_temp_bufR[0] = 45000.0f;
    state.audio_out_temp_bufR[1] = -45000.0f;
    state.audio_out_temp_bufR[2] = -2345.0f;
    writeSynthesizedVoiceR(&opts, &state);
    sf_close(opts.wav_out_fR);
    opts.wav_out_fR = NULL;

    short samples[160] = {0};
    int rc = read_wav_samples(path, 1, samples, 160);
    rc |= expect_int_eq("write right clamp high", samples[0], 32767);
    rc |= expect_int_eq("write right clamp low", samples[1], -32768);
    rc |= expect_int_eq("write right normal sample", samples[2], -2345);
    rc |= expect_float_close("write right temp clamped high", state.audio_out_temp_bufR[0], 32767.0f, 1e-6f);
    rc |= expect_float_close("write right temp clamped low", state.audio_out_temp_bufR[1], -32768.0f, 1e-6f);
    (void)remove(path);
    return rc;
}

static int
test_write_synthesized_voice_ms_duplicates_left_into_stereo_wav(void) {
    static dsd_opts opts = {0};
    static dsd_state state = {0};
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);

    char path[DSD_AUDIO_TEST_PATH_MAX] = {0};
    if (create_temp_wav_path("dsdneo_audio_ms", path, sizeof path) != 0) {
        return 1;
    }
    opts.wav_out_f = open_temp_wav_writer(path, 2);
    if (!opts.wav_out_f) {
        DSD_FPRINTF(stderr, "FAIL: sf_open write failed for %s: %s\n", path, sf_strerror(NULL));
        (void)remove(path);
        return 1;
    }

    state.audio_out_temp_buf[0] = 111.0f;
    state.audio_out_temp_buf[1] = -222.0f;
    writeSynthesizedVoiceMS(&opts, &state);
    sf_close(opts.wav_out_f);
    opts.wav_out_f = NULL;

    short samples[320] = {0};
    int rc = read_wav_samples(path, 2, samples, 320);
    rc |= expect_int_eq("write ms left duplicate 0", samples[0], 111);
    rc |= expect_int_eq("write ms right duplicate 0", samples[1], 111);
    rc |= expect_int_eq("write ms left duplicate 1", samples[2], -222);
    rc |= expect_int_eq("write ms right duplicate 1", samples[3], -222);
    (void)remove(path);
    return rc;
}

static int
test_open_audio_in_device_rejects_null_arguments(void) {
    static dsd_opts opts = {0};
    static dsd_state state = {0};
    return expect_int_eq("open input rejects null opts", openAudioInDevice(NULL, &state), -1)
           | expect_int_eq("open input rejects null state", openAudioInDevice(&opts, NULL), -1);
}

static int
test_open_audio_in_device_bin_symbol_file_resets_replay_state(void) {
    static dsd_opts opts = {0};
    static dsd_state state = {0};
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);

    char path[DSD_AUDIO_TEST_PATH_MAX] = {0};
    const unsigned char payload[4] = {0x02, 0x03, 0x01, 0x00};
    if (create_temp_file_with_suffix("dsdneo_audio_symbols", ".bin", payload, sizeof payload, path, sizeof path) != 0) {
        return 1;
    }

    opts.audio_in_type = AUDIO_IN_PULSE;
    opts.wav_sample_rate = 48000;
    DSD_SNPRINTF(opts.audio_in_dev, sizeof opts.audio_in_dev, "%s", path);
    state.use_throttle = 0;
    state.symbol_replay_next_deadline_ns = 12345;
    state.symbol_replay_format = DSD_SYMBOL_REPLAY_FORMAT_SOFT;
    state.symbol_replay_header_checked = 1;
    state.symbol_replay_has_soft = 1;

    int rc = expect_int_eq("open bin symbol input succeeds", openAudioInDevice(&opts, &state), 0);
    rc |= expect_int_eq("bin symbol input type", opts.audio_in_type, AUDIO_IN_SYMBOL_BIN);
    rc |= expect_true("bin symbol file opened", opts.symbolfile != NULL);
    rc |= expect_int_eq("bin symbol replay enables throttle", state.use_throttle, 1);
    rc |= expect_true("bin symbol replay clears deadline", state.symbol_replay_next_deadline_ns == 0);
    rc |=
        expect_int_eq("bin symbol replay resets format", state.symbol_replay_format, DSD_SYMBOL_REPLAY_FORMAT_UNKNOWN);
    rc |= expect_int_eq("bin symbol replay clears header check", state.symbol_replay_header_checked, 0);
    rc |= expect_int_eq("bin symbol replay clears soft flag", state.symbol_replay_has_soft, 0);
    if (opts.symbolfile) {
        fclose(opts.symbolfile);
        opts.symbolfile = NULL;
    }
    (void)remove(path);
    return rc;
}

static int
test_open_audio_in_device_float_symbol_file_preserves_soft_metadata(void) {
    static dsd_opts opts = {0};
    static dsd_state state = {0};
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);

    char path[DSD_AUDIO_TEST_PATH_MAX] = {0};
    const float payload[2] = {1.0f, -1.0f};
    if (create_temp_file_with_suffix("dsdneo_audio_symbols", ".raw", payload, sizeof payload, path, sizeof path) != 0) {
        return 1;
    }

    opts.audio_in_type = AUDIO_IN_PULSE;
    opts.wav_sample_rate = 48000;
    DSD_SNPRINTF(opts.audio_in_dev, sizeof opts.audio_in_dev, "%s", path);
    state.use_throttle = 1;
    state.symbol_replay_next_deadline_ns = 9876;
    state.symbol_replay_format = DSD_SYMBOL_REPLAY_FORMAT_SOFT;
    state.symbol_replay_header_checked = 1;
    state.symbol_replay_has_soft = 1;

    int rc = expect_int_eq("open float symbol input succeeds", openAudioInDevice(&opts, &state), 0);
    rc |= expect_int_eq("float symbol input type", opts.audio_in_type, AUDIO_IN_SYMBOL_FLT);
    rc |= expect_true("float symbol file opened", opts.symbolfile != NULL);
    rc |= expect_int_eq("float symbol replay clears throttle", state.use_throttle, 0);
    rc |= expect_true("float symbol replay clears deadline", state.symbol_replay_next_deadline_ns == 0);
    rc |= expect_int_eq("float symbol replay keeps format", state.symbol_replay_format, DSD_SYMBOL_REPLAY_FORMAT_SOFT);
    rc |= expect_int_eq("float symbol replay keeps header check", state.symbol_replay_header_checked, 1);
    rc |= expect_int_eq("float symbol replay keeps soft flag", state.symbol_replay_has_soft, 1);
    if (opts.symbolfile) {
        fclose(opts.symbolfile);
        opts.symbolfile = NULL;
    }
    (void)remove(path);
    return rc;
}

static int
test_open_audio_in_device_rejects_symbol_directory(void) {
    static dsd_opts opts = {0};
    static dsd_state state = {0};
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);

    char path[DSD_AUDIO_TEST_PATH_MAX] = {0};
    if (create_temp_dir_with_suffix("dsdneo_audio_symbols", ".bin", path, sizeof path) != 0) {
        return 1;
    }

    opts.audio_in_type = AUDIO_IN_WAV;
    opts.wav_sample_rate = 48000;
    DSD_SNPRINTF(opts.audio_in_dev, sizeof opts.audio_in_dev, "%s", path);
    state.use_throttle = 1;
    state.symbol_replay_next_deadline_ns = 4567;

    int rc = expect_int_eq("open symbol directory fails", openAudioInDevice(&opts, &state), -1);
    rc |= expect_int_eq("symbol directory preserves input type", opts.audio_in_type, AUDIO_IN_WAV);
    rc |= expect_true("symbol directory does not open symbol file", opts.symbolfile == NULL);
    rc |= expect_int_eq("symbol directory clears throttle", state.use_throttle, 0);
    rc |= expect_true("symbol directory clears deadline", state.symbol_replay_next_deadline_ns == 0);
    if (opts.symbolfile) {
        fclose(opts.symbolfile);
        opts.symbolfile = NULL;
    }
    if (dsd_test_rmdir(path) != 0) {
        DSD_FPRINTF(stderr, "FAIL: could not remove temp directory %s: %s\n", path, strerror(errno));
        rc |= 1;
    }
    return rc;
}

static int
test_async_output_policy_keeps_file_replays_synchronous(void) {
    int rc = 0;
    rc |= expect_int_eq("stdin output is synchronous", dsd_audio_input_type_uses_async_output(AUDIO_IN_STDIN, 0, "", 0),
                        0);
    rc |= expect_int_eq("wav replay output is synchronous",
                        dsd_audio_input_type_uses_async_output(AUDIO_IN_WAV, 0, "", 0), 0);
    rc |= expect_int_eq("bin symbol replay output is synchronous",
                        dsd_audio_input_type_uses_async_output(AUDIO_IN_SYMBOL_BIN, 0, "", 0), 0);
    rc |= expect_int_eq("float symbol replay output is synchronous",
                        dsd_audio_input_type_uses_async_output(AUDIO_IN_SYMBOL_FLT, 0, "", 0), 0);
    rc |= expect_int_eq("null input output is synchronous",
                        dsd_audio_input_type_uses_async_output(AUDIO_IN_NULL, 0, "", 0), 0);
    rc |= expect_int_eq("m17udp null input output may be async",
                        dsd_audio_input_type_uses_async_output(AUDIO_IN_NULL, 0, "m17udp:127.0.0.1:17000", 0), 1);
    rc |= expect_int_eq("m17 ip null input stays async after device mutation",
                        dsd_audio_input_type_uses_async_output(AUDIO_IN_NULL, 0, "pulse", 1), 1);
    rc |= expect_int_eq("pulse input output may be async",
                        dsd_audio_input_type_uses_async_output(AUDIO_IN_PULSE, 0, "", 0), 1);
    rc |= expect_int_eq("playfiles forces synchronous output",
                        dsd_audio_input_type_uses_async_output(AUDIO_IN_PULSE, 1, "", 0), 0);
    return rc;
}

int
main(void) {
    int rc = 0;
    rc |= test_audio_mono_to_stereo_duplicates_samples();
    rc |= test_audio_mix_helpers_apply_channel_gates();
    rc |= test_upsample_repeats_into_selected_slot_buffer();
    rc |= test_manual_analog_gain_helper();
    rc |= test_process_audio_native_left_clamps_and_tracks_output();
    rc |= test_process_audio_native_right_clamps_and_tracks_output();
    rc |= test_process_audio_auto_gain_opens_at_the_opening_gain();
    rc |= test_process_audio_right_auto_gain_opens_at_the_opening_gain();
    rc |= test_stage_short_left_upsampled_clamps_and_tracks_output();
    rc |= test_process_audio_upsampled_right_clamps_and_tracks_output();
    rc |= test_voice_outputs_round_to_nearest();
    rc |= test_play_synthesized_voice_slot_off_clears_pending_output();
    rc |= test_play_synthesized_voice_fd_writes_pending_pcm_and_resets_index();
    rc |= test_play_synthesized_voice_float_output_writes_f32();
    rc |= test_play_synthesized_voice_drops_blocked_talkgroup();
    rc |= test_play_synthesized_voice_bad_fd_drops_pending_pcm();
    rc |= test_play_synthesized_voice_stamps_what_it_writes();
    rc |= test_drain_audio_output_guards_and_fd_sink();
    rc |= test_drain_audio_output_drains_all_local_streams();
    rc |= test_playback_output_starts_at_once();
    rc |= test_reconfigure_drains_sync_output_before_policy_close();
    rc |= test_write_synthesized_voice_clamps_and_writes_left_mono();
    rc |= test_write_synthesized_voice_r_clamps_and_writes_right_mono();
    rc |= test_write_mono_voice_to_slot_wav_reads_left_buffer();
    rc |= test_write_synthesized_voice_ms_duplicates_left_into_stereo_wav();
    rc |= test_open_audio_in_device_rejects_null_arguments();
    rc |= test_open_audio_in_device_bin_symbol_file_resets_replay_state();
    rc |= test_open_audio_in_device_float_symbol_file_preserves_soft_metadata();
    rc |= test_open_audio_in_device_rejects_symbol_directory();
    rc |= test_async_output_policy_keeps_file_replays_synchronous();
    return rc;
}
