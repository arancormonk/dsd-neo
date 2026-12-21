// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <dsd-neo/core/audio.h>
#include <dsd-neo/core/audio_filters.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/state.h>
#include <errno.h>
#include <math.h>
#include <sndfile.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if !DSD_PLATFORM_WIN_NATIVE
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "dsd-neo/dsp/resampler.h"
#include "dsd-neo/platform/file_compat.h"
#include "dsd-neo/platform/platform.h"
#include "dsd-neo/platform/posix_compat.h"
#include "dsd-neo/platform/sockets.h"
#include "dsd-neo/runtime/log.h"
#include "dsd-neo/runtime/net_audio_input_hooks.h"
#include "sparse_file.h"
#include "test_support.h"

static tcp_input_ctx* g_expected_tcp_input_ctx = NULL;
static dsd_socket_t g_expected_tcp_sockfd = DSD_INVALID_SOCKET;
static int g_tcp_input_open_calls = 0;
static int g_tcp_input_close_calls = 0;
static int g_tcp_input_ctx_sentinel = 0;

static tcp_input_ctx*
test_tcp_input_open(dsd_socket_t sockfd, int samplerate) {
    if (sockfd == g_expected_tcp_sockfd && samplerate == 48000) {
        g_tcp_input_open_calls++;
    }
    return g_expected_tcp_input_ctx;
}

static void
test_tcp_input_close(tcp_input_ctx* ctx) {
    if (ctx == g_expected_tcp_input_ctx) {
        g_tcp_input_close_calls++;
    }
}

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
expect_float_eq(const char* label, float got, float want) {
    if (fabsf(got - want) > 1e-6f) {
        DSD_FPRINTF(stderr, "FAIL: %s (got %.6f want %.6f)\n", label, got, want);
        return 1;
    }
    return 0;
}

static dsd_state*
alloc_state(void) {
    return (dsd_state*)calloc(1, sizeof(dsd_state));
}

static dsd_opts*
alloc_opts(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    if (opts) {
        opts->tcp_sockfd = DSD_INVALID_SOCKET;
    }
    return opts;
}

static void
free_opts(dsd_opts* opts) {
    if (!opts) {
        return;
    }
    dsd_resampler_reset(&opts->input_resampler);
    free(opts);
}

/* Writes @p samples to @p path as headerless PCM. Returns 1, having removed the file, when that fails. */
static int
write_raw_pcm_file(const char* path, const short* samples, size_t sample_count) {
    FILE* fp = dsd_fopen_private(path, "wb");
    if (!fp) {
        DSD_FPRINTF(stderr, "FAIL: fopen write failed for %s\n", path);
        (void)remove(path);
        return 1;
    }

    size_t nwritten = fwrite(samples, sizeof(samples[0]), sample_count, fp);
    fclose(fp);
    if (nwritten != sample_count) {
        DSD_FPRINTF(stderr, "FAIL: fwrite failed for %s\n", path);
        (void)remove(path);
        return 1;
    }

    return 0;
}

static int
create_temp_raw_pcm_wav_suffix(const char* prefix, const short* samples, size_t sample_count, char* out_path,
                               size_t out_path_sz) {
    if (!prefix || !samples || sample_count == 0 || !out_path || out_path_sz == 0) {
        DSD_FPRINTF(stderr, "FAIL: invalid raw temp file request\n");
        return 1;
    }

    char base_path[DSD_TEST_PATH_MAX] = {0};
    int fd = dsd_test_mkstemp(base_path, sizeof base_path, prefix);
    if (fd < 0) {
        DSD_FPRINTF(stderr, "FAIL: dsd_test_mkstemp failed for %s\n", prefix);
        return 1;
    }
    (void)dsd_close(fd);
    (void)remove(base_path);

    if (DSD_SNPRINTF(out_path, out_path_sz, "%s.wav", base_path) >= (int)out_path_sz) {
        DSD_FPRINTF(stderr, "FAIL: temp raw wav path too long for %s\n", prefix);
        return 1;
    }

    return write_raw_pcm_file(out_path, samples, sample_count);
}

static int
create_temp_wav_family_file(const char* prefix, int sample_rate, int format, const short* samples, size_t sample_count,
                            const char* expected_magic, char* out_path, size_t out_path_sz) {
    if (!prefix || !samples || sample_count == 0 || !expected_magic || !out_path || out_path_sz == 0
        || sample_rate <= 0) {
        DSD_FPRINTF(stderr, "FAIL: invalid wav family temp file request\n");
        return 1;
    }

    char base_path[DSD_TEST_PATH_MAX] = {0};
    int fd = dsd_test_mkstemp(base_path, sizeof base_path, prefix);
    if (fd < 0) {
        DSD_FPRINTF(stderr, "FAIL: dsd_test_mkstemp failed for %s\n", prefix);
        return 1;
    }
    (void)dsd_close(fd);
    (void)remove(base_path);

    if (DSD_SNPRINTF(out_path, out_path_sz, "%s.wav", base_path) >= (int)out_path_sz) {
        DSD_FPRINTF(stderr, "FAIL: temp wav family path too long for %s\n", prefix);
        return 1;
    }

    SF_INFO info = {0};
    info.samplerate = sample_rate;
    info.channels = 1;
    info.format = format;

    SNDFILE* sf = sf_open(out_path, SFM_WRITE, &info);
    if (sf == NULL) {
        DSD_FPRINTF(stderr, "FAIL: sf_open write failed for %s: %s\n", out_path, sf_strerror(NULL));
        (void)remove(out_path);
        return 1;
    }

    if (sf_write_short(sf, samples, (sf_count_t)sample_count) != (sf_count_t)sample_count) {
        DSD_FPRINTF(stderr, "FAIL: sf_write_short failed for %s\n", out_path);
        sf_close(sf);
        (void)remove(out_path);
        return 1;
    }
    if (sf_close(sf) != 0) {
        DSD_FPRINTF(stderr, "FAIL: sf_close failed for %s\n", out_path);
        (void)remove(out_path);
        return 1;
    }

    FILE* fp = fopen(out_path, "rb");
    if (!fp) {
        DSD_FPRINTF(stderr, "FAIL: fopen read failed for %s\n", out_path);
        (void)remove(out_path);
        return 1;
    }

    unsigned char header[12] = {0};
    size_t nread = fread(header, 1, sizeof header, fp);
    fclose(fp);

    if (nread != sizeof header || memcmp(header, expected_magic, 4) != 0 || memcmp(header + 8, "WAVE", 4) != 0) {
        DSD_FPRINTF(stderr, "FAIL: unexpected wav family header for %s\n", out_path);
        (void)remove(out_path);
        return 1;
    }

    return 0;
}

static int
create_temp_stereo_wav_file(const char* prefix, const short* interleaved_samples, size_t sample_count, char* out_path,
                            size_t out_path_sz) {
    if (!prefix || !interleaved_samples || sample_count == 0 || !out_path || out_path_sz == 0) {
        DSD_FPRINTF(stderr, "FAIL: invalid stereo wav temp file request\n");
        return 1;
    }

    char base_path[DSD_TEST_PATH_MAX] = {0};
    int fd = dsd_test_mkstemp(base_path, sizeof base_path, prefix);
    if (fd < 0) {
        DSD_FPRINTF(stderr, "FAIL: dsd_test_mkstemp failed for %s\n", prefix);
        return 1;
    }
    (void)dsd_close(fd);
    (void)remove(base_path);

    if (DSD_SNPRINTF(out_path, out_path_sz, "%s.wav", base_path) >= (int)out_path_sz) {
        DSD_FPRINTF(stderr, "FAIL: temp stereo wav path too long for %s\n", prefix);
        return 1;
    }

    SF_INFO info = {0};
    info.samplerate = 48000;
    info.channels = 2;
    info.format = SF_FORMAT_WAV | SF_FORMAT_PCM_16;

    SNDFILE* sf = sf_open(out_path, SFM_WRITE, &info);
    if (sf == NULL) {
        DSD_FPRINTF(stderr, "FAIL: sf_open stereo write failed for %s: %s\n", out_path, sf_strerror(NULL));
        (void)remove(out_path);
        return 1;
    }

    if (sf_write_short(sf, interleaved_samples, (sf_count_t)sample_count) != (sf_count_t)sample_count) {
        DSD_FPRINTF(stderr, "FAIL: sf_write_short stereo failed for %s\n", out_path);
        sf_close(sf);
        (void)remove(out_path);
        return 1;
    }
    if (sf_close(sf) != 0) {
        DSD_FPRINTF(stderr, "FAIL: sf_close stereo failed for %s\n", out_path);
        (void)remove(out_path);
        return 1;
    }
    return 0;
}

static int
test_input_rate_rescale_for_72000(void) {
    dsd_opts* opts = alloc_opts();
    if (!opts) {
        DSD_FPRINTF(stderr, "FAIL: alloc opts\n");
        return 1;
    }
    opts->wav_decimator = 48000;
    opts->wav_sample_rate = 48000;

    dsd_state* state = alloc_state();
    if (!state) {
        DSD_FPRINTF(stderr, "FAIL: alloc state\n");
        free_opts(opts);
        return 1;
    }

    state->samplesPerSymbol = 10;
    state->symbolCenter = 4;
    state->jitter = 3;
    init_audio_filters(state, 48000);
    float old_coef = state->RCFilter.coef[0];

    dsd_audio_apply_input_sample_rate(opts, state, 48000, 72000);

    int rc = 0;
    rc |= expect_int_eq("72000 raw rate applied", opts->wav_sample_rate, 72000);
    rc |= expect_int_eq("72000 interpolator stays 1", opts->wav_interpolator, 1);
    rc |= expect_int_eq("72000 effective rate", dsd_opts_effective_input_rate(opts), 72000);
    rc |= expect_int_eq("72000 sps rescales", state->samplesPerSymbol, 15);
    rc |= expect_int_eq("72000 center rescales", state->symbolCenter, 6);
    rc |= expect_int_eq("72000 jitter reset", state->jitter, -1);
    rc |= expect_true("72000 filter coefficients rebuilt", fabsf(state->RCFilter.coef[0] - old_coef) > 1e-6f);

    free(state);
    free_opts(opts);
    return rc;
}

static int
test_input_rate_rescale_for_44100(void) {
    dsd_opts* opts = alloc_opts();
    if (!opts) {
        DSD_FPRINTF(stderr, "FAIL: alloc opts\n");
        return 1;
    }
    opts->wav_decimator = 48000;
    opts->wav_sample_rate = 48000;

    dsd_state* state = alloc_state();
    if (!state) {
        DSD_FPRINTF(stderr, "FAIL: alloc state\n");
        free_opts(opts);
        return 1;
    }

    state->samplesPerSymbol = 10;
    state->symbolCenter = 4;
    state->jitter = 7;
    init_audio_filters(state, 48000);
    float old_coef = state->RCFilter.coef[0];

    dsd_audio_apply_input_sample_rate(opts, state, 48000, 44100);

    int rc = 0;
    rc |= expect_int_eq("44100 raw rate applied", opts->wav_sample_rate, 44100);
    rc |= expect_int_eq("44100 interpolator stays 1", opts->wav_interpolator, 1);
    rc |= expect_int_eq("44100 effective rate", dsd_opts_effective_input_rate(opts), 44100);
    rc |= expect_int_eq("44100 sps rescales", state->samplesPerSymbol, 9);
    rc |= expect_int_eq("44100 center rescales", state->symbolCenter, 4);
    rc |= expect_int_eq("44100 jitter reset", state->jitter, -1);
    rc |= expect_true("44100 filter coefficients rebuilt", fabsf(state->RCFilter.coef[0] - old_coef) > 1e-6f);

    free(state);
    free_opts(opts);
    return rc;
}

