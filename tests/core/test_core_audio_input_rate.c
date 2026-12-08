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
#endif

#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "dsd-neo/dsp/resampler.h"
#include "dsd-neo/platform/file_compat.h"
#include "dsd-neo/platform/platform.h"
#include "dsd-neo/platform/sockets.h"
#include "dsd-neo/runtime/log.h"
#include "dsd-neo/runtime/net_audio_input_hooks.h"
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

/* The error line startup logs, as written. */
static char g_error_line[DSD_AUDIO_FILE_REFUSAL_SIZE + 64];

static void
note_error_line(dsd_neo_log_level_t level, const char* text, void* ctx) {
    (void)ctx;
    if (level == LOG_LEVEL_ERROR && text) {
        DSD_SNPRINTF(g_error_line, sizeof g_error_line, "%s", text);
    }
}

/* A WAV of @p channels channels at @p rate_hz in @p format (SF_FORMAT_*), 4800 frames, through libsndfile; with
   @p bw64, an RF64 one whose first four bytes then say BW64 (laid out as RF64, ITU-R BS.2088). 0, or 1 on failure. */
static int
write_test_wav(const char* path, int channels, int rate_hz, int format, int bw64) {
    SF_INFO info;
    DSD_MEMSET(&info, 0, sizeof info);
    info.samplerate = rate_hz;
    info.channels = channels;
    info.format = format;
    SNDFILE* f = sf_open(path, SFM_WRITE, &info);
    if (!f) {
        DSD_FPRINTF(stderr, "FAIL: cannot write %s: %s\n", path, sf_strerror(NULL));
        return 1;
    }
    static short frames[4800 * 3];
    for (size_t i = 0; i < sizeof frames / sizeof frames[0]; i++) {
        frames[i] = (short)((i * 977U) % 20000U) - 10000;
    }
    const sf_count_t wrote = sf_writef_short(f, frames, 4800);
    sf_close(f);
    if (wrote != 4800) {
        DSD_FPRINTF(stderr, "FAIL: short write to %s\n", path);
        return 1;
    }
    if (!bw64) {
        return 0;
    }
    static unsigned char bytes[4800 * 3 * 2 + 4096];
    FILE* in = dsd_fopen_existing_regular_file(path, "rb");
    const size_t len = in ? fread(bytes, 1, sizeof bytes, in) : 0U;
    if (in) {
        fclose(in);
    }
    if (len < 12U || len == sizeof bytes || memcmp(bytes, "RF64", 4) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s is no RF64 file to mark BW64\n", path);
        return 1;
    }
    DSD_MEMCPY(bytes, "BW64", 4);
    FILE* out = dsd_fopen_private(path, "wb");
    const int ok = out != NULL && fwrite(bytes, 1, len, out) == len;
    if (out) {
        fclose(out);
    }
    if (!ok) {
        DSD_FPRINTF(stderr, "FAIL: cannot mark %s BW64\n", path);
        return 1;
    }
    return 0;
}

/* `-i <path>` at startup refuses the WAV and logs exactly "Error, <want>\n" (issue #947 B2, B3). */
static int
expect_startup_refusal(const char* label, const char* path, const char* want) {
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
    g_error_line[0] = '\0';
    int rc = expect_int_eq(label, openAudioInDevice(opts, state), -1);
    char line[DSD_AUDIO_FILE_REFUSAL_SIZE + 64];
    DSD_SNPRINTF(line, sizeof line, "Error, %s\n", want);
    if (strcmp(g_error_line, line) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: logged \"%s\"\n  want \"%s\"\n", label, g_error_line, line);
        rc = 1;
    }
    rc |=
        expect_true("the refused WAV holds no input", opts->audio_in_file == NULL && opts->audio_in_file_info == NULL);
    closeAudioInDevice(opts);
    free_opts(opts);
    free(state);
    return rc;
}