static int
test_input_rate_rejects_unsupported_staged_upsample_factor(void) {
    dsd_opts* opts = alloc_opts();
    if (!opts) {
        DSD_FPRINTF(stderr, "FAIL: alloc opts\n");
        return 1;
    }
    opts->wav_decimator = 48000;
    opts->wav_sample_rate = 48000;
    opts->input_upsample_prev = 123.0f;
    opts->input_upsample_len = 3;
    opts->input_upsample_pos = 1;
    opts->input_upsample_prev_valid = 1;
    for (size_t i = 0; i < sizeof(opts->input_upsample_buf) / sizeof(opts->input_upsample_buf[0]); i++) {
        opts->input_upsample_buf[i] = (float)i;
    }

    dsd_state* state = alloc_state();
    if (!state) {
        DSD_FPRINTF(stderr, "FAIL: alloc state\n");
        free_opts(opts);
        return 1;
    }

    state->samplesPerSymbol = 10;
    state->symbolCenter = 4;
    init_audio_filters(state, 48000);

    dsd_audio_apply_input_sample_rate(opts, state, 48000, 6000);

    int rc = 0;
    rc |= expect_int_eq("6000 raw rate applied", opts->wav_sample_rate, 6000);
    rc |= expect_int_eq("6000 unsupported staged factor falls back to 1", dsd_opts_input_upsample_factor(opts), 1);
    rc |= expect_int_eq("6000 effective rate stays raw", dsd_opts_effective_input_rate(opts), 6000);
    rc |= expect_int_eq("6000 sps rescales to low-rate clamp", state->samplesPerSymbol, 2);
    rc |= expect_int_eq("6000 center rescales to low-rate clamp", state->symbolCenter, 0);
    rc |= expect_int_eq("6000 clears staged upsample length", opts->input_upsample_len, 0);
    rc |= expect_int_eq("6000 clears staged upsample position", opts->input_upsample_pos, 0);
    rc |= expect_int_eq("6000 clears staged upsample validity", opts->input_upsample_prev_valid, 0);
    rc |= expect_float_eq("6000 clears staged upsample previous sample", opts->input_upsample_prev, 0.0f);

    free(state);
    free_opts(opts);
    return rc;
}

static int
test_input_rate_preserves_48k_effective_timing_for_24000(void) {
    dsd_opts* opts = alloc_opts();
    if (!opts) {
        DSD_FPRINTF(stderr, "FAIL: alloc opts\n");
        return 1;
    }
    opts->wav_decimator = 48000;
    opts->wav_sample_rate = 48000;
    if (!dsd_resampler_design(&opts->input_resampler, 6, 1)) {
        DSD_FPRINTF(stderr, "FAIL: input resampler design\n");
        free_opts(opts);
        return 1;
    }
    opts->input_upsample_prev = 123.0f;
    opts->input_upsample_len = 3;
    opts->input_upsample_pos = 1;
    opts->input_upsample_prev_valid = 1;
    for (size_t i = 0; i < sizeof(opts->input_upsample_buf) / sizeof(opts->input_upsample_buf[0]); i++) {
        opts->input_upsample_buf[i] = (float)i;
    }

    dsd_state* state = alloc_state();
    if (!state) {
        DSD_FPRINTF(stderr, "FAIL: alloc state\n");
        free_opts(opts);
        return 1;
    }

    state->samplesPerSymbol = 10;
    state->symbolCenter = 4;
    init_audio_filters(state, 48000);

    dsd_audio_apply_input_sample_rate(opts, state, 48000, 24000);

    int rc = 0;
    rc |= expect_int_eq("24000 raw rate applied", opts->wav_sample_rate, 24000);
    rc |= expect_int_eq("24000 effective rate stays 48000 via staged upsample", dsd_opts_effective_input_rate(opts),
                        48000);
    rc |= expect_int_eq("24000 keeps 48k sps", state->samplesPerSymbol, 10);
    rc |= expect_int_eq("24000 keeps 48k center", state->symbolCenter, 4);
    rc |= expect_int_eq("24000 clears staged upsample length", opts->input_upsample_len, 0);
    rc |= expect_int_eq("24000 clears staged upsample position", opts->input_upsample_pos, 0);
    rc |= expect_int_eq("24000 clears staged upsample validity", opts->input_upsample_prev_valid, 0);
    rc |= expect_float_eq("24000 clears staged upsample previous sample", opts->input_upsample_prev, 0.0f);
    rc |= expect_int_eq("24000 resets compiled input resampler", opts->input_resampler.enabled, 0);
    rc |= expect_int_eq("24000 clears compiled input resampler L", opts->input_resampler.L, 1);
    rc |= expect_int_eq("24000 clears compiled input resampler M", opts->input_resampler.M, 1);
    rc |= expect_true("24000 frees compiled input resampler taps", opts->input_resampler.taps == NULL);
    rc |= expect_true("24000 frees compiled input resampler hist", opts->input_resampler.hist == NULL);

    free(state);
    free_opts(opts);
    return rc;
}

static int
test_source_effective_input_rate_classifier(void) {
    dsd_opts* opts = alloc_opts();
    if (!opts) {
        DSD_FPRINTF(stderr, "FAIL: alloc opts\n");
        return 1;
    }
    opts->wav_sample_rate = 72000;

    int rc = 0;

    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "pulse");
    rc |= expect_int_eq("pulse ignores stale file sample rate", dsd_opts_source_uses_effective_input_rate(opts), 0);

    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "/tmp/input.wav");
    rc |= expect_int_eq("file input uses effective sample rate", dsd_opts_source_uses_effective_input_rate(opts), 1);

    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "rtl_capture.wav");
    rc |= expect_int_eq("rtl-prefixed filename still uses effective sample rate",
                        dsd_opts_source_uses_effective_input_rate(opts), 1);

    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "pulse_96000.wav");
    rc |= expect_int_eq("pulse-prefixed filename still uses effective sample rate",
                        dsd_opts_source_uses_effective_input_rate(opts), 1);

    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "soapy.raw");
    rc |= expect_int_eq("soapy-prefixed filename still uses effective sample rate",
                        dsd_opts_source_uses_effective_input_rate(opts), 1);

    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "udp:127.0.0.1:7355");
    rc |= expect_int_eq("udp input uses effective sample rate", dsd_opts_source_uses_effective_input_rate(opts), 1);

    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "rtl:0:100000000");
    rc |= expect_int_eq("rtl input bypasses effective sample rate", dsd_opts_source_uses_effective_input_rate(opts), 0);

    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "rtltcp:127.0.0.1:1234");
    rc |= expect_int_eq("rtltcp input bypasses effective sample rate", dsd_opts_source_uses_effective_input_rate(opts),
                        0);

    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "soapy:driver=airspy");
    rc |=
        expect_int_eq("soapy input bypasses effective sample rate", dsd_opts_source_uses_effective_input_rate(opts), 0);

    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "iqreplay:/tmp/capture.iq.json");
    rc |= expect_int_eq("iqreplay input bypasses effective sample rate",
                        dsd_opts_source_uses_effective_input_rate(opts), 0);

    opts->audio_in_dev[0] = '\0';
    opts->audio_in_type = AUDIO_IN_PULSE;
    rc |= expect_int_eq("pulse type fallback bypasses effective sample rate",
                        dsd_opts_source_uses_effective_input_rate(opts), 0);

    free_opts(opts);
    return rc;
}

static int
test_current_input_timing_rate_prefers_active_backend(void) {
    dsd_opts* opts = alloc_opts();
    if (!opts) {
        DSD_FPRINTF(stderr, "FAIL: alloc opts\n");
        return 1;
    }

    int rc = 0;

    opts->wav_sample_rate = 72000;
    opts->audio_in_type = AUDIO_IN_PULSE;
    opts->pulse_digi_rate_in = 48000;
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "/tmp/requested.wav");
    rc |= expect_int_eq("mixed pulse/file state keeps live pulse timing", dsd_opts_current_input_timing_rate(opts),
                        48000);

    opts->wav_sample_rate = 24000;
    opts->audio_in_type = AUDIO_IN_TCP;
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "tcp:127.0.0.1:7355");
    rc |= expect_int_eq("tcp timing uses staged 48k effective rate", dsd_opts_current_input_timing_rate(opts), 48000);

    /* A symbol capture that runs, paced and shown at the configured rate, while a config apply has named Pulse as the
       input to come (issue #1027): the capture's rate, not Pulse's. */
    opts->wav_sample_rate = 96000;
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "pulse");
    opts->audio_in_type = AUDIO_IN_SYMBOL_BIN;
    rc |= expect_int_eq("a running .bin capture keeps its rate", dsd_opts_current_input_timing_rate(opts), 96000);
    opts->audio_in_type = AUDIO_IN_SYMBOL_FLT;
    rc |= expect_int_eq("a running float capture keeps its rate", dsd_opts_current_input_timing_rate(opts), 96000);

    opts->wav_sample_rate = 24000;
    opts->audio_in_type = AUDIO_IN_NULL;
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "iqreplay:/tmp/capture.iq.json");
    rc |= expect_int_eq("iqreplay timing bypasses wav sample rate", dsd_opts_current_input_timing_rate(opts), 0);

    free_opts(opts);
    return rc;
}

/* openAudioInDevice() takes whatever follows the last '.' anywhere in the path as the extension, and the temp
 * directory's path can hold a dot ("./" when no temp directory is set). So the file is opened by a bare, dot-free
 * name from inside a temp working directory, which keeps the input on the extensionless branch. */
static int
test_open_audio_in_device_extensionless_raw_uses_headless_rate(void) {
    const short samples[] = {101, -202, 303, -404};
    const char* path = "dsdneo_headless_raw";
    dsd_test_temp_cwd cwd;
    if (dsd_test_temp_cwd_enter(&cwd, "dsdneo_headless_raw") != 0) {
        DSD_FPRINTF(stderr, "FAIL: temp working directory setup failed: %s\n", strerror(errno));
        return 1;
    }
    if (write_raw_pcm_file(path, samples, sizeof samples / sizeof samples[0]) != 0) {
        (void)dsd_test_temp_cwd_leave(&cwd);
        return 1;
    }

    dsd_opts* opts = alloc_opts();
    if (!opts) {
        DSD_FPRINTF(stderr, "FAIL: alloc opts\n");
        (void)remove(path);
        (void)dsd_test_temp_cwd_leave(&cwd);
        return 1;
    }
    dsd_state* state = alloc_state();
    if (!state) {
        DSD_FPRINTF(stderr, "FAIL: alloc state\n");
        free_opts(opts);
        (void)remove(path);
        (void)dsd_test_temp_cwd_leave(&cwd);
        return 1;
    }

    opts->wav_sample_rate = 24000;
    opts->audio_in_type = AUDIO_IN_PULSE;
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", path);
    state->use_throttle = 1;
    state->symbol_replay_next_deadline_ns = 12345;

    int rc = expect_int_eq("extensionless raw input opens", openAudioInDevice(opts, state), 0);
    rc |= expect_int_eq("extensionless raw input type", opts->audio_in_type, AUDIO_IN_WAV);
    rc |= expect_true("extensionless raw input file opened", opts->audio_in_file != NULL);
    rc |= expect_true("extensionless raw input info allocated", opts->audio_in_file_info != NULL);
    if (opts->audio_in_file_info) {
        rc |= expect_int_eq("extensionless raw sample rate", opts->audio_in_file_info->samplerate, 24000);
        rc |= expect_int_eq("extensionless raw channel count", opts->audio_in_file_info->channels, 1);
        rc |= expect_int_eq("extensionless raw format", opts->audio_in_file_info->format,
                            SF_FORMAT_RAW | SF_FORMAT_PCM_16 | SF_ENDIAN_LITTLE);
    }
    short sample = 0;
    sf_count_t nread = opts->audio_in_file ? sf_read_short(opts->audio_in_file, &sample, 1) : 0;
    rc |= expect_int_eq("extensionless raw reads first sample", (int)nread, 1);
    rc |= expect_int_eq("extensionless raw preserves sample", sample, samples[0]);
    rc |= expect_int_eq("extensionless raw clears throttle", state->use_throttle, 0);
    rc |= expect_true("extensionless raw clears replay deadline", state->symbol_replay_next_deadline_ns == 0);

    closeAudioInDevice(opts);
    rc |= expect_true("device close releases extensionless raw file", opts->audio_in_file == NULL);
    rc |= expect_true("device close releases extensionless raw metadata", opts->audio_in_file_info == NULL);
    closeAudioInDevice(opts);
    free(state);
    free_opts(opts);
    rc |= expect_int_eq("extensionless raw file removed", remove(path), 0);
    if (dsd_test_temp_cwd_leave(&cwd) != 0) {
        DSD_FPRINTF(stderr, "FAIL: could not leave or remove temp working directory %s: %s\n", cwd.dir,
                    strerror(errno));
        rc |= 1;
    }
    return rc;
}

static int
test_tcp_input_open_and_close_socket_ownership(void) {
    if (dsd_socket_init() != 0) {
        DSD_FPRINTF(stderr, "FAIL: socket init\n");
        return 1;
    }

    dsd_socket_t sockfd = dsd_socket_create(AF_INET, SOCK_STREAM, 0);
    if (sockfd == DSD_INVALID_SOCKET) {
        DSD_FPRINTF(stderr, "FAIL: TCP socket create\n");
        dsd_socket_cleanup();
        return 1;
    }

    dsd_opts* opts = alloc_opts();
    if (!opts) {
        DSD_FPRINTF(stderr, "FAIL: alloc opts\n");
        dsd_socket_close(sockfd);
        dsd_socket_cleanup();
        return 1;
    }
    dsd_state* state = alloc_state();
    if (!state) {
        DSD_FPRINTF(stderr, "FAIL: alloc state\n");
        free_opts(opts);
        dsd_socket_close(sockfd);
        dsd_socket_cleanup();
        return 1;
    }

    g_expected_tcp_input_ctx = (tcp_input_ctx*)&g_tcp_input_ctx_sentinel;
    g_expected_tcp_sockfd = sockfd;
    g_tcp_input_open_calls = 0;
    g_tcp_input_close_calls = 0;
    dsd_net_audio_input_hooks_set(
        &(dsd_net_audio_input_hooks){.tcp_open = test_tcp_input_open, .tcp_close = test_tcp_input_close});

    opts->audio_in_type = AUDIO_IN_TCP;
    opts->tcp_sockfd = sockfd;
    opts->wav_sample_rate = 48000;
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "tcp:127.0.0.1:7355");

    int rc = expect_int_eq("TCP input opens with staged socket", openAudioInDevice(opts, state), 0);
    rc |= expect_int_eq("TCP input wrapper receives staged socket", g_tcp_input_open_calls, 1);
    rc |= expect_true("TCP input open preserves socket ownership", opts->tcp_sockfd == sockfd);
    rc |= expect_true("TCP input socket remains open", dsd_socket_set_recv_timeout(sockfd, 1) == 0);
    rc |= expect_true("TCP input open stores wrapper context", opts->tcp_in_ctx == g_expected_tcp_input_ctx);

    closeAudioInDevice(opts);
    rc |= expect_int_eq("device close releases TCP input context once", g_tcp_input_close_calls, 1);
    rc |= expect_true("device close clears TCP input context", opts->tcp_in_ctx == NULL);
    rc |= expect_true("device close invalidates TCP socket", opts->tcp_sockfd == DSD_INVALID_SOCKET);
    rc |= expect_true("device close closes TCP socket descriptor", dsd_socket_close(sockfd) != 0);

    closeAudioInDevice(opts);
    rc |= expect_int_eq("repeated device close does not re-close TCP input context", g_tcp_input_close_calls, 1);

    dsd_net_audio_input_hooks_set(NULL);
    g_expected_tcp_input_ctx = NULL;
    g_expected_tcp_sockfd = DSD_INVALID_SOCKET;
    free(state);
    free_opts(opts);
    dsd_socket_cleanup();
    return rc;
}

static int
test_headerless_wav_suffix_falls_back_to_raw_pcm(void) {
    const short samples[] = {1234, -2345, 3456, -4567};
    char path[DSD_TEST_PATH_MAX] = {0};
    if (create_temp_raw_pcm_wav_suffix("dsdneo_raw_pcm_suffix", samples, sizeof samples / sizeof samples[0], path,
                                       sizeof path)
        != 0) {
        return 1;
    }

    SNDFILE* file = NULL;
    SF_INFO* info = NULL;
    int active_sample_rate = 0;
    int opened_as_container = 1;
    int rc = dsd_audio_open_mono_file_input(path, 24000, &file, &info, &active_sample_rate, &opened_as_container);
    if (rc != 0) {
        DSD_FPRINTF(stderr, "FAIL: dsd_audio_open_mono_file_input failed for %s: %s\n", path, sf_strerror(NULL));
        (void)remove(path);
        return 1;
    }

    short sample = 0;
    sf_count_t nread = sf_read_short(file, &sample, 1);

    rc = 0;
    rc |= expect_int_eq("headerless wav suffix uses configured raw sample rate", active_sample_rate, 24000);
    rc |= expect_int_eq("headerless wav suffix does not open as container", opened_as_container, 0);
    rc |= expect_int_eq("headerless wav suffix keeps mono raw channels", info->channels, 1);
    rc |= expect_int_eq("headerless wav suffix reads first raw sample", (int)nread, 1);
    rc |= expect_int_eq("headerless wav suffix preserves sample data", sample, samples[0]);

    sf_close(file);
    free(info);
    (void)remove(path);
    return rc;
}

static int
test_rifx_wav_suffix_uses_container_metadata(void) {
    const short samples[] = {0x1234, -0x1234, 0x0456, -0x0456};
    char path[DSD_TEST_PATH_MAX] = {0};
    if (create_temp_wav_family_file("dsdneo_rifx_suffix", 44100, SF_FORMAT_WAV | SF_FORMAT_PCM_16 | SF_ENDIAN_BIG,
                                    samples, sizeof samples / sizeof samples[0], "RIFX", path, sizeof path)
        != 0) {
        return 1;
    }

    SNDFILE* file = NULL;
    SF_INFO* info = NULL;
    int active_sample_rate = 0;
    int opened_as_container = 0;
    int rc = dsd_audio_open_mono_file_input(path, 24000, &file, &info, &active_sample_rate, &opened_as_container);
    if (rc != 0) {
        DSD_FPRINTF(stderr, "FAIL: dsd_audio_open_mono_file_input failed for %s: %s\n", path, sf_strerror(NULL));
        (void)remove(path);
        return 1;
    }

    short sample = 0;
    sf_count_t nread = sf_read_short(file, &sample, 1);

    rc = 0;
    rc |= expect_int_eq("RIFX wav suffix uses header sample rate", active_sample_rate, 44100);
    rc |= expect_int_eq("RIFX wav suffix opens as container", opened_as_container, 1);
    rc |= expect_int_eq("RIFX wav suffix preserves mono channels", info->channels, 1);
    rc |= expect_int_eq("RIFX wav suffix reads first sample", (int)nread, 1);
    rc |= expect_int_eq("RIFX wav suffix decodes big-endian sample correctly", sample, samples[0]);

    sf_close(file);
    free(info);
    (void)remove(path);
    return rc;
}

static int
test_rf64_wav_suffix_uses_container_metadata(void) {
    const short samples[] = {0x1234, -0x1234, 0x0456, -0x0456};
    char path[DSD_TEST_PATH_MAX] = {0};
    if (create_temp_wav_family_file("dsdneo_rf64_suffix", 32000, SF_FORMAT_RF64 | SF_FORMAT_PCM_16, samples,
                                    sizeof samples / sizeof samples[0], "RF64", path, sizeof path)
        != 0) {
        return 1;
    }

    SNDFILE* file = NULL;
    SF_INFO* info = NULL;
    int active_sample_rate = 0;
    int opened_as_container = 0;
    int rc = dsd_audio_open_mono_file_input(path, 24000, &file, &info, &active_sample_rate, &opened_as_container);
    if (rc != 0) {
        DSD_FPRINTF(stderr, "FAIL: dsd_audio_open_mono_file_input failed for %s: %s\n", path, sf_strerror(NULL));
        (void)remove(path);
        return 1;
    }

    short sample = 0;
    sf_count_t nread = sf_read_short(file, &sample, 1);

    rc = 0;
    rc |= expect_int_eq("RF64 wav suffix uses header sample rate", active_sample_rate, 32000);
    rc |= expect_int_eq("RF64 wav suffix opens as container", opened_as_container, 1);
    rc |= expect_int_eq("RF64 wav suffix preserves mono channels", info->channels, 1);
    rc |= expect_int_eq("RF64 wav suffix reads first sample", (int)nread, 1);
    rc |= expect_int_eq("RF64 wav suffix decodes first sample from audio data", sample, samples[0]);

    sf_close(file);
    free(info);
    (void)remove(path);
    return rc;
}

static int
test_mono_file_input_rejects_invalid_arguments(void) {
    SNDFILE* file = (SNDFILE*)0x1;
    SF_INFO* info = (SF_INFO*)0x1;
    int active_sample_rate = -1;
    int opened_as_container = -1;

    int rc = 0;
    rc |= expect_int_eq(
        "mono file input rejects null path",
        dsd_audio_open_mono_file_input(NULL, 24000, &file, &info, &active_sample_rate, &opened_as_container), -1);
    rc |= expect_int_eq("null path leaves file untouched", file == (SNDFILE*)0x1, 1);
    rc |= expect_int_eq("null path leaves info untouched", info == (SF_INFO*)0x1, 1);
    rc |= expect_int_eq(
        "mono file input rejects empty path",
        dsd_audio_open_mono_file_input("", 24000, &file, &info, &active_sample_rate, &opened_as_container), -1);
    rc |= expect_int_eq("mono file input rejects null file output",
                        dsd_audio_open_mono_file_input("/tmp/no-such-file.raw", 24000, NULL, &info, &active_sample_rate,
                                                       &opened_as_container),
                        -1);
    rc |= expect_int_eq("mono file input rejects null info output",
                        dsd_audio_open_mono_file_input("/tmp/no-such-file.raw", 24000, &file, NULL, &active_sample_rate,
                                                       &opened_as_container),
                        -1);
    return rc;
}

static int
test_headerless_raw_input_defaults_nonpositive_rate_to_48000(void) {
    const short samples[] = {42, -42};
    char path[DSD_TEST_PATH_MAX] = {0};
    if (create_temp_raw_pcm_wav_suffix("dsdneo_raw_default_rate", samples, sizeof samples / sizeof samples[0], path,
                                       sizeof path)
        != 0) {
        return 1;
    }

    SNDFILE* file = NULL;
    SF_INFO* info = NULL;
    int active_sample_rate = 0;
    int opened_as_container = 1;
    int rc = dsd_audio_open_mono_file_input(path, 0, &file, &info, &active_sample_rate, &opened_as_container);
    if (rc != 0) {
        DSD_FPRINTF(stderr, "FAIL: dsd_audio_open_mono_file_input default-rate failed for %s: %s\n", path,
                    sf_strerror(NULL));
        (void)remove(path);
        return 1;
    }

    rc = 0;
    rc |= expect_int_eq("default raw input active sample rate", active_sample_rate, 48000);
    rc |= expect_int_eq("default raw input info sample rate", info->samplerate, 48000);
    rc |= expect_int_eq("default raw input not container", opened_as_container, 0);

    sf_close(file);
    free(info);
    (void)remove(path);
    return rc;
}

static int
test_stereo_wav_container_rejected_by_mono_input_open(void) {
    const short samples[] = {100, -100, 200, -200};
    char path[DSD_TEST_PATH_MAX] = {0};
    if (create_temp_stereo_wav_file("dsdneo_stereo_reject", samples, sizeof samples / sizeof samples[0], path,
                                    sizeof path)
        != 0) {
        return 1;
    }

    SNDFILE* file = (SNDFILE*)0x1;
    SF_INFO* info = (SF_INFO*)0x1;
    int active_sample_rate = 123;
    int opened_as_container = 123;
    int rc = dsd_audio_open_mono_file_input(path, 24000, &file, &info, &active_sample_rate, &opened_as_container);

    int expect_rc = 0;
    expect_rc |= expect_int_eq("stereo wav rejected", rc, -1);
    expect_rc |= expect_true("stereo reject clears file output", file == NULL);
    expect_rc |= expect_true("stereo reject frees info output", info == NULL);
    expect_rc |= expect_int_eq("stereo reject keeps default sample rate", active_sample_rate, 24000);
    expect_rc |= expect_int_eq("stereo reject keeps opened-as-container false", opened_as_container, 0);
    /* Close a file a regression opens anyway, so that it can still be removed: the native Windows CRT cannot remove
     * an open file. */
    if (rc == 0) {
        if (file != NULL) {
            sf_close(file);
        }
        free(info);
    }
    expect_rc |= expect_int_eq("stereo reject temp file removed", remove(path), 0);
    return expect_rc;
}