/*
 * Issue #947 B2: `-i` of a WAV with more than one channel stopped with "couldn't open input file" and no reason. It now
 * says how many channels the file has, and suggests a replay only when that replay's own reader takes the file: I/Q
 * replay for a two-channel little-endian PCM or float WAV, IF replay as well when its rate carries the default 12 kHz
 * IF and its samples are wider than 8 bits. A suggestion is the command as printed: a rate only TETRA's plan runs
 * (100 MHz) gets none, as `--iq-replay` with no mode plans the default rate. A mu-law, RIFX or three-channel file, or
 * any file in a build without radio support, gets the first sentence only.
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
    rc |= write_test_wav("st100M.wav", 2, 100000000, SF_FORMAT_WAV | SF_FORMAT_PCM_16, 0);
    rc |= write_test_wav("u8.wav", 2, 48000, SF_FORMAT_WAV | SF_FORMAT_PCM_U8, 0);
    rc |= write_test_wav("ulaw.wav", 2, 48000, SF_FORMAT_WAV | SF_FORMAT_ULAW, 0);
    rc |= write_test_wav("rifx.wav", 2, 48000, SF_FORMAT_WAV | SF_FORMAT_PCM_16 | SF_ENDIAN_BIG, 0);
    rc |= write_test_wav("three.wav", 3, 48000, SF_FORMAT_WAV | SF_FORMAT_PCM_16, 0);
    if (rc != 0) {
        (void)dsd_test_temp_cwd_leave(&cwd);
        return rc;
    }
    dsd_neo_log_set_tap(note_error_line, NULL);
#ifdef USE_RADIO
    const char* iq48 = " As I/Q: --iq-replay 'st48.wav'.";
    const char* if48 = " As a receiver's IF: --iq-replay 'st48.wav' --iq-replay-if.";
    const char* iq24 = " As I/Q: --iq-replay 'st24.wav'.";
    const char* iq_u8 = " As I/Q: --iq-replay 'u8.wav'.";
#else
    const char* iq48 = "";
    const char* if48 = "";
    const char* iq24 = "";
    const char* iq_u8 = "";
#endif
    char want[1024];
    DSD_SNPRINTF(want, sizeof want, "WAV 'st48.wav' has 2 channels: -i reads one-channel audio.%s%s", iq48, if48);
    rc |= expect_startup_refusal("48 kHz stereo PCM", "st48.wav", want);
    DSD_SNPRINTF(want, sizeof want, "WAV 'st24.wav' has 2 channels: -i reads one-channel audio.%s", iq24);
    rc |= expect_startup_refusal("24 kHz stereo PCM: no IF band", "st24.wav", want);
    DSD_SNPRINTF(want, sizeof want, "WAV 'u8.wav' has 2 channels: -i reads one-channel audio.%s", iq_u8);
    rc |= expect_startup_refusal("unsigned 8-bit stereo: no IF", "u8.wav", want);
    rc |= expect_startup_refusal("100 MHz stereo PCM: the plain command's plan refuses it", "st100M.wav",
                                 "WAV 'st100M.wav' has 2 channels: -i reads one-channel audio.");
    rc |= expect_startup_refusal("mu-law stereo", "ulaw.wav",
                                 "WAV 'ulaw.wav' has 2 channels: -i reads one-channel audio.");
    rc |=
        expect_startup_refusal("RIFX stereo", "rifx.wav", "WAV 'rifx.wav' has 2 channels: -i reads one-channel audio.");
    rc |= expect_startup_refusal("three channels", "three.wav",
                                 "WAV 'three.wav' has 3 channels: -i reads one-channel audio.");

    static const char* const files[] = {"st48.wav", "st24.wav",  "st100M.wav", "u8.wav",   "ulaw.wav",
                                        "rifx.wav", "three.wav", "bw64m.wav",  "bw64s.wav"};
    for (size_t i = 0; i < sizeof files / sizeof files[0]; i++) {
        (void)remove(files[i]);
    }
    rc |= expect_int_eq("refusal temp directory removed", dsd_test_temp_cwd_leave(&cwd), 0);
    return rc;
}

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
    rc |= test_input_rate_generation_moves_with_the_rate();
    rc |= test_reset_input_upsample_state_clears_staging_only();
    rc |= test_reset_pcm_input_state_clears_resampler_and_staging();
    return rc;
}