/* The error records logged since the last reset, each as written (issue #947: one record a line of a refusal). */
static char g_error_lines[4][4200];
static int g_error_count;

static void
note_error_line(dsd_neo_log_level_t level, const char* text, void* ctx) {
    (void)ctx;
    if (level == LOG_LEVEL_ERROR && text && g_error_count < 4) {
        DSD_SNPRINTF(g_error_lines[g_error_count], sizeof g_error_lines[0], "%s", text);
        g_error_count++;
    }
}

/* Samples of the test WAVs: a ramp, the same for every file, so a container open can be checked by what it reads. */
static short
test_wav_sample(size_t i) {
    return (short)((short)((i * 977U) % 20000U) - 10000);
}

/* Write @p len bytes to a new file at @p path, created private (dsd_fopen_private()). 0, or 1 on failure. */
static int
write_private_bytes(const char* path, const void* bytes, size_t len) {
    FILE* out = dsd_fopen_private(path, "wb");
    const int ok = out != NULL && fwrite(bytes, 1, len, out) == len;
    if (out) {
        fclose(out);
    }
    return ok ? 0 : 1;
}

/* An in-memory file libsndfile writes a fixture into (sf_open_virtual()), whose bytes then go to the file through a
   FILE* the test owns: no descriptor is handed to libsndfile (on Windows its Win32 backend would not release the CRT
   one), and no path length limit of its own applies (the deep-path cases). */
typedef struct {
    unsigned char bytes[64U * 1024U];
    sf_count_t len;
    sf_count_t pos;
} test_wav_buffer;

static sf_count_t
test_wav_buffer_len(void* user) {
    return ((const test_wav_buffer*)user)->len;
}

static sf_count_t
test_wav_buffer_seek(sf_count_t offset, int whence, void* user) {
    test_wav_buffer* b = (test_wav_buffer*)user;
    const sf_count_t base = whence == SEEK_CUR ? b->pos : (whence == SEEK_END ? b->len : 0);
    const sf_count_t to = base + offset;
    if (to < 0 || to > (sf_count_t)sizeof b->bytes) {
        return -1;
    }
    b->pos = to;
    return to;
}

static sf_count_t
test_wav_buffer_read(void* ptr, sf_count_t count, void* user) {
    test_wav_buffer* b = (test_wav_buffer*)user;
    const sf_count_t n = (b->len - b->pos < count) ? b->len - b->pos : count;
    if (n <= 0) {
        return 0;
    }
    DSD_MEMCPY(ptr, b->bytes + b->pos, (size_t)n);
    b->pos += n;
    return n;
}

static sf_count_t
test_wav_buffer_write(const void* ptr, sf_count_t count, void* user) {
    test_wav_buffer* b = (test_wav_buffer*)user;
    if (count < 0 || b->pos + count > (sf_count_t)sizeof b->bytes) {
        return 0;
    }
    DSD_MEMCPY(b->bytes + b->pos, ptr, (size_t)count);
    b->pos += count;
    if (b->pos > b->len) {
        b->len = b->pos;
    }
    return count;
}

static sf_count_t
test_wav_buffer_tell(void* user) {
    return ((const test_wav_buffer*)user)->pos;
}

/* A WAV of @p channels channels at @p rate_hz in @p format (SF_FORMAT_*), 4800 frames, written by libsndfile into
   memory and then into a file created private; with @p bw64, an RF64 one whose first four bytes then say BW64 (laid
   out as RF64, ITU-R BS.2088). 0, or 1 on failure. */
static int
write_test_wav(const char* path, int channels, int rate_hz, int format, int bw64) {
    SF_INFO info;
    DSD_MEMSET(&info, 0, sizeof info);
    info.samplerate = rate_hz;
    info.channels = channels;
    info.format = format;
    static test_wav_buffer buffer;
    DSD_MEMSET(&buffer, 0, sizeof buffer);
    SF_VIRTUAL_IO io = {test_wav_buffer_len, test_wav_buffer_seek, test_wav_buffer_read, test_wav_buffer_write,
                        test_wav_buffer_tell};
    SNDFILE* f = sf_open_virtual(&io, SFM_WRITE, &info, &buffer);
    if (!f) {
        DSD_FPRINTF(stderr, "FAIL: cannot write %s: %s\n", path, sf_strerror(NULL));
        return 1;
    }
    static short frames[4800 * 3];
    for (size_t i = 0; i < sizeof frames / sizeof frames[0]; i++) {
        frames[i] = test_wav_sample(i);
    }
    const sf_count_t wrote = sf_writef_short(f, frames, 4800);
    if (sf_close(f) != 0 || wrote != 4800 || buffer.len < 4) {
        DSD_FPRINTF(stderr, "FAIL: short write to %s\n", path);
        return 1;
    }
    if (bw64) {
        DSD_MEMCPY(buffer.bytes, "BW64", 4);
    }
    return write_private_bytes(path, buffer.bytes, (size_t)buffer.len);
}

static void
put_u16(unsigned char* p, unsigned v, int big) {
    p[big ? 1 : 0] = (unsigned char)(v & 0xFFU);
    p[big ? 0 : 1] = (unsigned char)((v >> 8) & 0xFFU);
}

static void
put_u32(unsigned char* p, uint32_t v, int big) {
    for (int i = 0; i < 4; i++) {
        p[big ? 3 - i : i] = (unsigned char)((v >> (8 * i)) & 0xFFU);
    }
}

/* A RIFF (or with @p big, RIFX) WAV of 2 channels whose fmt chunk names format tag 0x1234, which libsndfile does not
   read, after a 'junk' chunk, with 64 bytes of data. */
static int
write_unknown_encoding_wav(const char* path, int big) {
    unsigned char b[12 + 8 + 6 + 8 + 16 + 8 + 64];
    DSD_MEMSET(b, 0, sizeof b);
    DSD_MEMCPY(b, big ? "RIFX" : "RIFF", 4);
    put_u32(b + 4, (uint32_t)(sizeof b - 8U), big);
    DSD_MEMCPY(b + 8, "WAVEjunk", 8);
    put_u32(b + 16, 6U, big);
    DSD_MEMCPY(b + 26, "fmt ", 4);
    put_u32(b + 30, 16U, big);
    put_u16(b + 34, 0x1234U, big);
    put_u16(b + 36, 2U, big);
    put_u32(b + 38, 48000U, big);
    put_u32(b + 42, 48000U * 4U, big);
    put_u16(b + 46, 4U, big);
    put_u16(b + 48, 16U, big);
    DSD_MEMCPY(b + 50, "data", 4);
    put_u32(b + 54, 64U, big);
    return write_private_bytes(path, b, sizeof b);
}

/* A BW64 WAV (which this libsndfile does not read) of 2 channels whose fmt chunk comes after @p junk_chunks small junk
   chunks, then after one junk chunk of @p big_junk bytes (0: none; the bytes are a hole in a sparse file), with no ds64
   chunk, so the I/Q replay refuses it too. 0, 1 on failure, or 2 when the file system cannot hold the sparse file
   (nothing is left behind). */
static int
write_chunky_bw64(const char* path, unsigned junk_chunks, uint64_t big_junk) {
    FILE* out = dsd_fopen_private(path, "wb");
    if (!out) {
        return 1;
    }
    unsigned char head[12];
    DSD_MEMCPY(head, "BW64", 4);
    put_u32(head + 4, 0xFFFFFFFFU, 0);
    DSD_MEMCPY(head + 8, "WAVE", 4);
    int ok = fwrite(head, 1, sizeof head, out) == sizeof head;
    for (unsigned i = 0; ok && i < junk_chunks; i++) {
        unsigned char junk[10] = {'j', 'u', 'n', 'k', 2, 0, 0, 0, 0, 0};
        ok = fwrite(junk, 1, sizeof junk, out) == sizeof junk;
    }
    unsigned char fmt[8 + 16 + 8 + 8];
    if (ok && big_junk > 0U) {
        unsigned char junk[8] = {'j', 'u', 'n', 'k'};
        put_u32(junk + 4, (uint32_t)big_junk, 0);
        ok = fwrite(junk, 1, sizeof junk, out) == sizeof junk && fflush(out) == 0;
        /* The junk body is a hole: the file is grown sparse first (dsd_test_grow_sparse()), and where it cannot be the
           fixture is not made. */
        const int64_t body = 12 + (int64_t)junk_chunks * 10 + 8;
        const int grown =
            ok ? dsd_test_grow_sparse(dsd_fileno(out), body + (int64_t)big_junk + (int64_t)sizeof fmt) : 0;
        if (grown != 0) {
            /* A file system that cannot hold the sparse file skips; any other failure to make it fails. */
            const int grow_errno = errno;
            DSD_FPRINTF(stderr, "%s: cannot make a sparse file of %llu bytes here: %s\n",
                        grown == DSD_TEST_SPARSE_SKIP ? "SKIP" : "FAIL",
                        (unsigned long long)(body + (int64_t)big_junk + (int64_t)sizeof fmt), strerror(grow_errno));
            (void)fclose(out);
            (void)remove(path);
            return grown == DSD_TEST_SPARSE_SKIP ? 2 : 1;
        }
        ok = ok && dsd_fseek64(out, body + (int64_t)big_junk, SEEK_SET) == 0;
    }
    DSD_MEMSET(fmt, 0, sizeof fmt);
    DSD_MEMCPY(fmt, "fmt ", 4);
    put_u32(fmt + 4, 16U, 0);
    put_u16(fmt + 8, 1U, 0);
    put_u16(fmt + 10, 2U, 0);
    put_u32(fmt + 12, 48000U, 0);
    put_u32(fmt + 16, 48000U * 4U, 0);
    put_u16(fmt + 20, 4U, 0);
    put_u16(fmt + 22, 16U, 0);
    DSD_MEMCPY(fmt + 24, "data", 4);
    put_u32(fmt + 28, 8U, 0);
    ok = ok && fwrite(fmt, 1, sizeof fmt, out) == sizeof fmt;
    return (fclose(out) == 0 && ok) ? 0 : 1;
}

static void
put_u64le(unsigned char* p, uint64_t v) {
    for (int i = 0; i < 8; i++) {
        p[i] = (unsigned char)((v >> (8 * i)) & 0xFFU);
    }
}

/* A two-channel 48 kHz 16-bit BW64 WAV, as the replay reads it (a ds64 chunk first), whose 5-byte junk chunk before
   the fmt chunk has no pad byte after it: a writer that left the pad out. 0, or 1 on failure. */
static int
write_unpadded_bw64(const char* path) {
    unsigned char b[12 + 36 + 13 + 24 + 8 + 64];
    DSD_MEMSET(b, 0, sizeof b);
    DSD_MEMCPY(b, "BW64", 4);
    put_u32(b + 4, 0xFFFFFFFFU, 0);
    DSD_MEMCPY(b + 8, "WAVEds64", 8);
    put_u32(b + 16, 28U, 0);
    put_u64le(b + 20, (uint64_t)(sizeof b - 8U));
    put_u64le(b + 28, 64U);
    put_u64le(b + 36, 16U);
    DSD_MEMCPY(b + 48, "junk", 4);
    put_u32(b + 52, 5U, 0);
    DSD_MEMCPY(b + 61, "fmt ", 4);
    put_u32(b + 65, 16U, 0);
    put_u16(b + 69, 1U, 0);
    put_u16(b + 71, 2U, 0);
    put_u32(b + 73, 48000U, 0);
    put_u32(b + 77, 48000U * 4U, 0);
    put_u16(b + 81, 4U, 0);
    put_u16(b + 83, 16U, 0);
    DSD_MEMCPY(b + 85, "data", 4);
    put_u32(b + 89, 0xFFFFFFFFU, 0);
    return write_private_bytes(path, b, sizeof b);
}

/* A two-channel 48 kHz WAV whose fmt chunk comes after its 64-byte data chunk (as the replay's corpus has it,
   tests/fuzz/corpus/io_iq_wav/fmt_after_data_u8.wav): with @p bw64, a BW64 one whose data chunk's size is 0xFFFFFFFF,
   the ds64 chunk giving it, at 16 bits; else a RIFF one at 8 bits. libsndfile reads neither. 0, or 1 on failure. */
static int
write_fmt_after_data(const char* path, int bw64) {
    unsigned char b[12 + 36 + 8 + 64 + 8 + 16];
    DSD_MEMSET(b, 0, sizeof b);
    size_t at = 12;
    DSD_MEMCPY(b, bw64 ? "BW64" : "RIFF", 4);
    DSD_MEMCPY(b + 8, "WAVE", 4);
    if (bw64) {
        put_u32(b + 4, 0xFFFFFFFFU, 0);
        DSD_MEMCPY(b + 12, "ds64", 4);
        put_u32(b + 16, 28U, 0);
        put_u64le(b + 20, (uint64_t)(sizeof b - 8U));
        put_u64le(b + 28, 64U);
        put_u64le(b + 36, 16U);
        at += 36;
    }
    const size_t len = bw64 ? sizeof b : sizeof b - 36U;
    if (!bw64) {
        put_u32(b + 4, (uint32_t)(len - 8U), 0);
    }
    DSD_MEMCPY(b + at, "data", 4);
    put_u32(b + at + 4, bw64 ? 0xFFFFFFFFU : 64U, 0);
    at += 8 + 64;
    DSD_MEMCPY(b + at, "fmt ", 4);
    put_u32(b + at + 4, 16U, 0);
    put_u16(b + at + 8, 1U, 0);
    put_u16(b + at + 10, 2U, 0);
    put_u32(b + at + 12, 48000U, 0);
    put_u32(b + at + 16, 48000U * (bw64 ? 4U : 2U), 0);
    put_u16(b + at + 20, bw64 ? 4U : 2U, 0);
    put_u16(b + at + 22, bw64 ? 16U : 8U, 0);
    return write_private_bytes(path, b, len);
}

/* `-i <path>` at startup refuses the WAV and logs exactly the records in @p want (NULL-terminated, the first after
   "Error, "), each one record (issue #947 B2, B3). */
static int
expect_startup_refusal(const char* label, const char* path, const char* const* want) {
    dsd_opts* opts = alloc_opts();
    dsd_state* state = alloc_state();
    if (!opts || !state) {
        free_opts(opts);
        free(state);
        return 1;
    }
    opts->wav_sample_rate = 48000;
    opts->wav_decimator = 48000;
    opts->wav_interpolator = 1;
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", path);
    g_error_count = 0;
    int rc = expect_int_eq(label, openAudioInDevice(opts, state), -1);
    int n = 0;
    for (; want[n] != NULL; n++) {
        char line[4200];
        DSD_SNPRINTF(line, sizeof line, "%s%s\n", n == 0 ? "Error, " : "", want[n]);
        if (n >= g_error_count || strcmp(g_error_lines[n], line) != 0) {
            DSD_FPRINTF(stderr, "FAIL: %s: record %d \"%s\"\n  want \"%s\"\n", label, n,
                        n < g_error_count ? g_error_lines[n] : "(none)", line);
            rc = 1;
        }
    }
    rc |= expect_int_eq("no other records", g_error_count, n);
    rc |=
        expect_true("the refused WAV holds no input", opts->audio_in_file == NULL && opts->audio_in_file_info == NULL);
    closeAudioInDevice(opts);
    free_opts(opts);
    free(state);
    return rc;
}

#ifdef USE_RADIO
#define RADIO_LINE(text) (text)
#else
#define RADIO_LINE(text) NULL
#endif

/*
 * Issue #947 B2: `-i` of a WAV with more than one channel stopped with "couldn't open input file" and no reason. It now
 * says how many channels the file has (libsndfile's count, else the fmt chunk's, RIFX's in its byte order), and
 * suggests a replay only when that replay's own reader takes the file and the command printed plans its rate: I/Q
 * replay for a two-channel little-endian PCM or float WAV at a rate the default plan runs (not 4 kHz, nor 100 MHz,
 * which only TETRA's plan runs), IF replay as well when its rate carries the default
 * 12 kHz IF and its samples are wider than 8 bits. A mu-law, RIFX, three-channel or unknown-encoding file, or any file
 * in a build without radio support, gets the first sentence only. Each line is its own log record, and the suggestions
 * say FILE where the path goes, on every platform: the first line names the file (a name a shell would read included).
 * Issue #947 B3: a BW64 WAV was read as headerless PCM, header and all. A stereo one gets B2's message; a mono one
 * opens as a container when the linked libsndfile reads BW64, and is refused naming the container when it does not.
 * The header decides, not the name (capture.bw64).
 */
static int
test_wav_refusals_say_why(void) {
    dsd_test_temp_cwd cwd;
    if (dsd_test_temp_cwd_enter(&cwd, "dsdneo_wav_refusal") != 0) {
        return 1;
    }
    int rc = 0;
    rc |= write_test_wav("st48.wav", 2, 48000, SF_FORMAT_WAV | SF_FORMAT_PCM_16, 0);
    rc |= write_test_wav("st24.wav", 2, 24000, SF_FORMAT_WAV | SF_FORMAT_PCM_16, 0);
    rc |= write_test_wav("st4.wav", 2, 4000, SF_FORMAT_WAV | SF_FORMAT_PCM_16, 0);
    rc |= write_test_wav("st100M.wav", 2, 100000000, SF_FORMAT_WAV | SF_FORMAT_PCM_16, 0);
    rc |= write_test_wav("u8.wav", 2, 48000, SF_FORMAT_WAV | SF_FORMAT_PCM_U8, 0);
    rc |= write_test_wav("ulaw.wav", 2, 48000, SF_FORMAT_WAV | SF_FORMAT_ULAW, 0);
    rc |= write_test_wav("rifx.wav", 2, 48000, SF_FORMAT_WAV | SF_FORMAT_PCM_16 | SF_ENDIAN_BIG, 0);
    rc |= write_test_wav("three.wav", 3, 48000, SF_FORMAT_WAV | SF_FORMAT_PCM_16, 0);
    rc |= write_test_wav("bw64s.wav", 2, 48000, SF_FORMAT_RF64 | SF_FORMAT_PCM_16, 1);
    rc |= write_test_wav("capture.bw64", 2, 48000, SF_FORMAT_RF64 | SF_FORMAT_PCM_16, 1);
    rc |= write_test_wav("O'Brien $x;&.wav", 2, 48000, SF_FORMAT_WAV | SF_FORMAT_PCM_16, 0);
    rc |= write_unknown_encoding_wav("odd.wav", 0);
    rc |= write_unknown_encoding_wav("oddx.wav", 1);
    rc |= write_chunky_bw64("chunky.wav", 100U, 0U);
    rc |= write_test_wav("capture", 2, 48000, SF_FORMAT_WAV | SF_FORMAT_PCM_16, 0);
    rc |= write_unpadded_bw64("unpadded.wav");
    rc |= write_fmt_after_data("late.wav", 0);
    rc |= write_fmt_after_data("late64.wav", 1);
    if (rc != 0) {
        (void)dsd_test_temp_cwd_leave(&cwd);
        return rc;
    }
    dsd_neo_log_set_tap(note_error_line, NULL);
    const char* st48[] = {"WAV 'st48.wav' has 2 channels: -i reads one-channel audio.",
                          RADIO_LINE("As I/Q: --iq-replay FILE"),
                          RADIO_LINE("As a receiver's IF: --iq-replay FILE --iq-replay-if"), NULL};
    rc |= expect_startup_refusal("48 kHz stereo PCM", "st48.wav", st48);
    const char* st24[] = {"WAV 'st24.wav' has 2 channels: -i reads one-channel audio.",
                          RADIO_LINE("As I/Q: --iq-replay FILE"), NULL};
    rc |= expect_startup_refusal("24 kHz stereo PCM: no IF band", "st24.wav", st24);
    const char* st4[] = {"WAV 'st4.wav' has 2 channels: -i reads one-channel audio.", NULL};
    rc |= expect_startup_refusal("4 kHz stereo PCM: no rate plan", "st4.wav", st4);
    /* Only TETRA's 72 kHz plan runs a 100 MHz capture: the plain `--iq-replay` plans the default rate, which refuses
       it, so no command is printed. */
    const char* st100m[] = {"WAV 'st100M.wav' has 2 channels: -i reads one-channel audio.", NULL};
    rc |= expect_startup_refusal("100 MHz stereo PCM: the plain command's plan refuses it", "st100M.wav", st100m);
    const char* u8[] = {"WAV 'u8.wav' has 2 channels: -i reads one-channel audio.",
                        RADIO_LINE("As I/Q: --iq-replay FILE"), NULL};
    rc |= expect_startup_refusal("unsigned 8-bit stereo: no IF", "u8.wav", u8);
    const char* ulaw[] = {"WAV 'ulaw.wav' has 2 channels: -i reads one-channel audio.", NULL};
    rc |= expect_startup_refusal("mu-law stereo", "ulaw.wav", ulaw);
    const char* rifx[] = {"WAV 'rifx.wav' has 2 channels: -i reads one-channel audio.", NULL};
    rc |= expect_startup_refusal("RIFX stereo", "rifx.wav", rifx);
    const char* three[] = {"WAV 'three.wav' has 3 channels: -i reads one-channel audio.", NULL};
    rc |= expect_startup_refusal("three channels", "three.wav", three);
    const char* odd[] = {"WAV 'odd.wav' has 2 channels: -i reads one-channel audio.", NULL};
    rc |= expect_startup_refusal("RIFF stereo libsndfile does not read", "odd.wav", odd);
    const char* oddx[] = {"WAV 'oddx.wav' has 2 channels: -i reads one-channel audio.", NULL};
    rc |= expect_startup_refusal("RIFX stereo libsndfile does not read", "oddx.wav", oddx);
    const char* chunky[] = {"WAV 'chunky.wav' has 2 channels: -i reads one-channel audio.", NULL};
    rc |= expect_startup_refusal("a fmt chunk after 100 others", "chunky.wav", chunky);
    const char* bw64s[] = {"WAV 'bw64s.wav' has 2 channels: -i reads one-channel audio.",
                           RADIO_LINE("As I/Q: --iq-replay FILE"),
                           RADIO_LINE("As a receiver's IF: --iq-replay FILE --iq-replay-if"), NULL};
    rc |= expect_startup_refusal("stereo BW64", "bw64s.wav", bw64s);
    const char* named[] = {"WAV 'capture.bw64' has 2 channels: -i reads one-channel audio.",
                           RADIO_LINE("As I/Q: --iq-replay FILE"),
                           RADIO_LINE("As a receiver's IF: --iq-replay FILE --iq-replay-if"), NULL};
    rc |= expect_startup_refusal("a WAV named .bw64", "capture.bw64", named);
    const char* quoted[] = {"WAV 'O'Brien $x;&.wav' has 2 channels: -i reads one-channel audio.",
                            RADIO_LINE("As I/Q: --iq-replay FILE"),
                            RADIO_LINE("As a receiver's IF: --iq-replay FILE --iq-replay-if"), NULL};
    rc |= expect_startup_refusal("a path a shell would read", "O'Brien $x;&.wav", quoted);
    /* No extension: the header decides, as for any other name; the file was read as headerless audio. */
    const char* bare[] = {"WAV 'capture' has 2 channels: -i reads one-channel audio.",
                          RADIO_LINE("As I/Q: --iq-replay FILE"),
                          RADIO_LINE("As a receiver's IF: --iq-replay FILE --iq-replay-if"), NULL};
    rc |= expect_startup_refusal("a WAV with no extension", "capture", bare);
    /* An odd-sized chunk whose writer left the pad byte out: the fmt chunk is found where the replay finds it. */
    const char* unpadded[] = {"WAV 'unpadded.wav' has 2 channels: -i reads one-channel audio.",
                              RADIO_LINE("As I/Q: --iq-replay FILE"),
                              RADIO_LINE("As a receiver's IF: --iq-replay FILE --iq-replay-if"), NULL};
    rc |= expect_startup_refusal("a BW64 with an unpadded odd chunk", "unpadded.wav", unpadded);
    /* The fmt chunk after the data: the walk steps over the data chunk as the replay's does (its size, or the ds64
       chunk's for a BW64 whose data size is 0xFFFFFFFF), and finds the channel count the replay reads. */
    const char* late[] = {"WAV 'late.wav' has 2 channels: -i reads one-channel audio.",
                          RADIO_LINE("As I/Q: --iq-replay FILE"), NULL};
    rc |= expect_startup_refusal("an 8-bit RIFF with its fmt chunk after the data", "late.wav", late);
    const char* late64[] = {"WAV 'late64.wav' has 2 channels: -i reads one-channel audio.",
                            RADIO_LINE("As I/Q: --iq-replay FILE"),
                            RADIO_LINE("As a receiver's IF: --iq-replay FILE --iq-replay-if"), NULL};
    rc |= expect_startup_refusal("a BW64 with its fmt chunk after the data", "late64.wav", late64);
#if !DSD_PLATFORM_WIN_NATIVE
    /* A symbolic link is refused, with or without an extension: the checked open does not follow it, and its target,
       a stereo WAV, was then read as headerless audio by its name. */
    rc |= expect_int_eq("link fixture", symlink("st48.wav", "link.wav"), 0);
    rc |= expect_int_eq("bare link fixture", symlink("st48.wav", "link"), 0);
    const char* link[] = {
        "'link.wav' is a symbolic link: audio input opens regular files only; give the file it links to.", NULL};
    rc |= expect_startup_refusal("a symbolic link to a stereo WAV", "link.wav", link);
    const char* bare_link[] = {
        "'link' is a symbolic link: audio input opens regular files only; give the file it links to.", NULL};
    rc |= expect_startup_refusal("a symbolic link with no extension", "link", bare_link);
    (void)remove("link.wav");
    (void)remove("link");
    /* The name is looked at without following a link: a link to a device, with no extension, was taken for the device
       and opened headless through the link (a link to a FIFO waited there for a writer); a .rrc link was opened by
       its name, following it. Both are refused as any link is. A name that is not there is an error, not an open. */
    rc |= expect_int_eq("device link fixture", symlink("/dev/null", "devlink"), 0);
    const char* dev_link[] = {
        "'devlink' is a symbolic link: audio input opens regular files only; give the file it links to.", NULL};
    rc |= expect_startup_refusal("a symbolic link to a device, no extension", "devlink", dev_link);
    rc |= write_private_bytes("raw.pcm", "\x01\x02\x03\x04", 4);
    rc |= expect_int_eq("rrc link fixture", symlink("raw.pcm", "link.rrc"), 0);
    const char* rrc_link[] = {
        "'link.rrc' is a symbolic link: audio input opens regular files only; give the file it links to.", NULL};
    rc |= expect_startup_refusal("a symbolic link named .rrc", "link.rrc", rrc_link);
    char missing[160];
    DSD_SNPRINTF(missing, sizeof missing, "couldn't open input file nothere: %s", strerror(ENOENT));
    const char* gone[] = {missing, NULL};
    rc |= expect_startup_refusal("a name with no extension that is not there", "nothere", gone);
    (void)remove("devlink");
    (void)remove("link.rrc");
    (void)remove("raw.pcm");
#endif

    static const char* const files[] = {"st48.wav",     "st24.wav",     "st4.wav",          "st100M.wav", "u8.wav",
                                        "ulaw.wav",     "rifx.wav",     "three.wav",        "bw64s.wav",  "odd.wav",
                                        "oddx.wav",     "capture.bw64", "O'Brien $x;&.wav", "chunky.wav", "capture",
                                        "unpadded.wav", "late.wav",     "late64.wav"};
    for (size_t i = 0; i < sizeof files / sizeof files[0]; i++) {
        (void)remove(files[i]);
    }
    rc |= expect_int_eq("refusal temp directory removed", dsd_test_temp_cwd_leave(&cwd), 0);
    return rc;
}

#if !DSD_PLATFORM_WIN_NATIVE
/* Issue #947: a character device named directly, with no extension (/dev/null), still opens headless, by its name, as
   a pipe does: the no-follow lookup finds the device itself. */
static int
test_a_device_named_directly_opens_headless(void) {
    dsd_opts* opts = alloc_opts();
    dsd_state* state = alloc_state();
    int rc = 1;
    if (opts && state) {
        opts->wav_sample_rate = 48000;
        opts->wav_decimator = 48000;
        opts->wav_interpolator = 1;
        DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "/dev/null");
        rc = expect_int_eq("a device named directly opens", openAudioInDevice(opts, state), 0);
        rc |= expect_true("headless", opts->audio_in_file != NULL && opts->audio_in_type == AUDIO_IN_WAV);
        closeAudioInDevice(opts);
    }
    free_opts(opts);
    free(state);
    return rc;
}
#endif

/* Issue #947: a headerless file with no extension is probed and, having no WAV header, read as headerless audio at the
   configured rate, as before. */
static int
test_extensionless_headerless_file_opens_raw(void) {
    dsd_test_temp_cwd cwd;
    if (dsd_test_temp_cwd_enter(&cwd, "dsdneo_bare_raw") != 0) {
        return 1;
    }
    static const short k_raw[4] = {1234, -2345, 3456, -4567};
    int rc = write_private_bytes("capture", k_raw, sizeof k_raw);
    dsd_opts* opts = alloc_opts();
    dsd_state* state = alloc_state();
    if (rc == 0 && opts && state) {
        opts->wav_sample_rate = 48000;
        opts->wav_decimator = 48000;
        opts->wav_interpolator = 1;
        DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "capture");
        rc |= expect_int_eq("a bare headerless file opens", openAudioInDevice(opts, state), 0);
        short got[4] = {0};
        rc |= expect_true("as headerless audio",
                          opts->audio_in_file != NULL && sf_read_short(opts->audio_in_file, got, 4) == 4);
        rc |= expect_int_eq("its first sample", got[0], k_raw[0]);
        rc |= expect_int_eq("at the configured rate", opts->wav_sample_rate, 48000);
        closeAudioInDevice(opts);
    }
    free_opts(opts);
    free(state);
    (void)remove("capture");
    rc |= expect_int_eq("bare raw temp directory removed", dsd_test_temp_cwd_leave(&cwd), 0);
    return rc;
}

/* Issue #947: `-s 96000 -i capture.rrc` runs the .rrc file at 48 kHz, as the input switch and a config load run it:
   the active rate and the symbol timing follow it, and the configured 96 kHz stays the rate the next headerless input
   opens at. The startup open read it at 48 kHz but left the decoder at 96 kHz, twice the samples per symbol. A WAV
   whose header gives 48 kHz under `-s 96000` kept the timing of 96 kHz too: the open rescaled from the rate of the
   input type the options held (Pulse's 48 kHz at startup), not the configured rate the timing was in. */
static int
test_startup_rrc_runs_at_48k(void) {
    dsd_test_temp_cwd cwd;
    if (dsd_test_temp_cwd_enter(&cwd, "dsdneo_startup_rrc") != 0) {
        return 1;
    }
    static const short k_raw[4] = {1234, -2345, 3456, -4567};
    int rc = write_private_bytes("capture.rrc", k_raw, sizeof k_raw);
    dsd_opts* opts = alloc_opts();
    dsd_state* state = alloc_state();
    if (rc == 0 && opts && state) {
        /* A state whose timing is at the configured rate already (a host running again on the state of its last
           session, issue #1027). A session's first open, on base timing, is test_first_open_converts_base_timing()'s. */
        dsd_opts_apply_input_sample_rate(opts, 96000);
        state->samplesPerSymbol = 20;
        state->symbolCenter = 9;
        state->symbol_timing_rate_hz = 96000;
        DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "capture.rrc");
        rc |= expect_int_eq("the .rrc opens", openAudioInDevice(opts, state), 0);
        rc |= expect_true("read at 48 kHz",
                          opts->audio_in_file_info != NULL && opts->audio_in_file_info->samplerate == 48000);
        rc |= expect_int_eq("the active rate is 48 kHz", opts->wav_sample_rate, 48000);
        rc |= expect_int_eq("the decoder runs at 48 kHz", dsd_opts_effective_input_rate(opts), 48000);
        rc |= expect_int_eq("its timing follows", state->samplesPerSymbol, 10);
        rc |= expect_int_eq("the configured rate is kept", opts->wav_header_replaced_rate, 96000);
        closeAudioInDevice(opts);

        rc |= write_test_wav("header.wav", 1, 48000, SF_FORMAT_WAV | SF_FORMAT_PCM_16, 0);
        dsd_opts_apply_input_sample_rate(opts, 96000);
        opts->audio_in_type = AUDIO_IN_PULSE;
        state->samplesPerSymbol = 20;
        state->symbolCenter = 9;
        state->symbol_timing_rate_hz = 96000;
        DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "header.wav");
        rc |= expect_int_eq("the WAV opens", openAudioInDevice(opts, state), 0);
        rc |= expect_int_eq("at its header's rate", opts->wav_sample_rate, 48000);
        rc |= expect_int_eq("the WAV's timing follows", state->samplesPerSymbol, 10);
        rc |= expect_int_eq("the configured rate is kept for the next input", opts->wav_header_replaced_rate, 96000);
        closeAudioInDevice(opts);
    }
    free_opts(opts);
    free(state);
    (void)remove("capture.rrc");
    (void)remove("header.wav");
    rc |= expect_int_eq("startup rrc temp directory removed", dsd_test_temp_cwd_leave(&cwd), 0);
    return rc;
}

/* Issue #1027: the open carries the symbol timing from the rate the state records to the rate the opened input runs
   at. A session's first open finds 48 kHz units (base values: no option scales them for a rate) and converts once: to
   the configured rate for a headerless file and a symbol capture, the header's for a WAV, 48 kHz for a .rrc file and
   for Pulse. The timing used to be scaled for the configured rate while the options were read and again at the open,
   so a rate the open replaced was rounded twice: 10 samples per symbol went to 2 at 11025 Hz and came back from a
   48 kHz header as 9. A state an earlier session left at another rate is converted from that rate, whatever the
   options say now, and one already at the input's rate is left. */
static int
test_first_open_converts_base_timing(void) {
    static const struct {
        const char* label;
        const char* name;   /* the file, made as its suffix says; "pulse" is the Pulse input */
        int header_rate_hz; /* a .wav's */
        int configured_hz;  /* -s */
        int sps;
        int center;
        int timing_rate_hz; /* the rate the state records for them: 48000 on a session's first open */
        int want_rate_hz;
        int want_sps;
        int want_center;
    } k_rows[] = {
        {"11025 configured, 48 kHz header", "a.wav", 48000, 11025, 10, 4, 48000, 48000, 10, 4},
        {"22050 configured, 96 kHz header, NXDN48", "b.wav", 96000, 22050, 20, 9, 48000, 96000, 40, 18},
        {"32000 header", "c.wav", 32000, 48000, 10, 4, 48000, 32000, 7, 3},
        {"48 kHz header and rate", "d.wav", 48000, 48000, 8, 3, 48000, 48000, 8, 3},
        {"96 kHz header and rate", "e.wav", 96000, 96000, 10, 4, 48000, 96000, 20, 8},
        {"11025 configured, .rrc", "f.rrc", 0, 11025, 10, 4, 48000, 48000, 10, 4},
        {"96000 configured, .rrc", "g.rrc", 0, 96000, 10, 4, 48000, 48000, 10, 4},
        {"headerless at 96 kHz", "h.pcm", 0, 96000, 10, 4, 48000, 96000, 20, 8},
        {"headerless at 44100", "i.pcm", 0, 44100, 8, 3, 48000, 44100, 7, 3},
        {"headerless at 8000, brought to 48 kHz", "j.pcm", 0, 8000, 5, 2, 48000, 48000, 5, 2},
        {"a float symbol capture at 96 kHz", "k.sym", 0, 96000, 10, 4, 48000, 96000, 20, 8},
        {"a dibit symbol capture at 96 kHz", "l.bin", 0, 96000, 20, 9, 48000, 96000, 40, 18},
        {"Pulse with 96000 configured", "pulse", 0, 96000, 10, 4, 48000, 48000, 10, 4},
        {"a state that records no rate", "m.pcm", 0, 96000, 10, 4, 0, 96000, 20, 8},
        /* a state an earlier session used */
        {"timing at 96 kHz, headerless at 96 kHz", "n.pcm", 0, 96000, 20, 8, 96000, 96000, 20, 8},
        {"timing at 96 kHz, 48 kHz header", "o.wav", 48000, 96000, 20, 8, 96000, 48000, 10, 4},
        {"timing at 96 kHz, headerless at 48 kHz", "p.pcm", 0, 48000, 20, 8, 96000, 48000, 10, 4},
        {"timing at 96 kHz, then Pulse", "pulse", 0, 96000, 20, 8, 96000, 48000, 10, 4},
        {"Pulse's timing, then a 96 kHz file", "q.pcm", 0, 96000, 10, 4, 48000, 96000, 20, 8},
    };

    dsd_test_temp_cwd cwd;
    if (dsd_test_temp_cwd_enter(&cwd, "dsdneo_first_open") != 0) {
        return 1;
    }
    static const short k_raw[64] = {0};
    int rc = 0;
    for (size_t i = 0; i < sizeof k_rows / sizeof k_rows[0]; i++) {
        const char* suffix = strrchr(k_rows[i].name, '.');
        int made = 0;
        if (suffix != NULL && strcmp(suffix, ".wav") == 0) {
            made = write_test_wav(k_rows[i].name, 1, k_rows[i].header_rate_hz, SF_FORMAT_WAV | SF_FORMAT_PCM_16, 0);
        } else if (suffix != NULL) {
            made = write_private_bytes(k_rows[i].name, k_raw, sizeof k_raw);
        }
        dsd_opts* opts = alloc_opts();
        dsd_state* state = alloc_state();
        if (made != 0 || !opts || !state) {
            DSD_FPRINTF(stderr, "FAIL: first open, %s: setup\n", k_rows[i].label);
            rc = 1;
        } else {
            opts->pulse_digi_rate_in = 48000;
            dsd_opts_apply_input_sample_rate(opts, k_rows[i].configured_hz);
            opts->audio_in_type = AUDIO_IN_PULSE; /* as the options are before the first open */
            state->samplesPerSymbol = k_rows[i].sps;
            state->symbolCenter = k_rows[i].center;
            state->symbol_timing_rate_hz = k_rows[i].timing_rate_hz;
            state->symbol_timing_symbol_rate_hz = 1234; /* the open converts the sample rate, not the symbol rate */
            DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", k_rows[i].name);
            const int opened = openAudioInDevice(opts, state);
            if (state->symbol_timing_symbol_rate_hz != 1234) {
                DSD_FPRINTF(stderr, "FAIL: first open, %s: recorded symbol rate %d, want the kept 1234\n",
                            k_rows[i].label, state->symbol_timing_symbol_rate_hz);
                rc = 1;
            }
            if (opened != 0 || dsd_opts_current_input_timing_rate(opts) != k_rows[i].want_rate_hz
                || state->samplesPerSymbol != k_rows[i].want_sps || state->symbolCenter != k_rows[i].want_center
                || state->symbol_timing_rate_hz != k_rows[i].want_rate_hz) {
                DSD_FPRINTF(stderr, "FAIL: first open, %s: open=%d rate=%d %d/%d recorded=%d, want rate=%d %d/%d\n",
                            k_rows[i].label, opened, dsd_opts_current_input_timing_rate(opts), state->samplesPerSymbol,
                            state->symbolCenter, state->symbol_timing_rate_hz, k_rows[i].want_rate_hz,
                            k_rows[i].want_sps, k_rows[i].want_center);
                rc = 1;
            }
            closeAudioInDevice(opts);
        }
        free_opts(opts);
        free(state);
        if (suffix != NULL) {
            (void)remove(k_rows[i].name);
        }
    }
    rc |= expect_int_eq("first open temp directory removed", dsd_test_temp_cwd_leave(&cwd), 0);
    return rc;
}

/* The shared rescale and the preset timing record the rate they leave the timing at, so a caller that sets a rate
   through them before the open (dsd_audio_apply_input_sample_rate(), dsd_apply_decode_mode_symbol_timing()) is not
   converted a second time by it (issue #1027). */
static int
test_rate_helpers_record_the_timing_rate(void) {
    dsd_test_temp_cwd cwd;
    if (dsd_test_temp_cwd_enter(&cwd, "dsdneo_rate_record") != 0) {
        return 1;
    }
    static const short k_raw[64] = {0};
    int rc = write_private_bytes("in.pcm", k_raw, sizeof k_raw);
    dsd_opts* opts = alloc_opts();
    dsd_state* state = alloc_state();
    if (rc == 0 && opts && state) {
        opts->wav_decimator = 48000;
        dsd_opts_apply_input_sample_rate(opts, 48000);
        state->samplesPerSymbol = 10;
        state->symbolCenter = 4;
        state->symbol_timing_rate_hz = 48000;
        state->symbol_timing_symbol_rate_hz = 1234;
        dsd_audio_apply_input_sample_rate(opts, state, 48000, 96000);
        rc |= expect_int_eq("the helper scales the timing", state->samplesPerSymbol, 20);
        rc |= expect_int_eq("and records its rate", state->symbol_timing_rate_hz, 96000);
        rc |= expect_int_eq("the helper keeps the symbol rate", state->symbol_timing_symbol_rate_hz, 1234);
        opts->audio_in_type = AUDIO_IN_PULSE;
        DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "in.pcm");
        rc |= expect_int_eq("the 96 kHz file opens", openAudioInDevice(opts, state), 0);
        rc |= expect_int_eq("on the timing the helper set", state->samplesPerSymbol, 20);
        rc |= expect_int_eq("its centre", state->symbolCenter, 8);
        rc |= expect_int_eq("the open keeps the symbol rate", state->symbol_timing_symbol_rate_hz, 1234);
        closeAudioInDevice(opts);
        dsd_state_rescale_symbol_timing(state, 96000, 96000);
        rc |= expect_int_eq("a rescale to the same rate records it", state->symbol_timing_rate_hz, 96000);
        dsd_state_rescale_symbol_timing(state, 96000, 48000);
        rc |= expect_int_eq("a rescale records the new rate", state->symbol_timing_rate_hz, 48000);
        rc |= expect_int_eq("and scales", state->samplesPerSymbol, 10);
        rc |= expect_int_eq("no state reads as 48 kHz", dsd_state_symbol_timing_rate(NULL), 48000);
    } else {
        rc = 1;
    }
    free_opts(opts);
    free(state);
    (void)remove("in.pcm");
    rc |= expect_int_eq("rate record temp directory removed", dsd_test_temp_cwd_leave(&cwd), 0);
    return rc;
}

/* Issue #947: a refusal of a WAV whose path is about 1,500 bytes long is logged whole, one record a line: the reason
   and the suggestions together ran past a log record (4096 bytes) and were cut. The records alone, on every platform
   (macOS opens no path that long: 1,024 bytes); test_long_path_refusal_is_logged_whole() opens one where it can. */
static int
test_long_refusal_records_are_whole(void) {
    static char path[1600];
    DSD_MEMSET(path, 'd', 1500);
    path[1500] = '\0';
    dsd_audio_file_refusal* why = (dsd_audio_file_refusal*)calloc(1, sizeof *why);
    if (!why) {
        return 1;
    }
    DSD_SNPRINTF(why->reason, sizeof why->reason, "WAV '%s' has 2 channels: -i reads one-channel audio.", path);
    DSD_SNPRINTF(why->as_iq, sizeof why->as_iq, "%s", "As I/Q: --iq-replay FILE");
    DSD_SNPRINTF(why->as_if, sizeof why->as_if, "%s", "As a receiver's IF: --iq-replay FILE --iq-replay-if");
    dsd_neo_log_set_tap(note_error_line, NULL);
    g_error_count = 0;
    dsd_audio_log_file_refusal(why, "Error, ", "");
    static char want[3][1700];
    DSD_SNPRINTF(want[0], sizeof want[0], "Error, WAV '%s' has 2 channels: -i reads one-channel audio.\n", path);
    DSD_SNPRINTF(want[1], sizeof want[1], "%s", "As I/Q: --iq-replay FILE\n");
    DSD_SNPRINTF(want[2], sizeof want[2], "%s", "As a receiver's IF: --iq-replay FILE --iq-replay-if\n");
    int rc = expect_int_eq("three records", g_error_count, 3);
    for (int i = 0; i < 3 && i < g_error_count; i++) {
        rc |= expect_true("a record whole", strcmp(g_error_lines[i], want[i]) == 0);
    }
    free(why);
    return rc;
}

/* Issue #947 B3: a mono BW64 WAV opens as a container, its samples read as written, when the linked libsndfile reads
   BW64 (probed here), and is refused naming the container when it does not; it is never read as headerless audio. */
static int
test_mono_bw64_follows_libsndfile(void) {
    dsd_test_temp_cwd cwd;
    if (dsd_test_temp_cwd_enter(&cwd, "dsdneo_bw64_mono") != 0) {
        return 1;
    }
    int rc = write_test_wav("m.wav", 1, 48000, SF_FORMAT_RF64 | SF_FORMAT_PCM_16, 1);
    SF_INFO probe;
    DSD_MEMSET(&probe, 0, sizeof probe);
    SNDFILE* direct = rc == 0 ? sf_open("m.wav", SFM_READ, &probe) : NULL;
    const int reads_bw64 = direct != NULL;
    if (direct) {
        sf_close(direct);
    }
    if (rc == 0 && reads_bw64) {
        dsd_opts* opts = alloc_opts();
        dsd_state* state = alloc_state();
        if (opts && state) {
            opts->wav_sample_rate = 48000;
            opts->wav_decimator = 48000;
            opts->wav_interpolator = 1;
            DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "m.wav");
            rc |= expect_int_eq("a BW64 libsndfile reads opens", openAudioInDevice(opts, state), 0);
            short got[8] = {0};
            rc |= expect_true("as a container",
                              opts->audio_in_file != NULL && sf_read_short(opts->audio_in_file, got, 8) == 8);
            for (size_t i = 0; i < 8; i++) {
                rc |= expect_int_eq("its samples", got[i], test_wav_sample(i));
            }
            closeAudioInDevice(opts);
        }
        free_opts(opts);
        free(state);
    } else if (rc == 0) {
        dsd_neo_log_set_tap(note_error_line, NULL);
        const char* mono[] = {"WAV 'm.wav' is a BW64 file, which this build's libsndfile cannot read.", NULL};
        rc |= expect_startup_refusal("mono BW64 this libsndfile does not read", "m.wav", mono);
    }
    (void)remove("m.wav");
    rc |= expect_int_eq("bw64 temp directory removed", dsd_test_temp_cwd_leave(&cwd), 0);
    return rc;
}

#if !DSD_PLATFORM_WIN_NATIVE
/* Issue #947: the fmt chunk's channel count is found past a chunk of more than 2 GiB (a hole in a sparse file): the
   walk's offsets are 64-bit and bounded by the file's size, as the I/Q replay's parser walks. */
static int
test_fmt_walk_passes_a_large_chunk(void) {
    dsd_test_temp_cwd cwd;
    if (dsd_test_temp_cwd_enter(&cwd, "dsdneo_wav_large_chunk") != 0) {
        return 1;
    }
    int rc = write_chunky_bw64("big.wav", 0U, 0x90000000ULL);
    if (rc == 2) {
        return expect_int_eq("large chunk temp directory removed", dsd_test_temp_cwd_leave(&cwd), 0);
    }
    if (rc == 0) {
        dsd_neo_log_set_tap(note_error_line, NULL);
        const char* big[] = {"WAV 'big.wav' has 2 channels: -i reads one-channel audio.", NULL};
        rc |= expect_startup_refusal("a fmt chunk past 2.25 GiB", "big.wav", big);
    }
    (void)remove("big.wav");
    rc |= expect_int_eq("large chunk temp directory removed", dsd_test_temp_cwd_leave(&cwd), 0);
    return rc;
}

/* `-i` of a stereo WAV at a relative path of exactly @p total_len bytes (200-byte folders, then the file's name),
   refused with its whole path in one record, and the replay suggestions when @p suggests (in a radio build). A path
   this long opens only where the system takes one: macOS refuses any longer than 1,024 bytes, so the case is skipped
   there (the records alone are checked everywhere, test_long_refusal_records_are_whole()). */
static int
expect_long_path_refusal(const char* label, size_t total_len, int suggests) {
    dsd_test_temp_cwd cwd;
    if (dsd_test_temp_cwd_enter(&cwd, "dsdneo_wav_long_path") != 0) {
        return 1;
    }
    const long path_max = pathconf(".", _PC_PATH_MAX);
    if (path_max >= 0 && (size_t)path_max < total_len + 64U) {
        return expect_int_eq("long path temp directory removed", dsd_test_temp_cwd_leave(&cwd), 0);
    }
    static char path[2200];
    static char dirs[12][2200];
    path[0] = '\0';
    int rc = 0;
    int made = 0;
    while (made < 12 && strlen(path) + 201U + 16U < total_len) {
        const size_t used = strlen(path);
        DSD_SNPRINTF(path + used, sizeof path - used, "%s%.*s", used ? "/" : "", 200,
                     "dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd"
                     "dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd"
                     "dddddddd");
        DSD_SNPRINTF(dirs[made], sizeof dirs[made], "%s", path);
        rc |= expect_int_eq("long path directory", dsd_mkdir(path, 0700), 0);
        made++;
    }
    /* The file's name: 's' repeated, then ".wav", to the length asked for. */
    size_t used = strlen(path);
    path[used++] = '/';
    while (used + 4U < total_len && used + 4U < sizeof path) {
        path[used++] = 's';
    }
    DSD_SNPRINTF(path + used, sizeof path - used, "%s", ".wav");
    rc |= expect_int_eq(label, (int)strlen(path), (int)total_len);
    rc |= write_test_wav(path, 2, 48000, SF_FORMAT_WAV | SF_FORMAT_PCM_16, 0);
    if (rc == 0) {
        dsd_neo_log_set_tap(note_error_line, NULL);
        static char reason[2300];
        DSD_SNPRINTF(reason, sizeof reason, "WAV '%s' has 2 channels: -i reads one-channel audio.", path);
        const char* with[] = {reason, RADIO_LINE("As I/Q: --iq-replay FILE"),
                              RADIO_LINE("As a receiver's IF: --iq-replay FILE --iq-replay-if"), NULL};
        const char* without[] = {reason, NULL};
        rc |= expect_startup_refusal(label, path, suggests ? with : without);
    }
    (void)remove(path);
    for (int d = made - 1; d >= 0; d--) {
        (void)dsd_test_rmdir(dirs[d]);
    }
    rc |= expect_int_eq("long path temp directory removed", dsd_test_temp_cwd_leave(&cwd), 0);
    return rc;
}

/* Issue #947: a refusal of a WAV whose path is about 1,500 bytes long is logged whole, one record a line: the reason
   and the suggestions together ran past a log record (4096 bytes) and were cut. A path `-i` opens but `--iq-replay`
   cannot take (2,040 bytes: its `iqreplay:` spec would not fit) gets no suggestion: the command would be refused. */
static int
test_long_path_refusal_is_logged_whole(void) {
    int rc = expect_long_path_refusal("a 1,500-byte path", 1500U, 1);
    rc |= expect_long_path_refusal("a 2,040-byte path --iq-replay cannot take", 2040U, 0);
    return rc;
}
#endif

/* A PCM rate commit moves input_rate_generation, and a commit of the same rate does not: the analog monitor block reads
   it to tell a block whose samples ran at two rates (issue #633). */
static int
test_input_rate_generation_moves_with_the_rate(void) {
    dsd_opts* opts = alloc_opts();
    if (!opts) {
        DSD_FPRINTF(stderr, "FAIL: alloc opts\n");
        return 1;
    }
    int rc = 0;
    opts->wav_sample_rate = 48000;
    const uint32_t start = opts->input_rate_generation;
    dsd_opts_apply_input_sample_rate(opts, 48000);
    rc |= expect_int_eq("same rate keeps the generation", (int)(opts->input_rate_generation - start), 0);
    dsd_opts_apply_input_sample_rate(opts, 44100);
    rc |= expect_int_eq("new rate moves the generation", (int)(opts->input_rate_generation - start), 1);
    dsd_opts_apply_input_sample_rate(opts, 48000);
    rc |= expect_int_eq("restored rate moves it again", (int)(opts->input_rate_generation - start), 2);
    free_opts(opts);
    return rc;
}

static int
test_reset_input_upsample_state_clears_staging_only(void) {
    dsd_opts* opts = alloc_opts();
    if (!opts) {
        DSD_FPRINTF(stderr, "FAIL: alloc opts\n");
        return 1;
    }
    if (!dsd_resampler_design(&opts->input_resampler, 6, 1)) {
        DSD_FPRINTF(stderr, "FAIL: input resampler design\n");
        free_opts(opts);
        return 1;
    }
    int enabled = opts->input_resampler.enabled;
    int L = opts->input_resampler.L;
    int M = opts->input_resampler.M;
    int taps_len = opts->input_resampler.taps_len;
    int taps_per_phase = opts->input_resampler.taps_per_phase;
    int phase = opts->input_resampler.phase;
    int hist_head = opts->input_resampler.hist_head;
    float* taps = opts->input_resampler.taps;
    float* hist = opts->input_resampler.hist;
    opts->input_upsample_prev = 123.0f;
    opts->input_upsample_len = 4;
    opts->input_upsample_pos = 2;
    opts->input_upsample_prev_valid = 1;
    for (size_t i = 0; i < sizeof(opts->input_upsample_buf) / sizeof(opts->input_upsample_buf[0]); i++) {
        opts->input_upsample_buf[i] = (float)(i + 1);
    }

    dsd_opts_reset_input_upsample_state(opts);

    int rc = 0;
    rc |= expect_int_eq("reset preserves input resampler enabled", opts->input_resampler.enabled, enabled);
    rc |= expect_int_eq("reset preserves input resampler L", opts->input_resampler.L, L);
    rc |= expect_int_eq("reset preserves input resampler M", opts->input_resampler.M, M);
    rc |= expect_int_eq("reset preserves input resampler taps len", opts->input_resampler.taps_len, taps_len);
    rc |= expect_int_eq("reset preserves input resampler taps/phase", opts->input_resampler.taps_per_phase,
                        taps_per_phase);
    rc |= expect_int_eq("reset preserves input resampler phase", opts->input_resampler.phase, phase);
    rc |= expect_int_eq("reset preserves input resampler hist head", opts->input_resampler.hist_head, hist_head);
    rc |= expect_true("reset preserves input resampler taps", opts->input_resampler.taps == taps);
    rc |= expect_true("reset preserves input resampler hist", opts->input_resampler.hist == hist);
    rc |= expect_float_eq("reset clears previous upsample sample", opts->input_upsample_prev, 0.0f);
    rc |= expect_int_eq("reset clears staged upsample length", opts->input_upsample_len, 0);
    rc |= expect_int_eq("reset clears staged upsample position", opts->input_upsample_pos, 0);
    rc |= expect_int_eq("reset clears staged upsample validity", opts->input_upsample_prev_valid, 0);
    for (size_t i = 0; i < sizeof(opts->input_upsample_buf) / sizeof(opts->input_upsample_buf[0]); i++) {
        char label[64];
        DSD_SNPRINTF(label, sizeof label, "reset clears staged sample %zu", i);
        rc |= expect_float_eq(label, opts->input_upsample_buf[i], 0.0f);
    }
    free_opts(opts);
    return rc;
}

static int
test_reset_pcm_input_state_clears_resampler_and_staging(void) {
    dsd_opts* opts = alloc_opts();
    if (!opts) {
        DSD_FPRINTF(stderr, "FAIL: alloc opts\n");
        return 1;
    }
    if (!dsd_resampler_design(&opts->input_resampler, 6, 1)) {
        DSD_FPRINTF(stderr, "FAIL: input resampler design\n");
        free_opts(opts);
        return 1;
    }
    opts->input_upsample_prev = 123.0f;
    opts->input_upsample_len = 4;
    opts->input_upsample_pos = 2;
    opts->input_upsample_prev_valid = 1;
    for (size_t i = 0; i < sizeof(opts->input_upsample_buf) / sizeof(opts->input_upsample_buf[0]); i++) {
        opts->input_upsample_buf[i] = (float)(i + 1);
    }

    dsd_opts_reset_pcm_input_state(opts);

    int rc = 0;
    rc |= expect_int_eq("reset pcm input clears input resampler enabled", opts->input_resampler.enabled, 0);
    rc |= expect_int_eq("reset pcm input clears input resampler L", opts->input_resampler.L, 1);
    rc |= expect_int_eq("reset pcm input clears input resampler M", opts->input_resampler.M, 1);
    rc |= expect_true("reset pcm input frees input resampler taps", opts->input_resampler.taps == NULL);
    rc |= expect_true("reset pcm input frees input resampler hist", opts->input_resampler.hist == NULL);
    rc |= expect_float_eq("reset pcm input clears previous upsample sample", opts->input_upsample_prev, 0.0f);
    rc |= expect_int_eq("reset pcm input clears staged upsample length", opts->input_upsample_len, 0);
    rc |= expect_int_eq("reset pcm input clears staged upsample position", opts->input_upsample_pos, 0);
    rc |= expect_int_eq("reset pcm input clears staged upsample validity", opts->input_upsample_prev_valid, 0);
    for (size_t i = 0; i < sizeof(opts->input_upsample_buf) / sizeof(opts->input_upsample_buf[0]); i++) {
        char label[64];
        DSD_SNPRINTF(label, sizeof label, "reset pcm input clears staged sample %zu", i);
        rc |= expect_float_eq(label, opts->input_upsample_buf[i], 0.0f);
    }
    free_opts(opts);
    return rc;
}

int
main(void) {
    int rc = 0;
    rc |= test_input_rate_rescale_for_72000();
    rc |= test_input_rate_rescale_for_44100();
    rc |= test_input_rate_rejects_unsupported_staged_upsample_factor();
    rc |= test_input_rate_preserves_48k_effective_timing_for_24000();
    rc |= test_source_effective_input_rate_classifier();
    rc |= test_current_input_timing_rate_prefers_active_backend();
    rc |= test_open_audio_in_device_extensionless_raw_uses_headless_rate();
    rc |= test_tcp_input_open_and_close_socket_ownership();
    rc |= test_headerless_wav_suffix_falls_back_to_raw_pcm();
    rc |= test_rifx_wav_suffix_uses_container_metadata();
    rc |= test_rf64_wav_suffix_uses_container_metadata();
    rc |= test_mono_file_input_rejects_invalid_arguments();
    rc |= test_headerless_raw_input_defaults_nonpositive_rate_to_48000();
    rc |= test_stereo_wav_container_rejected_by_mono_input_open();
    rc |= test_wav_refusals_say_why();
    rc |= test_mono_bw64_follows_libsndfile();
    rc |= test_extensionless_headerless_file_opens_raw();
    rc |= test_startup_rrc_runs_at_48k();
    rc |= test_first_open_converts_base_timing();
    rc |= test_rate_helpers_record_the_timing_rate();
#if !DSD_PLATFORM_WIN_NATIVE
    rc |= test_a_device_named_directly_opens_headless();
#endif
    rc |= test_long_refusal_records_are_whole();
#if !DSD_PLATFORM_WIN_NATIVE
    rc |= test_long_path_refusal_is_logged_whole();
    rc |= test_fmt_walk_passes_a_large_chunk();
#endif
    rc |= test_input_rate_generation_moves_with_the_rate();
    rc |= test_reset_input_upsample_state_clears_staging_only();
    rc |= test_reset_pcm_input_state_clears_resampler_and_staging();
    return rc;
}
