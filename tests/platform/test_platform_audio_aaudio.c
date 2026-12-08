// SPDX-License-Identifier: GPL-3.0-or-later
// Coverage fixtures intentionally use private-source inclusion, synthetic sentinels,
// invalid-value negative vectors, or wrapper symbols to exercise guarded behavior.
// NOLINTBEGIN(bugprone-suspicious-include)
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * Exercises the Android AAudio backend on the build host: the NDK header is
 * replaced by tests/platform/aaudio_stub and every AAudio entry point is faked
 * here, so the rate/channel fallback, the disconnect recovery and the pump
 * helpers stay covered on machines that have no Android at all.
 */

#define DSD_NEO_THREADING_NO_INLINE_CREATE 1

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/audio.h>
#include <dsd-neo/platform/audio_concealment.h>
#include <dsd-neo/platform/env.h>
#include <dsd-neo/platform/threading.h>
#include <dsd-neo/platform/timing.h>
/* Issue #834: while set, every allocation the backend under test makes fails (the macro below renames its calls; the
   test's own go to the C library), so a discard is seen to lose no new audio when memory runs out. */
static int g_backend_alloc_fails;

static void*
backend_alloc(size_t bytes) {
    return g_backend_alloc_fails ? NULL : malloc(bytes);
}

#define malloc(bytes) backend_alloc(bytes)
#include "../../src/platform/audio_aaudio.c"
#undef malloc
#include "aaudio/AAudio.h"

/* The backend reads its variables through the override store (#782); this test links no platform library, and no
   override is ever set here, so the process environment is the whole answer. */
size_t
dsd_env_copy(const char* name, char* buf, size_t cap) {
    const char* v = getenv(name);
    if (buf != NULL && cap > 0) {
        DSD_SNPRINTF(buf, cap, "%s", v ? v : "");
    }
    return v ? strlen(v) + 1U : 0U;
}

#define FAKE_CAPTURE_SAMPLES 8192

#define FAKE_BUILDER         ((AAudioStreamBuilder*)0x1)
#define FAKE_STREAM          ((AAudioStream*)0x2)

static struct {
    aaudio_result_t builder_result;
    int open_calls;
    aaudio_result_t open_result;
    int reject_explicit_rate;
    /* Reject opens at exactly this rate, leaving every other rate openable. Models
     * the real fallback case -- a device that refuses 8 kHz but takes its own rate --
     * which reject_explicit_rate cannot, because it refuses the retry as well. */
    int32_t reject_rate;
    int32_t last_rate;
    int32_t last_channels;
    int32_t last_format;
    int32_t last_direction;
    int32_t last_performance;
    int32_t last_usage;
    int usage_calls;
    int32_t device_rate;
    int32_t device_channels;
    int32_t frames_per_burst;
    int32_t buffer_capacity_frames;
    int32_t requested_capacity_frames;
    int32_t buffer_size_frames;
    int start_calls;
    int stop_calls;
    int close_calls;
    int delete_calls;
    aaudio_result_t start_result;
    int write_calls;
    int write_result_pending;
    /* Calls the pending result waits behind, so a buffer can move some frames and
     * then fail partway through rather than failing outright. */
    int write_result_delay;
    aaudio_result_t write_result;
    int32_t write_frame_limit;
    int read_calls;
    int read_result_pending;
    /* Reads the pending result waits behind, and the most frames one read returns (0: all asked), so a read can
       return some frames and the next fail. */
    int read_result_delay;
    int32_t read_frame_limit;
    aaudio_result_t read_result;
    int64_t frames_written;
    int64_t frames_read;
    int64_t input_frames_taken; /* frames AAudioStream_read() returned */
    int64_t frames_read_step;
    int frames_read_error;
    int thread_create_calls;
    int thread_join_calls;
    /* Drives the device queue during a pump wait: each timed wait plays this
     * many frames, so a buffered device drains toward starvation the way a real
     * one does. */
    int64_t frames_played_per_wait;
    int cond_timedwait_calls;
    /* Ring-mutex depth, and whether any AAudio query ran while it was held. The
     * decoder contends for that mutex on every write, so a device call underneath
     * it puts AAudio's own lock on the decoder's hot path. */
    int mutex_depth;
    int queries_under_mutex;
    /* Fake monotonic clock, so "was the decoder producing just now" is decided
     * by the test rather than by how fast it happens to run. */
    uint64_t now_ns;
    /* The next AAudioStream_getFramesWritten() is late (issue #834): the fake clock moves this far first, while the
       device writes written_late_frames more, once. */
    uint64_t written_late_ns;
    int64_t written_late_frames;
    /* Input frames numbered from input_next (mono), when input_numbered; at the overrun_at_read-th read from then on
       (0: never) the device overruns first: its overrun count moves, and what it holds from there on is numbered from
       overrun_next (issue #834). */
    int input_numbered;
    int16_t input_next;
    int overrun_at_read;
    int16_t overrun_next;
    /* An overrun leaves the overrun count alone (as some input devices always report 0, issue #834), and the device
       has written overrun_written_frames more by then. */
    int overrun_uncounted;
    int64_t overrun_written_frames;
    int overrun_runs_out_of_memory; /* from the overrun on, the backend's allocations fail */
    int32_t xruns;
    int16_t captured[FAKE_CAPTURE_SAMPLES];
    size_t captured_samples;
} g;

static void
reset_fakes(void) {
    DSD_MEMSET(&g, 0, sizeof(g));
    g.device_rate = 8000;
    g.device_channels = 2;
    g.frames_per_burst = 96;
    g.buffer_capacity_frames = 16000;
    g.requested_capacity_frames = 0;
    g.frames_read_step = INT64_MAX / 4;
    /* Nonzero: a zero timestamp reads as "the decoder never wrote". */
    g.now_ns = 1000000000ULL;
}

uint64_t
dsd_time_monotonic_ns(void) {
    return g.now_ns;
}

/*============================================================================
 * Platform fakes
 *============================================================================*/

int
dsd_mutex_init(dsd_mutex_t* mutex) {
    (void)mutex;
    return 0;
}

void
dsd_thread_yield(void) {
    /* Nothing to yield to: this test drives the pump body inline. */
}

int
dsd_mutex_destroy(dsd_mutex_t* mutex) {
    (void)mutex;
    return 0;
}

int
dsd_mutex_lock(dsd_mutex_t* mutex) {
    (void)mutex;
    g.mutex_depth++;
    return 0;
}

int
dsd_mutex_unlock(dsd_mutex_t* mutex) {
    (void)mutex;
    g.mutex_depth--;
    return 0;
}

int
dsd_cond_init(dsd_cond_t* cond) {
    (void)cond;
    return 0;
}

int
dsd_cond_destroy(dsd_cond_t* cond) {
    (void)cond;
    return 0;
}

int
dsd_cond_signal(dsd_cond_t* cond) {
    (void)cond;
    return 0;
}

int
dsd_cond_broadcast(dsd_cond_t* cond) {
    (void)cond;
    return 0;
}

int
dsd_cond_wait(dsd_cond_t* cond, dsd_mutex_t* mutex) {
    (void)cond;
    (void)mutex;
    return 0;
}

int
dsd_cond_timedwait(dsd_cond_t* cond, dsd_mutex_t* mutex, unsigned int timeout_ms) {
    (void)cond;
    (void)mutex;
    (void)timeout_ms;
    g.cond_timedwait_calls++;
    if (g.frames_played_per_wait > 0) {
        g.frames_read += g.frames_played_per_wait;
        if (g.frames_read > g.frames_written) {
            g.frames_read = g.frames_written;
        }
    }
    return 0;
}

int
dsd_thread_create_impl(dsd_thread_t* thread, void* arg, dsd_thread_fn func) {
    (void)thread;
    (void)arg;
    (void)func;
    g.thread_create_calls++;
    return 0;
}

int
dsd_thread_join(dsd_thread_t thread) {
    (void)thread;
    g.thread_join_calls++;
    return 0;
}

void
dsd_sleep_us(uint64_t us) {
    (void)us;
}

int
audio_conceal_init(struct audio_conceal_state* cs, size_t buffer_frames, int channels) {
    if (cs != NULL) {
        cs->channels = channels;
    }
    return (buffer_frames > 0U && channels > 0) ? 0 : -1;
}

void
audio_conceal_destroy(struct audio_conceal_state* cs) {
    (void)cs;
}

void
audio_conceal_on_good_buffer(struct audio_conceal_state* cs, const int16_t* buf, size_t frames) {
    (void)cs;
    (void)buf;
    (void)frames;
}

size_t
audio_conceal_on_underrun(struct audio_conceal_state* cs, int16_t* out, size_t frames) {
    const size_t channels = (cs != NULL && cs->channels > 0) ? (size_t)cs->channels : 1U;

    if (out == NULL) {
        return 0;
    }
    DSD_MEMSET(out, 0, frames * channels * sizeof(*out));
    return frames;
}

/*============================================================================
 * AAudio fakes
 *============================================================================*/

const char*
AAudio_convertResultToText(aaudio_result_t result) {
    switch (result) {
        case AAUDIO_OK: return "AAUDIO_OK";
        case AAUDIO_ERROR_DISCONNECTED: return "AAUDIO_ERROR_DISCONNECTED";
        case AAUDIO_ERROR_INVALID_STATE: return "AAUDIO_ERROR_INVALID_STATE";
        case AAUDIO_ERROR_INTERNAL: return "AAUDIO_ERROR_INTERNAL";
        case AAUDIO_ERROR_TIMEOUT: return "AAUDIO_ERROR_TIMEOUT";
        default: return "AAUDIO_ERROR";
    }
}

aaudio_result_t
AAudio_createStreamBuilder(AAudioStreamBuilder** builder) {
    if (g.builder_result != AAUDIO_OK) {
        return g.builder_result;
    }
    *builder = FAKE_BUILDER;
    return AAUDIO_OK;
}

void
AAudioStreamBuilder_setDirection(AAudioStreamBuilder* builder, aaudio_direction_t direction) {
    (void)builder;
    g.last_direction = direction;
}

void
AAudioStreamBuilder_setFormat(AAudioStreamBuilder* builder, aaudio_format_t format) {
    (void)builder;
    g.last_format = format;
}

void
AAudioStreamBuilder_setChannelCount(AAudioStreamBuilder* builder, int32_t channel_count) {
    (void)builder;
    g.last_channels = channel_count;
}

void
AAudioStreamBuilder_setSampleRate(AAudioStreamBuilder* builder, int32_t sample_rate) {
    (void)builder;
    g.last_rate = sample_rate;
}

void
AAudioStreamBuilder_setPerformanceMode(AAudioStreamBuilder* builder, aaudio_performance_mode_t mode) {
    (void)builder;
    g.last_performance = mode;
}

void
AAudioStreamBuilder_setUsage(AAudioStreamBuilder* builder, aaudio_usage_t usage) {
    (void)builder;
    g.last_usage = usage;
    g.usage_calls++;
}

aaudio_result_t
AAudioStreamBuilder_openStream(AAudioStreamBuilder* builder, AAudioStream** stream) {
    (void)builder;
    g.open_calls++;
    if (g.open_result != AAUDIO_OK) {
        return g.open_result;
    }
    if (g.reject_explicit_rate && g.last_rate != AAUDIO_UNSPECIFIED) {
        return AAUDIO_ERROR_INVALID_STATE;
    }
    if (g.reject_rate != 0 && g.last_rate == g.reject_rate) {
        return AAUDIO_ERROR_INVALID_STATE;
    }
    *stream = FAKE_STREAM;
    return AAUDIO_OK;
}

aaudio_result_t
AAudioStreamBuilder_delete(AAudioStreamBuilder* builder) {
    (void)builder;
    g.delete_calls++;
    return AAUDIO_OK;
}

aaudio_result_t
AAudioStream_requestStart(AAudioStream* stream) {
    (void)stream;
    g.start_calls++;
    return g.start_result;
}

aaudio_result_t
AAudioStream_requestStop(AAudioStream* stream) {
    (void)stream;
    g.stop_calls++;
    return AAUDIO_OK;
}

aaudio_result_t
AAudioStream_close(AAudioStream* stream) {
    (void)stream;
    g.close_calls++;
    return AAUDIO_OK;
}

aaudio_result_t
AAudioStream_write(AAudioStream* stream, const void* buffer, int32_t frames, int64_t timeout_ns) {
    (void)stream;
    (void)timeout_ns;
    g.write_calls++;

    if (g.write_result_pending) {
        if (g.write_result_delay > 0) {
            g.write_result_delay--;
        } else {
            g.write_result_pending = 0;
            return g.write_result;
        }
    }

    int32_t take = frames;
    if (g.write_frame_limit > 0 && take > g.write_frame_limit) {
        take = g.write_frame_limit;
    }

    size_t samples = (size_t)take * (size_t)g.device_channels;
    const int16_t* src = buffer;
    for (size_t i = 0; src != NULL && i < samples; i++) {
        size_t slot = g.captured_samples + i;
        if (slot >= FAKE_CAPTURE_SAMPLES) {
            break;
        }
        g.captured[slot] = src[i];
    }
    g.captured_samples += samples;
    g.frames_written += take;
    return take;
}

aaudio_result_t
AAudioStream_read(AAudioStream* stream, void* buffer, int32_t frames, int64_t timeout_ns) {
    (void)stream;
    (void)timeout_ns;
    g.read_calls++;

    if (g.read_result_pending && g.read_result_delay-- <= 0) {
        g.read_result_pending = 0;
        return g.read_result;
    }
    if (g.read_frame_limit > 0 && frames > g.read_frame_limit) {
        frames = g.read_frame_limit;
    }
    if (g.overrun_at_read > 0) {
        g.overrun_at_read--;
        if (g.overrun_at_read == 0) {
            if (!g.overrun_uncounted) {
                g.xruns++;
            }
            g.frames_written += g.overrun_written_frames;
            g.input_next = g.overrun_next;
            g_backend_alloc_fails = g.overrun_runs_out_of_memory;
        }
    }
    if (buffer != NULL) {
        /* Silence, or with input_numbered each frame's samples numbered by frame. */
        const size_t ch = (size_t)g.device_channels;
        const size_t samples = (size_t)frames * ch;
        int16_t* out = (int16_t*)buffer;
        for (size_t i = 0; i < samples; i++) {
            out[i] = g.input_numbered ? (int16_t)(g.input_next + (int16_t)(i / ch)) : 0;
        }
        if (g.input_numbered) {
            g.input_next = (int16_t)(g.input_next + frames);
        }
    }
    g.input_frames_taken += frames;
    return frames;
}

aaudio_result_t
AAudioStream_setBufferSizeInFrames(AAudioStream* stream, int32_t frames) {
    (void)stream;
    g.buffer_size_frames = frames;
    return frames;
}

int32_t
AAudioStream_getSampleRate(AAudioStream* stream) {
    (void)stream;
    return g.device_rate;
}

int32_t
AAudioStream_getChannelCount(AAudioStream* stream) {
    (void)stream;
    return g.device_channels;
}

int32_t
AAudioStream_getFramesPerBurst(AAudioStream* stream) {
    (void)stream;
    return g.frames_per_burst;
}

int32_t
AAudioStream_getBufferCapacityInFrames(AAudioStream* stream) {
    (void)stream;
    return g.buffer_capacity_frames;
}

aaudio_sharing_mode_t
AAudioStream_getSharingMode(AAudioStream* stream) {
    (void)stream;
    return AAUDIO_SHARING_MODE_SHARED;
}

aaudio_performance_mode_t
AAudioStream_getPerformanceMode(AAudioStream* stream) {
    (void)stream;
    return AAUDIO_PERFORMANCE_MODE_NONE;
}

void
AAudioStreamBuilder_setBufferCapacityInFrames(AAudioStreamBuilder* builder, int32_t frames) {
    (void)builder;
    g.requested_capacity_frames = frames;
}

int32_t
AAudioStream_getXRunCount(AAudioStream* stream) {
    (void)stream;
    return g.xruns;
}

int64_t
AAudioStream_getFramesWritten(AAudioStream* stream) {
    (void)stream;
    if (g.mutex_depth > 0) {
        g.queries_under_mutex++;
    }
    if (g.written_late_ns > 0U) {
        g.now_ns += g.written_late_ns;
        g.frames_written += g.written_late_frames;
        g.written_late_ns = 0U;
        g.written_late_frames = 0;
    }
    return g.frames_written;
}

int64_t
AAudioStream_getFramesRead(AAudioStream* stream) {
    (void)stream;
    if (g.mutex_depth > 0) {
        g.queries_under_mutex++;
    }
    if (g.frames_read_error) {
        return AAUDIO_ERROR_INVALID_STATE;
    }
    if (g.frames_read_step > 0 && g.frames_read < g.frames_written) {
        g.frames_read = g.frames_written;
    }
    return g.frames_read;
}

/*============================================================================
 * Tests
 *============================================================================*/

static dsd_audio_params
valid_params(int sample_rate, int channels) {
    dsd_audio_params params;
    DSD_MEMSET(&params, 0, sizeof(params));
    params.sample_rate = sample_rate;
    params.channels = channels;
    params.bits_per_sample = 16;
    params.app_name = "dsd-neo-aaudio-test";
    return params;
}

static void
test_size_and_ring_helpers(void) {
    dsd_audio_stream stream;
    int16_t ring[5] = {0};
    int16_t first_write[3] = {1, 2, 3};
    int16_t second_write[4] = {4, 5, 6, 7};
    int16_t out[6] = {0};
    size_t result = 99;

    assert(ms_to_frames(0, 20) == 0);
    assert(ms_to_frames(48000, 0) == 0);
    assert(ms_to_frames(1, 1) == 1);
    assert(ms_to_frames(48000, 20) == 960);
    assert(calc_chunk_frames(0) == 1);
    assert(calc_chunk_frames(8000) == 160);

    assert(size_mul_nonzero(3, 4, &result) == 1 && result == 12);
    assert(size_mul_nonzero(0, 4, &result) == 0 && result == 0);
    assert(size_mul_nonzero(SIZE_MAX, 2, &result) == 0);
    assert(size_mul_nonzero(1, 1, NULL) == 0);

    DSD_MEMSET(&stream, 0, sizeof(stream));
    stream.ring = ring;
    stream.ring_samples_capacity = 5;

    ring_write_samples(&stream, first_write, 3);
    assert(stream.ring_samples_count == 3);
    assert(ring_read_samples(&stream, out, 2) == 2);
    assert(out[0] == 1 && out[1] == 2);

    ring_write_samples(&stream, second_write, 4);
    assert(stream.ring_samples_count == 5);
    DSD_MEMSET(out, 0, sizeof(out));
    assert(ring_read_samples(&stream, out, 5) == 5);
    assert(out[0] == 3 && out[1] == 4 && out[2] == 5 && out[3] == 6 && out[4] == 7);

    ring_write_samples(&stream, second_write, 4);
    ring_drop_oldest(&stream, 99);
    assert(stream.ring_samples_count == 0);
    assert(ring_read_samples(&stream, out, 1) == 0);
}

static void
test_open_output_native_format(void) {
    dsd_audio_params params = valid_params(8000, 2);
    int16_t frames[6] = {10, -10, 20, -20, 30, -30};

    reset_fakes();
    dsd_audio_stream* stream = dsd_audio_open_output(&params);
    assert(stream != NULL);
    assert(dsd_audio_output_device_id() == 42);

    assert(g.open_calls == 1);
    assert(g.last_direction == AAUDIO_DIRECTION_OUTPUT);
    assert(g.last_format == AAUDIO_FORMAT_PCM_I16);
    assert(g.last_rate == 8000);
    assert(g.last_channels == 2);
    assert(g.last_performance == AAUDIO_PERFORMANCE_MODE_NONE);
    assert(g.last_usage == AAUDIO_USAGE_MEDIA && g.usage_calls == 1);
    assert(g.delete_calls == 1);
    assert(g.start_calls == 1);
    /* The device buffer covers the pump's target depth, rounded up to whole
     * bursts: 160 ms at 8 kHz is 1280 frames, i.e. 14 bursts of 96. */
    assert(g.requested_capacity_frames == 8000 * DSD_AAUDIO_BUFFER_CAPACITY_MS / 1000);
    assert(g.buffer_size_frames == 14 * g.frames_per_burst);
    assert(g.buffer_size_frames >= 8000 * DSD_AAUDIO_BUFFER_TARGET_MS / 1000);
    assert(g.buffer_size_frames > g.frames_per_burst * DSD_AAUDIO_BUFFER_BURSTS);
    assert(g.buffer_size_frames > g.frames_per_burst * DSD_AAUDIO_BUFFER_BURSTS);
    assert(stream->needs_convert == 0);
    assert(stream->use_async == 0);

    assert(dsd_audio_write(stream, frames, 3) == 3);
    assert(g.write_calls == 1);
    assert(g.captured_samples == 6);
    assert(memcmp(g.captured, frames, sizeof(frames)) == 0);

    /* Partial device writes must be looped over, not reported as short. */
    g.captured_samples = 0;
    g.write_frame_limit = 1;
    assert(dsd_audio_write(stream, frames, 3) == 3);
    assert(g.write_calls == 4);
    assert(g.captured_samples == 6);
    g.write_frame_limit = 0;

    assert(dsd_audio_drain(stream) == 0);
    dsd_audio_close(stream);
    assert(dsd_audio_output_device_id() == 0);
    assert(g.stop_calls == 1 && g.close_calls == 1);
}

/* A device that grants less capacity than the target depth must be respected:
 * asking for more than the capacity is an error, not a bigger buffer. */
static void
test_output_buffer_size_clamped_to_capacity(void) {
    dsd_audio_params params = valid_params(8000, 2);

    reset_fakes();
    g.buffer_capacity_frames = 480;
    dsd_audio_stream* stream = dsd_audio_open_output(&params);
    assert(stream != NULL);
    assert(g.buffer_size_frames == 480);
    dsd_audio_close(stream);
}

/*
 * The rate fallback still asks for a deep enough device buffer.
 *
 * A capacity request is expressed in frames, and the fallback open has to pass
 * AAUDIO_UNSPECIFIED, so the request used to be skipped entirely -- the device
 * volunteered its own capacity and aaudio_apply_output_buffer_size() clamped the
 * buffer to that. Exactly the devices this fallback exists for therefore ended up on
 * the few-burst buffer DSD_AAUDIO_BUFFER_TARGET_MS is there to avoid.
 */
static void
test_open_output_rate_fallback_requests_capacity(void) {
    dsd_audio_params params = valid_params(8000, 2);

    /* A device that refuses 8 kHz, runs at 48 kHz, and volunteers a buffer far too
     * shallow for the pump: 960 frames is 20 ms, against a 160 ms target. */
    reset_fakes();
    g.reject_rate = 8000;
    g.device_rate = 48000;
    g.buffer_capacity_frames = 960;

    dsd_audio_stream* stream = dsd_audio_open_output(&params);
    assert(stream != NULL);
    /* Refused at 8 kHz, opened unspecified to learn the rate, reopened at that rate
     * with a capacity request sized from it. */
    assert(g.open_calls == 3);
    assert(g.last_rate == 48000);
    assert(g.requested_capacity_frames == 48000 * DSD_AAUDIO_BUFFER_CAPACITY_MS / 1000);
    assert(stream->device_sample_rate == 48000);
    assert(stream->needs_convert == 1);
    dsd_audio_close(stream);

    /* A device that already volunteers enough is left alone: no second open. */
    reset_fakes();
    g.reject_rate = 8000;
    g.device_rate = 48000;
    g.buffer_capacity_frames = 48000 * DSD_AAUDIO_BUFFER_TARGET_MS / 1000;

    stream = dsd_audio_open_output(&params);
    assert(stream != NULL);
    assert(g.open_calls == 2);
    assert(g.last_rate == AAUDIO_UNSPECIFIED);
    dsd_audio_close(stream);

    /* A reopen the device refuses keeps the shallow stream rather than failing the
     * open: a shallow buffer still plays, and no audio at all does not. */
    reset_fakes();
    g.reject_explicit_rate = 1;
    g.device_rate = 48000;
    g.buffer_capacity_frames = 960;

    stream = dsd_audio_open_output(&params);
    assert(stream != NULL);
    assert(stream->handle != NULL);
    assert(g.buffer_size_frames == 960);
    dsd_audio_close(stream);
}

static void
test_open_output_rate_fallback(void) {
    dsd_audio_params params = valid_params(8000, 2);
    int16_t block[320];

    reset_fakes();
    g.reject_explicit_rate = 1;
    g.device_rate = 48000;

    dsd_audio_stream* stream = dsd_audio_open_output(&params);
    assert(stream != NULL);
    assert(g.open_calls == 2);
    assert(g.last_rate == AAUDIO_UNSPECIFIED);
    assert(stream->needs_convert == 1);
    assert(stream->device_sample_rate == 48000);
    assert(stream->device_channels == 2);

    for (size_t i = 0; i < 320; i++) {
        block[i] = 1000;
    }

    /* 160 logical frames at 8 kHz become ~960 device frames at 48 kHz. */
    assert(dsd_audio_write(stream, block, 160) == 160);
    size_t first = g.captured_samples / 2;
    assert(first >= 959 && first <= 962);
    for (size_t i = 0; i < g.captured_samples; i++) {
        assert(g.captured[i] == 1000);
    }

    /* The Q16 phase carries across calls, so the rate stays honest over time. */
    g.captured_samples = 0;
    assert(dsd_audio_write(stream, block, 160) == 160);
    size_t second = g.captured_samples / 2;
    assert(second >= 959 && second <= 962);
    assert(first + second >= 1919 && first + second <= 1922);

    dsd_audio_close(stream);
}

/*
 * device_drops is a count of *device* samples wherever it is touched, so the two
 * halves of the stats line stay comparable. The drop taken while the device is
 * unavailable used to multiply logical frames by device channels, understating the
 * loss by the resampling ratio in exactly the configuration the fallback exists for.
 */
static void
test_device_drop_accounting_while_converting(void) {
    dsd_audio_params params = valid_params(8000, 2);
    int16_t block[320] = {0};

    reset_fakes();
    g.reject_explicit_rate = 1;
    g.device_rate = 48000;

    dsd_audio_stream* stream = dsd_audio_open_output(&params);
    assert(stream != NULL);
    assert(stream->needs_convert == 1);

    /* Fail a write so the device is torn down, then fail the reopen so the backoff
     * arms and the following write is dropped outright rather than converted. */
    g.write_result_pending = 1;
    g.write_result = AAUDIO_ERROR_DISCONNECTED;
    assert(dsd_audio_write(stream, block, 160) == 160);
    assert(stream->handle == NULL);
    const uint64_t after_write_failure = stream->device_drops;
    /* Whatever the converter had already produced, counted in device samples. */
    assert(after_write_failure >= (uint64_t)959 * 2 && after_write_failure <= (uint64_t)962 * 2);

    g.open_result = AAUDIO_ERROR_INVALID_STATE;
    stream->reopen_not_before_ns = 0;
    assert(dsd_audio_write(stream, block, 160) == 160);
    assert(stream->handle == NULL);
    assert(stream->reopen_not_before_ns > 0U);

    /* 160 logical frames at 8 kHz are 960 device frames at 48 kHz, and the device
     * is stereo: 1920 device samples, not the 320 the logical count would give. */
    stream->reopen_not_before_ns = 0;
    const uint64_t before_backoff_drop = stream->device_drops;
    assert(dsd_audio_write(stream, block, 160) == 160);
    assert(stream->device_drops - before_backoff_drop == (uint64_t)960 * 2);

    dsd_audio_close(stream);
}

static void
test_channel_conversion(void) {
    dsd_audio_params params = valid_params(8000, 1);
    int16_t mono[2] = {100, -100};

    /* Mono source, stereo device: each source frame is duplicated. */
    reset_fakes();
    g.device_channels = 2;
    dsd_audio_stream* stream = dsd_audio_open_output(&params);
    assert(stream != NULL);
    assert(stream->needs_convert == 1);

    assert(dsd_audio_write(stream, mono, 2) == 2);
    assert(g.captured_samples == 4);
    assert(g.captured[0] == g.captured[1]);
    assert(g.captured[2] == g.captured[3]);
    dsd_audio_close(stream);

    /* Stereo source, mono device: the two channels are averaged. */
    params = valid_params(8000, 2);
    reset_fakes();
    g.device_channels = 1;
    stream = dsd_audio_open_output(&params);
    assert(stream != NULL);
    assert(stream->needs_convert == 1);

    int16_t stereo[4] = {1000, 2000, 1000, 2000};
    assert(dsd_audio_write(stream, stereo, 2) == 2);
    assert(g.captured_samples == 2);
    assert(g.captured[0] == 1500);
    dsd_audio_close(stream);
}

static void
test_write_recovery_paths(void) {
    dsd_audio_params params = valid_params(8000, 2);
    int16_t frames[4] = {1, 2, 3, 4};

    /* A route change tears the device stream down without failing the write,
     * and the first such failure recovers on the very next buffer. */
    reset_fakes();
    dsd_audio_stream* stream = dsd_audio_open_output(&params);
    assert(stream != NULL);
    g.write_result_pending = 1;
    g.write_result = AAUDIO_ERROR_DISCONNECTED;
    assert(dsd_audio_write(stream, frames, 2) == 2);
    assert(stream->handle == NULL);
    assert(g.close_calls == 1);
    assert(g.open_calls == 1);
    assert(stream->device_drops == 4);
    assert(stream->reopen_not_before_ns == 0);
    assert(stream->recovery_streak == 1);

    assert(dsd_audio_write(stream, frames, 2) == 2);
    assert(g.open_calls == 2);
    assert(stream->handle != NULL);
    assert(g.captured_samples == 4);
    assert(stream->recovery_streak == 0);

    /* Back-to-back failures back off instead of reopening once per buffer. */
    g.write_result_pending = 1;
    g.write_result = AAUDIO_ERROR_DISCONNECTED;
    assert(dsd_audio_write(stream, frames, 2) == 2);
    assert(stream->reopen_not_before_ns == 0);

    g.write_result_pending = 1;
    g.write_result = AAUDIO_ERROR_DISCONNECTED;
    assert(dsd_audio_write(stream, frames, 2) == 2);
    assert(g.open_calls == 3);
    assert(stream->handle == NULL);
    /* Wall-clock, not a frame count: a caller with no device to pace it runs the
     * write path as fast as it can, and a frame-denominated debt would be gone in
     * milliseconds. */
    assert(stream->reopen_not_before_ns == g.now_ns + (uint64_t)DSD_AAUDIO_REOPEN_BACKOFF_MS * 1000000ULL);

    /* Audio written during the backoff is dropped, and no amount of it buys an
     * earlier retry -- only the clock does. */
    for (int i = 0; i < 64; i++) {
        assert(dsd_audio_write(stream, frames, 2) == 2);
    }
    assert(g.open_calls == 3);

    /* One nanosecond short of the deadline still waits; the deadline itself retries. */
    g.now_ns = stream->reopen_not_before_ns - 1U;
    assert(dsd_audio_write(stream, frames, 2) == 2);
    assert(g.open_calls == 3);
    g.now_ns = stream->reopen_not_before_ns;
    assert(dsd_audio_write(stream, frames, 2) == 2);
    assert(g.open_calls == 4);
    assert(stream->handle != NULL);
    dsd_audio_close(stream);

    /* A write that times out with no progress costs the buffer, not the stream: the
     * device is still holding the cushion already queued, and throwing that away
     * turns a load spike into a guaranteed dropout. Only a run of them recycles it. */
    reset_fakes();
    stream = dsd_audio_open_output(&params);
    assert(stream != NULL);
    for (int i = 1; i < DSD_AAUDIO_WRITE_TIMEOUT_LIMIT; i++) {
        g.write_result_pending = 1;
        g.write_result = AAUDIO_OK;
        assert(dsd_audio_write(stream, frames, 2) == 2);
        assert(strcmp(dsd_audio_get_error(), "AAUDIO_ERROR_TIMEOUT") == 0);
        assert(stream->handle != NULL);
        assert(stream->write_timeouts == i);
        assert(stream->device_drops == (uint64_t)i * 4);
    }
    g.write_result_pending = 1;
    g.write_result = AAUDIO_OK;
    assert(dsd_audio_write(stream, frames, 2) == 2);
    assert(stream->handle == NULL);
    assert(stream->write_timeouts == DSD_AAUDIO_WRITE_TIMEOUT_LIMIT);

    /* A buffer that goes through in full clears the run. */
    assert(dsd_audio_write(stream, frames, 2) == 2);
    assert(stream->handle != NULL);
    assert(stream->write_timeouts == 0);
    dsd_audio_close(stream);

    /* A failed reopen re-arms the backoff and still never fails the caller. */
    reset_fakes();
    stream = dsd_audio_open_output(&params);
    assert(stream != NULL);
    g.write_result_pending = 1;
    g.write_result = AAUDIO_ERROR_INTERNAL;
    assert(dsd_audio_write(stream, frames, 2) == 2);
    assert(strcmp(dsd_audio_get_error(), "AAUDIO_ERROR_INTERNAL") == 0);

    stream->reopen_not_before_ns = 0;
    g.open_result = AAUDIO_ERROR_INVALID_STATE;
    assert(dsd_audio_write(stream, frames, 2) == 2);
    assert(stream->handle == NULL);
    assert(stream->reopen_not_before_ns == g.now_ns + (uint64_t)DSD_AAUDIO_REOPEN_BACKOFF_MS * 1000000ULL);

    g.open_result = AAUDIO_OK;
    stream->reopen_not_before_ns = 0;
    assert(dsd_audio_write(stream, frames, 2) == 2);
    assert(stream->handle != NULL);
    dsd_audio_close(stream);
}

/*
 * A partial device write does not count as recovery.
 *
 * recovery_streak used to be cleared on every write that moved any frames at all, so
 * a device taking one frame and then failing reset the streak on each buffer and the
 * backoff never armed -- the reopen thrash the backoff exists to stop.
 */
static void
test_partial_write_does_not_clear_the_backoff(void) {
    dsd_audio_params params = valid_params(8000, 2);
    int16_t frames[8] = {1, 2, 3, 4, 5, 6, 7, 8};

    reset_fakes();
    dsd_audio_stream* stream = dsd_audio_open_output(&params);
    assert(stream != NULL);

    for (int i = 1; i <= 3; i++) {
        /* One frame of this buffer moves, then the device fails partway through it. */
        g.write_frame_limit = 1;
        g.write_result_delay = 1;
        g.write_result_pending = 1;
        g.write_result = AAUDIO_ERROR_DISCONNECTED;
        assert(dsd_audio_write(stream, frames, 4) == 4);
        assert(stream->handle == NULL);
        assert(stream->recovery_streak == i);
        /* Let the next round reopen immediately; the backoff itself is covered above. */
        stream->reopen_not_before_ns = 0;
    }
    dsd_audio_close(stream);
}

static void
test_open_failure_paths(void) {
    dsd_audio_params params = valid_params(8000, 2);

    /* Both open attempts fail. */
    reset_fakes();
    g.open_result = AAUDIO_ERROR_INVALID_STATE;
    assert(dsd_audio_open_output(&params) == NULL);
    assert(g.open_calls == 2);
    assert(strcmp(dsd_audio_get_error(), "AAUDIO_ERROR_INVALID_STATE") == 0);

    /* Builder allocation failure. */
    reset_fakes();
    g.builder_result = AAUDIO_ERROR_NO_MEMORY;
    assert(dsd_audio_open_output(&params) == NULL);
    assert(g.open_calls == 0);

    /* Start failure closes the freshly opened stream. */
    reset_fakes();
    g.start_result = AAUDIO_ERROR_INVALID_STATE;
    assert(dsd_audio_open_output(&params) == NULL);
    assert(g.close_calls == 1);

    /* A nonsense granted format is rejected. */
    reset_fakes();
    g.device_rate = 0;
    assert(dsd_audio_open_output(&params) == NULL);
    assert(g.close_calls == 1);
    assert(strcmp(dsd_audio_get_error(), "AAudio reported an invalid stream format") == 0);

    /* Conversion only covers mono/stereo. */
    reset_fakes();
    g.device_channels = 4;
    assert(dsd_audio_open_output(&params) == NULL);
    assert(strcmp(dsd_audio_get_error(), "AAudio granted an unusable rate/channel combination") == 0);
}

static void
test_input_stream(void) {
    dsd_audio_params params = valid_params(48000, 1);
    int16_t buffer[8] = {0};

    reset_fakes();
    g.device_rate = 48000;
    g.device_channels = 1;
    dsd_audio_stream* stream = dsd_audio_open_input(&params);
    assert(stream != NULL);
    assert(g.last_direction == AAUDIO_DIRECTION_INPUT);
    assert(g.usage_calls == 0);
    assert(g.buffer_size_frames == 0); /* input keeps the platform default */

    assert(dsd_audio_read(stream, buffer, 8) == 8);
    assert(g.read_calls == 1);

    assert(dsd_audio_write(stream, buffer, 8) == -1);
    assert(strcmp(dsd_audio_get_error(), "Cannot write to input stream") == 0);
    assert(dsd_audio_drain(stream) == 0);

    g.read_result_pending = 1;
    g.read_result = AAUDIO_ERROR_INTERNAL;
    assert(dsd_audio_read(stream, buffer, 8) == -1);
    assert(strcmp(dsd_audio_get_error(), "AAUDIO_ERROR_INTERNAL") == 0);

    /* A read timeout is reported rather than spun on. */
    g.read_result_pending = 1;
    g.read_result = AAUDIO_OK;
    assert(dsd_audio_read(stream, buffer, 8) == -1);
    assert(strcmp(dsd_audio_get_error(), "AAUDIO_ERROR_TIMEOUT") == 0);
    dsd_audio_close(stream);

    /* Issue #834: an input discard reads the frames the device wrote and no read took, less the newest it keeps (the
       audio captured since the mark: 5 ms at 48 kHz is 240 frames); a mark longer ago than what is held keeps it all. */
    reset_fakes();
    g.device_rate = 48000;
    g.device_channels = 1;
    stream = dsd_audio_open_input(&params);
    assert(stream != NULL);
    g.frames_read_step = 0; /* the fake's reads leave the read count where the test puts it */
    g.frames_written = 600;
    g.frames_read = 0;
    assert(dsd_audio_discard_input(stream, g.now_ns) == 600);
    assert(g.input_frames_taken == 600);
    g.frames_written = 1200; /* 600 more held */
    g.frames_read = 600;
    assert(dsd_audio_discard_input(stream, g.now_ns - 5000000U) == 360);
    assert(g.input_frames_taken == 960);
    assert(dsd_audio_discard_input(stream, g.now_ns - 1000000000U) == 0);
    assert(g.input_frames_taken == 960);
    dsd_audio_close(stream);

    /* Issue #834: the decoder was descheduled after the retune's mark, before the discard counted the stream (the count
       is late by 100 ms): 240 frames were held at the mark and 4800 more (100 ms at 48 kHz) written meanwhile. Only
       the 240 go. */
    reset_fakes();
    g.device_rate = 48000;
    g.device_channels = 1;
    stream = dsd_audio_open_input(&params);
    assert(stream != NULL);
    g.frames_read_step = 0;
    g.frames_written = 240;
    g.frames_read = 0;
    g.written_late_ns = 100000000U;
    g.written_late_frames = 4800;
    {
        const int dropped = dsd_audio_discard_input(stream, g.now_ns);
        if (dropped != 240) {
            DSD_FPRINTF(stderr, "a late count's discard dropped %d frames (expected 240)\n", dropped);
        }
        assert(dropped == 240 && g.input_frames_taken == 240);
    }
    dsd_audio_close(stream);

    /* Issue #834: the device overruns during the discard (the decoder was descheduled and its buffer turned over): 4800
       frames were held at the mark, and at the discard's second read the device has thrown its oldest away, so what it
       holds from there on (numbered from 20000) was captured after the mark. The discard drops the first read's 256
       frames only, keeps the second read's chunk for the next read, and leaves the rest in the device. */
    reset_fakes();
    g.device_rate = 48000;
    g.device_channels = 1;
    stream = dsd_audio_open_input(&params);
    assert(stream != NULL);
    g.frames_read_step = 0;
    g.frames_written = 4800;
    g.frames_read = 0;
    g.input_numbered = 1;
    g.input_next = 0;
    g.overrun_at_read = 2;
    g.overrun_next = 20000;
    {
        const int dropped = dsd_audio_discard_input(stream, g.now_ns);
        int16_t next[4] = {0};
        const int got = dsd_audio_read(stream, next, 4);
        if (dropped != 256 || got != 4 || next[0] != 20000) {
            DSD_FPRINTF(stderr, "an overrun's discard dropped %d frames, next %d (expected 256, then 20000)\n", dropped,
                        (int)next[0]);
        }
        assert(dropped == 256 && got == 4);
        for (int i = 0; i < 4; i++) {
            assert(next[i] == (int16_t)(20000 + i));
        }
        /* The kept chunk goes first, then the device: one read across both. */
        int16_t across[300] = {0};
        assert(dsd_audio_read(stream, across, 300) == 300);
        for (int i = 0; i < 300; i++) {
            assert(across[i] == (int16_t)(20004 + i));
        }
    }
    /* An overrun at the first read drops nothing and keeps that chunk (numbered from 30000); a later discard drops a
       kept chunk no read took as the oldest the stream holds, then the device's 100 frames. */
    g.frames_written = g.frames_read + 1000;
    g.overrun_at_read = 1;
    g.overrun_next = 30000;
    assert(dsd_audio_discard_input(stream, g.now_ns) == 0);
    g.frames_written = g.frames_read + 100;
    {
        int16_t one = 0;
        assert(dsd_audio_discard_input(stream, g.now_ns) == 256 + 100);
        assert(dsd_audio_read(stream, &one, 1) == 1);
        assert(one == (int16_t)(30256 + 100));
    }
    dsd_audio_close(stream);

    /* Issue #834: a device whose overrun count stays 0. The overrun at the second read is seen from the frame
       positions instead: the device wrote more than its buffer holds past the chunk the read took, so that chunk may
       have been overwritten with audio captured after the mark, and it is kept. */
    reset_fakes();
    g.device_rate = 48000;
    g.device_channels = 1;
    stream = dsd_audio_open_input(&params);
    assert(stream != NULL);
    g.frames_read_step = 0;
    g.frames_written = 4800;
    g.frames_read = 0;
    g.input_numbered = 1;
    g.input_next = 0;
    g.overrun_at_read = 2;
    g.overrun_next = 20000;
    g.overrun_uncounted = 1;
    g.overrun_written_frames = (int64_t)g.buffer_capacity_frames;
    {
        const int dropped = dsd_audio_discard_input(stream, g.now_ns);
        const uint64_t counted = stream->device_frames;
        int16_t next[4] = {0};
        const int got = dsd_audio_read(stream, next, 4);
        /* The kept chunk's frames reach the decoder from the carry: the input frame count takes them as they do. */
        if (stream->device_frames != counted + 4U) {
            DSD_FPRINTF(stderr, "a read from the carry counted %llu input frames (expected 4)\n",
                        (unsigned long long)(stream->device_frames - counted));
        }
        assert(stream->device_frames == counted + 4U);
        /* A read the carry starts and the device fails returns nothing: nothing of it counts. */
        const size_t left = audio_input_carry_left(stream->input_carry);
        static int16_t more[512];
        assert(left > 0U && left + 4U <= sizeof more / sizeof more[0]);
        const uint64_t before = stream->device_frames;
        g.read_result_pending = 1;
        g.read_result = AAUDIO_ERROR_INTERNAL;
        assert(dsd_audio_read(stream, more, left + 4U) == -1);
        if (stream->device_frames != before) {
            DSD_FPRINTF(stderr, "a failed read counted %llu input frames (expected 0)\n",
                        (unsigned long long)(stream->device_frames - before));
        }
        assert(stream->device_frames == before);
        /* Nor does a device read that returned some frames before the next failed. */
        while (audio_input_carry_left(stream->input_carry) > 0U) {
            assert(dsd_audio_read(stream, more, 1U) == 1);
        }
        const uint64_t short_before = stream->device_frames;
        g.read_frame_limit = 2;
        g.read_result_pending = 1;
        g.read_result_delay = 1;
        g.read_result = AAUDIO_ERROR_INTERNAL;
        assert(dsd_audio_read(stream, more, 4U) == -1);
        g.read_frame_limit = 0;
        g.read_result_delay = 0;
        if (stream->device_frames != short_before) {
            DSD_FPRINTF(stderr, "a read that failed after a short one counted %llu input frames (expected 0)\n",
                        (unsigned long long)(stream->device_frames - short_before));
        }
        assert(stream->device_frames == short_before);
        if (dropped != 256 || got != 4 || next[0] != 20000) {
            DSD_FPRINTF(stderr,
                        "an uncounted overrun's discard dropped %d frames, next %d (expected 256, then 20000)\n",
                        dropped, (int)next[0]);
        }
        assert(dropped == 256 && got == 4);
        for (int i = 0; i < 4; i++) {
            assert(next[i] == (int16_t)(20000 + i));
        }
    }
    dsd_audio_close(stream);

    /* Issue #834: memory runs out once the device overran: the overrun's chunk is still kept, in the buffer the
       discard reserved before it read anything. With no memory for that buffer the discard reads nothing. */
    reset_fakes();
    g.device_rate = 48000;
    g.device_channels = 1;
    stream = dsd_audio_open_input(&params);
    assert(stream != NULL);
    g.frames_read_step = 0;
    g.frames_written = 4800;
    g.frames_read = 0;
    g.input_numbered = 1;
    g.input_next = 0;
    g.overrun_at_read = 2;
    g.overrun_next = 20000;
    g.overrun_runs_out_of_memory = 1;
    {
        const int dropped = dsd_audio_discard_input(stream, g.now_ns);
        g_backend_alloc_fails = 0;
        int16_t next = 0;
        const int got = dsd_audio_read(stream, &next, 1);
        if (dropped != 256 || got != 1 || next != 20000) {
            DSD_FPRINTF(stderr,
                        "an overrun's discard out of memory dropped %d frames, next %d (expected 256, then 20000)\n",
                        dropped, (int)next);
        }
        assert(dropped == 256 && got == 1 && next == 20000);
        const int64_t taken = g.input_frames_taken;
        g_backend_alloc_fails = 1;
        assert(dsd_audio_discard_input(stream, g.now_ns) == -1);
        g_backend_alloc_fails = 0;
        assert(g.input_frames_taken == taken);
    }
    dsd_audio_close(stream);

    /* Input is never resampled: a mismatched grant is a clean failure. */
    reset_fakes();
    g.device_rate = 44100;
    g.device_channels = 1;
    assert(dsd_audio_open_input(&params) == NULL);
    assert(g.open_calls == 1); /* no unspecified-rate retry for capture */
    assert(strcmp(dsd_audio_get_error(), "AAudio granted an unusable rate/channel combination") == 0);
}

/*
 * Capture survives a route change whose first reopen attempt fails.
 *
 * The reopen used to be a single inline attempt: if the device was still
 * mid-transition the handle stayed NULL for good, and every later read failed the
 * argument guard rather than retrying, reporting "Invalid arguments" for a stream
 * that was merely disconnected. Input now shares the output backoff.
 */
static void
test_input_reopen_recovery(void) {
    dsd_audio_params params = valid_params(8000, 1);
    int16_t buffer[4] = {0};

    /* A route change with the device available again recovers inline, costing
     * nothing but the samples already lost. */
    reset_fakes();
    g.device_rate = 8000;
    g.device_channels = 1;
    dsd_audio_stream* stream = dsd_audio_open_input(&params);
    assert(stream != NULL);
    assert(dsd_audio_read(stream, buffer, 4) == 4);
    assert(stream->recovery_streak == 0);

    g.read_result_pending = 1;
    g.read_result = AAUDIO_ERROR_DISCONNECTED;
    assert(dsd_audio_read(stream, buffer, 4) == 4);
    assert(stream->handle != NULL);
    assert(g.open_calls == 2);
    assert(stream->reopen_count == 1);

    /* A device still in transition leaves the reopen owed rather than abandoning
     * the stream, and says so. */
    g.read_result_pending = 1;
    g.read_result = AAUDIO_ERROR_DISCONNECTED;
    g.open_result = AAUDIO_ERROR_INVALID_STATE;
    assert(dsd_audio_read(stream, buffer, 4) == -1);
    assert(stream->handle == NULL);
    assert(strcmp(dsd_audio_get_error(), "AAUDIO_ERROR_DISCONNECTED") == 0);
    assert(stream->reopen_not_before_ns == g.now_ns + (uint64_t)DSD_AAUDIO_REOPEN_BACKOFF_MS * 1000000ULL);

    /* Reads during the backoff report the disconnect; they do not hammer the device
     * with an open per call, however many of them there are. */
    const int open_calls_during_backoff = g.open_calls;
    for (int i = 0; i < 64; i++) {
        assert(dsd_audio_read(stream, buffer, 4) == -1);
        assert(strcmp(dsd_audio_get_error(), "AAudio input stream is disconnected") == 0);
    }
    assert(g.open_calls == open_calls_during_backoff);

    /* Once the route settles and the backoff elapses, capture comes back on its own —
     * no reopen from the caller, and no restart of the session. */
    g.open_result = AAUDIO_OK;
    g.now_ns = stream->reopen_not_before_ns;
    assert(dsd_audio_read(stream, buffer, 4) == 4);
    assert(stream->handle != NULL);
    dsd_audio_close(stream);
}

/*
 * A held read (dsd_audio_read_held(), the hunt's read that never waits) that brings frames clears the recovery streak,
 * as a blocking read does: a hunt that reads only through it after a route change otherwise left the streak up, and the
 * next unrelated disconnect waited out the backoff though the device was ready. An empty poll proves nothing and
 * leaves the streak.
 */
static void
test_held_read_clears_the_recovery_streak(void) {
    dsd_audio_params params = valid_params(8000, 1);
    int16_t buffer[4] = {0};
    reset_fakes();
    g.device_rate = 8000;
    g.device_channels = 1;
    dsd_audio_stream* stream = dsd_audio_open_input(&params);
    assert(stream != NULL);
    g.read_result_pending = 1;
    g.read_result = AAUDIO_ERROR_DISCONNECTED;
    assert(dsd_audio_read_held(stream, buffer, 4, 0) == 0);
    g.read_result_pending = 1;
    g.read_result = AAUDIO_OK;                              /* nothing held yet on the reopened stream */
    assert(dsd_audio_read_held(stream, buffer, 4, 1) == 0); /* reopened */
    assert(stream->recovery_streak == 1);

    g.read_result_pending = 1;
    g.read_result = AAUDIO_OK; /* nothing held */
    assert(dsd_audio_read_held(stream, buffer, 4, 0) == 0);
    assert(stream->recovery_streak == 1);

    assert(dsd_audio_read_held(stream, buffer, 4, 0) == 4);
    assert(stream->recovery_streak == 0);
    dsd_audio_close(stream);
}

/*
 * The held read is the hunt's probe, which must never wait: a route disconnect it meets only notes the teardown owed,
 * and it holds nothing until the device is back. Neither the old stream's teardown nor the reopen (both synchronous
 * calls into the audio service, which can stall during a route change) runs inside it: the waiting read does that
 * (a held read that may recover), and so does a blocking read.
 */
static void
test_held_read_never_reopens_the_device(void) {
    dsd_audio_params params = valid_params(8000, 1);
    int16_t buffer[4] = {0};
    reset_fakes();
    g.device_rate = 8000;
    g.device_channels = 1;
    dsd_audio_stream* stream = dsd_audio_open_input(&params);
    assert(stream != NULL);
    const int opens = g.open_calls;
    const int closes = g.close_calls;
    g.read_result_pending = 1;
    g.read_result = AAUDIO_ERROR_DISCONNECTED;
    assert(dsd_audio_read_held(stream, buffer, 4, 0) == 0);
    assert(dsd_audio_read_held(stream, buffer, 4, 0) == 0); /* owed, still held off */
    assert(g.open_calls == opens && g.close_calls == closes);
    assert(dsd_audio_read_held(stream, buffer, 4, 1) == 4); /* a waiting read: torn down, reopened, read */
    assert(g.close_calls == closes + 1 && g.open_calls == opens + 1);

    /* A blocking read pays a teardown the held read left owed, as its own disconnect would. */
    g.read_result_pending = 1;
    g.read_result = AAUDIO_ERROR_DISCONNECTED;
    assert(dsd_audio_read_held(stream, buffer, 4, 0) == 0);
    assert(dsd_audio_read(stream, buffer, 4) == 4);
    assert(g.open_calls == opens + 2);
    dsd_audio_close(stream);
}

/*
 * A frame count that would wrap the sample count is refused, not truncated.
 *
 * Every other size in the backend goes through size_mul_nonzero(); this one used to
 * be a bare multiplication, so a wrapped count would slip under the ring capacity
 * check and size a copy from a buffer the caller never sized that way.
 */
static void
test_write_rejects_overflowing_frame_count(void) {
    dsd_audio_params params = valid_params(8000, 2);
    int16_t frames[4] = {1, 2, 3, 4};

    reset_fakes();
    dsd_audio_stream* stream = dsd_audio_open_output(&params);
    assert(stream != NULL);
    stream->use_async = 1; /* the guarded path is the async ring write */

    assert(dsd_audio_write(stream, frames, SIZE_MAX / 2U + 1U) == -1);
    assert(strcmp(dsd_audio_get_error(), "Frame count overflows the sample count") == 0);
    assert(stream->in_samples == 0);

    /* Nothing to write stays a no-op rather than becoming that error. */
    assert(dsd_audio_write(stream, frames, 0) == 0);

    stream->use_async = 0;
    dsd_audio_close(stream);
}

static void
test_drain_paths(void) {
    dsd_audio_params params = valid_params(8000, 2);
    int16_t frames[4] = {1, 2, 3, 4};

    reset_fakes();
    dsd_audio_stream* stream = dsd_audio_open_output(&params);
    assert(stream != NULL);
    assert(dsd_audio_write(stream, frames, 2) == 2);
    assert(dsd_audio_drain(stream) == 0);

    /* The device never catches up: drain gives up instead of hanging. */
    g.frames_read_step = 0;
    assert(dsd_audio_write(stream, frames, 2) == 2);
    assert(dsd_audio_drain(stream) == -1);
    assert(strcmp(dsd_audio_get_error(), "AAudio output drain timed out") == 0);

    /* A device-side error during drain is surfaced. */
    g.frames_read_error = 1;
    assert(dsd_audio_drain(stream) == -1);
    assert(strcmp(dsd_audio_get_error(), "AAUDIO_ERROR_INVALID_STATE") == 0);
    g.frames_read_error = 0;

    dsd_audio_close(stream);
    assert(dsd_audio_drain(NULL) == -1);
}

static void
test_async_output_setup_and_pump(void) {
    dsd_audio_params params = valid_params(8000, 2);
    int16_t frames[8] = {1, 2, 3, 4, 5, 6, 7, 8};

    reset_fakes();
    params.async_output = 1;
    dsd_audio_stream* stream = dsd_audio_open_output(&params);
    assert(stream != NULL);
    assert(stream->use_async == 1);
    assert(g.thread_create_calls == 1);
    assert(stream->chunk_frames == 160);
    assert(stream->chunk_samples == 320);
    assert(stream->ring != NULL && stream->ring_samples_capacity >= 2560);

    /* Async writes queue into the ring; the pump owns the device. */
    assert(dsd_audio_write(stream, frames, 4) == 4);
    assert(stream->ring_samples_count == 8);
    assert(g.write_calls == 0);

    /* Pump body: a short ring conceals the tail and still writes a full chunk. */
    aaudio_output_prepare_chunk_locked(stream, 0);
    assert(stream->ring_samples_count == 0);
    assert(stream->underruns == 1);
    assert(aaudio_output_write_chunk(stream) == 0);
    assert(g.write_calls == 1);
    assert(g.captured_samples == stream->chunk_samples);

    /* A device error recycles the stream; the pump keeps running. */
    g.write_result_pending = 1;
    g.write_result = AAUDIO_ERROR_INTERNAL;
    assert(aaudio_output_write_chunk(stream) == 0);
    assert(stream->stop == 0);
    assert(stream->handle == NULL);
    assert(stream->device_drops == stream->chunk_samples);

    /* wait_for_work reports a stop request to the pump loop. */
    stream->stop = 1;
    assert(aaudio_output_wait_for_work_locked(stream) == -1);
    stream->stop = 0;
    ring_write_samples(stream, frames, 8);
    assert(aaudio_output_wait_for_work_locked(stream) == 0);

    stream->stop = 1;
    dsd_audio_close(stream);
    assert(g.thread_join_calls == 1);
}

/*
 * An empty ring is not a starvation while the device still holds audio. The pump
 * must wait for real audio instead of queueing concealment ahead of it, and only
 * conceal once the device is down to DSD_AAUDIO_CONCEAL_LOW_WATER_MS.
 */
static void
test_pump_waits_while_device_is_buffered(void) {
    dsd_audio_params params = valid_params(8000, 2);

    reset_fakes();
    params.async_output = 1;
    dsd_audio_stream* stream = dsd_audio_open_output(&params);
    assert(stream != NULL);

    /* Something has played, so concealment is available. */
    stream->conceal_inited = 1;
    stream->conceal_has_good = 1;
    stream->priming = 0;
    assert(stream->ring_samples_count == 0);

    /* Device holds 1000 ms; each wait plays one 20 ms chunk. */
    g.frames_read_step = 0;
    g.frames_written = 8000;
    g.frames_read = 0;
    g.frames_played_per_wait = 160;
    g.cond_timedwait_calls = 0;
    g.queries_under_mutex = 0;

    /* Entered the way the pump enters it, so the mutex bookkeeping is faithful. */
    dsd_mutex_lock(&stream->mu);
    assert(aaudio_output_wait_for_work_locked(stream) == 1);
    dsd_mutex_unlock(&stream->mu);
    assert(g.mutex_depth == 0);

    /* It concealed only once the queue fell under the low-water mark (80 ms =
     * 640 frames), i.e. after roughly (8000 - 640) / 160 waits -- not on the
     * first timeout the way an empty ring alone would have triggered. */
    assert(g.cond_timedwait_calls > 40);
    assert(g.frames_written - g.frames_read < 640);

    /* Every one of those queue reads dropped the ring mutex first: holding it
     * across an AAudio call puts AAudio's lock on the decoder's write path. */
    assert(g.queries_under_mutex == 0);

    /* A gap must not put the pump back into priming: on a real-time feed that
     * withholds output from a device that is already low. */
    assert(stream->priming == 0);

    stream->stop = 1;
    dsd_audio_close(stream);
}

/* With the device already dry, concealment is the right answer immediately. */
static void
test_pump_conceals_when_device_is_dry(void) {
    dsd_audio_params params = valid_params(8000, 2);

    reset_fakes();
    params.async_output = 1;
    dsd_audio_stream* stream = dsd_audio_open_output(&params);
    assert(stream != NULL);

    stream->conceal_inited = 1;
    stream->conceal_has_good = 1;
    stream->priming = 0;

    g.frames_read_step = 0;
    g.frames_written = 4096;
    g.frames_read = 4096; /* nothing queued */
    g.frames_played_per_wait = 0;
    g.cond_timedwait_calls = 0;
    g.queries_under_mutex = 0;

    dsd_mutex_lock(&stream->mu);
    assert(aaudio_output_wait_for_work_locked(stream) == 1);
    dsd_mutex_unlock(&stream->mu);

    assert(g.cond_timedwait_calls == 1);
    assert(g.mutex_depth == 0);
    assert(g.queries_under_mutex == 0);

    stream->stop = 1;
    dsd_audio_close(stream);
}

/*
 * Overflowing the ring drops both the audio already queued and the head of the
 * incoming buffer that will not fit. Counting only the former understated the
 * loss in exactly the case the counter exists to expose.
 */
static void
test_ring_overflow_drop_accounting(void) {
    dsd_audio_params params = valid_params(8000, 2);
    int16_t seed[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    static int16_t oversized[20000];

    reset_fakes();
    params.async_output = 1;
    dsd_audio_stream* stream = dsd_audio_open_output(&params);
    assert(stream != NULL);

    const size_t capacity = stream->ring_samples_capacity;
    assert(capacity > 0U && capacity < sizeof oversized / sizeof oversized[0]);

    /* Queue a little first, so the pre-existing ring content is also a drop. */
    assert(dsd_audio_write(stream, seed, 4) == 4);
    assert(stream->ring_samples_count == 8U);
    assert(stream->drops == 0U);

    /* One write strictly larger than the ring: only the newest window survives. */
    const size_t frames = (capacity / 2U) + 100U;
    const size_t samples = frames * 2U;
    for (size_t i = 0; i < samples; i++) {
        oversized[i] = (int16_t)((i & 0x7FFFU) | 1U);
    }
    assert(dsd_audio_write(stream, oversized, frames) == (int)frames);

    assert(stream->ring_samples_count == capacity);
    assert(stream->drops == 8U + (samples - capacity));
    /* The tail of the buffer is what was kept, not the head. */
    assert(stream->ring[(stream->ring_samples_tail + capacity - 1U) % capacity] == oversized[samples - 1U]);

    /* A write into a full ring drops exactly the shortfall, as before. */
    const uint64_t drops_before = stream->drops;
    assert(dsd_audio_write(stream, seed, 4) == 4);
    assert(stream->ring_samples_count == capacity);
    assert(stream->drops == drops_before + 8U);

    /* in_samples counts what the decoder handed over, overflow included. */
    assert(stream->in_samples == 8U + samples + 8U);

    stream->stop = 1;
    dsd_audio_close(stream);
}

/* Concealment landing while the decoder is still producing is the audible
 * failure, and is counted apart from ordinary idle-time padding. */
static void
test_underrun_classification(void) {
    dsd_audio_params params = valid_params(8000, 2);
    int16_t frames[8] = {1, 2, 3, 4, 5, 6, 7, 8};

    reset_fakes();
    params.async_output = 1;
    dsd_audio_stream* stream = dsd_audio_open_output(&params);
    assert(stream != NULL);

    /* Idle: no decoder write has ever happened, so nothing is mid-speech. */
    aaudio_output_prepare_chunk_locked(stream, 1);
    assert(stream->underruns == 1);
    assert(stream->underruns_partial == 0);
    assert(stream->underruns_midspeech == 0);

    /* A partial chunk is a fragment of real audio padded with concealment. */
    assert(dsd_audio_write(stream, frames, 4) == 4);
    assert(stream->in_samples == 8);
    aaudio_output_prepare_chunk_locked(stream, 0);
    assert(stream->underruns == 2);
    assert(stream->underruns_partial == 1);
    /* The write above was just now, so this one landed inside speech. */
    assert(stream->underruns_midspeech == 1);

    stream->stop = 1;
    dsd_audio_close(stream);
}

/*
 * Concealment covers a gap inside a call, not the silence after one. Left unbounded
 * it ran forever: with the decoder idle the ring stays empty and the device stays
 * below the low-water mark, so the pump topped it up every chunk period for the whole
 * idle stretch and the audio device never reached standby -- on a scanner, most of
 * the session. The run is capped instead, after which the pump takes its untimed wait
 * and the device is allowed to fall silent.
 */
static void
test_conceal_run_is_bounded_and_reprimes(void) {
    dsd_audio_params params = valid_params(8000, 2);
    int16_t frames[8] = {1, 2, 3, 4, 5, 6, 7, 8};

    reset_fakes();
    params.async_output = 1;
    dsd_audio_stream* stream = dsd_audio_open_output(&params);
    assert(stream != NULL);

    stream->conceal_inited = 1;
    stream->conceal_has_good = 1;
    stream->priming = 0;

    /* Device permanently dry, so every classification that can conceal, will. */
    g.frames_read_step = 0;
    g.frames_written = 4096;
    g.frames_read = 4096;
    g.frames_played_per_wait = 0;

    /* One short of the cap: still concealing, and still no cushion pending. */
    for (int i = 0; i < DSD_AAUDIO_CONCEAL_MAX_CHUNKS - 1; i++) {
        dsd_mutex_lock(&stream->mu);
        assert(aaudio_output_wait_for_work_locked(stream) == 1);
        dsd_mutex_unlock(&stream->mu);
        aaudio_output_prepare_chunk_locked(stream, 1);
    }
    assert(stream->conceal_run == DSD_AAUDIO_CONCEAL_MAX_CHUNKS - 1);
    assert(stream->priming == 0);

    /* The chunk that reaches the cap is the last one padded, and it arms the cushion
     * so the next transmission still starts with runway behind it. */
    dsd_mutex_lock(&stream->mu);
    assert(aaudio_output_wait_for_work_locked(stream) == 1);
    dsd_mutex_unlock(&stream->mu);
    aaudio_output_prepare_chunk_locked(stream, 1);
    assert(stream->conceal_run == DSD_AAUDIO_CONCEAL_MAX_CHUNKS);
    assert(stream->priming == 1);

    /* Past the cap the pump must stop asking the device anything at all: an idle
     * stream has no decision left to make, and the getters take the device's lock. */
    const uint64_t underruns_at_cap = stream->underruns;
    g.frames_written = 8192;
    g.frames_read = 8192;
    dsd_mutex_lock(&stream->mu);
    assert(aaudio_output_conceal_available_locked(stream) == 0);
    assert(aaudio_output_sample_starvation_locked(stream) == 0);
    assert(aaudio_output_classify_wait_locked(stream, 0, 1) == AAUDIO_WAIT_CONTINUE);
    dsd_mutex_unlock(&stream->mu);
    assert(stream->underruns == underruns_at_cap);

    /* Real audio means the decoder is producing again: the budget comes back, so a
     * genuine mid-call gap is still covered. */
    assert(dsd_audio_write(stream, frames, 4) == 4);
    aaudio_output_prepare_chunk_locked(stream, 0);
    assert(stream->conceal_run == 0);
    dsd_mutex_lock(&stream->mu);
    assert(aaudio_output_conceal_available_locked(stream) == 1);
    dsd_mutex_unlock(&stream->mu);

    stream->stop = 1;
    dsd_audio_close(stream);
}

/*
 * aaudio_map_frame() must always write the output slot it is handed. The conversion
 * buffer comes from realloc(), which does not zero, so a frame the mapper skipped is
 * a frame of uninitialized heap sent to the device. It used to clamp the source width
 * defensively but trust the output width, so a non-positive one fell through both the
 * downmix and the copy loop and returned having written nothing.
 */
static void
test_map_frame_always_writes_its_slot(void) {
    static const int k_widths[] = {-1, 0, 1, 2, 3, 99};
    const int16_t stereo[2] = {1000, -1000};

    for (size_t i = 0; i < sizeof k_widths / sizeof k_widths[0]; i++) {
        for (size_t j = 0; j < sizeof k_widths / sizeof k_widths[0]; j++) {
            int16_t out[DSD_AAUDIO_MAX_CONV_CHANNELS];
            out[0] = 0x5A5A;
            aaudio_map_frame(stereo, k_widths[i], out, k_widths[j]);
            assert(out[0] != 0x5A5A);
        }
    }

    /* And the layouts that actually occur still map the way they always did. */
    int16_t downmixed = 0;
    aaudio_map_frame(stereo, 2, &downmixed, 1);
    assert(downmixed == 0);

    int16_t upmixed[2] = {0, 0};
    const int16_t mono = 777;
    aaudio_map_frame(&mono, 1, upmixed, 2);
    assert(upmixed[0] == 777 && upmixed[1] == 777);
}

/*
 * The conversion buffer has to hold whatever the conversion loop can emit, for any
 * buffer size a caller may hand to dsd_audio_write(). The loop advances by a Q16 step
 * truncated *down*, so it emits slightly more frames than the exact rate ratio, and
 * that surplus grows with the input length -- a fixed slack over the ideal count is
 * outgrown past a few thousand frames, after which the tail of the buffer was silently
 * dropped and the carried phase reset to zero. The async pump only passes 20 ms chunks,
 * but synchronous mode passes the caller's buffer straight through.
 */
static void
test_convert_capacity_covers_long_buffers(void) {
    static const size_t k_sizes[] = {1U, 7U, 160U, 960U, 2730U, 2731U, 8000U, 48000U};
    dsd_audio_params params = valid_params(8000, 1);

    reset_fakes();
    g.reject_explicit_rate = 1;
    g.device_rate = 48000;
    g.device_channels = 1;

    dsd_audio_stream* stream = dsd_audio_open_output(&params);
    assert(stream != NULL);
    assert(stream->needs_convert == 1);

    for (size_t i = 0; i < sizeof k_sizes / sizeof k_sizes[0]; i++) {
        const size_t src_frames = k_sizes[i];

        /* Derived here rather than taken from the function under test: starting from
         * a zero phase the loop runs while phase < src_frames << 16, advancing by the
         * truncated step, so this is exactly how many frames it emits. A capacity
         * that does not cover it is one that truncates the input. */
        const uint64_t span = (uint64_t)src_frames << 16;
        const uint64_t step = (uint64_t)stream->resample_step_q16;
        const size_t required = (size_t)((span + step - 1U) / step);

        const size_t capacity = aaudio_convert_capacity(stream, src_frames);
        assert(capacity >= required);

        int16_t* src = calloc(src_frames, sizeof(int16_t));
        /* One frame of headroom past the reported capacity: a converter that ran
         * over its budget would corrupt it, and the sentinel below would catch that
         * rather than the overrun landing outside the allocation. */
        int16_t* dst = calloc(capacity + 1U, sizeof(int16_t));
        assert(src != NULL && dst != NULL);
        dst[capacity] = 0x5A5A;
        src[src_frames - 1U] = 4242; /* a tail that a truncated pass would not reach */

        aaudio_reset_resampler(stream);
        const size_t produced = aaudio_convert_frames(stream, src, src_frames, dst, capacity);

        assert(produced == required);
        assert(dst[capacity] == 0x5A5A);
        /* The last input frame made it into the output, so nothing was dropped. */
        assert(dst[produced - 1U] != 0);

        /* The whole input span was consumed: the pass ended by running past the end
         * of the input, leaving a carry below one step, not by hitting the capacity. */
        assert(stream->resample_phase_q16 < stream->resample_step_q16);

        /* And the rate stays honest: 8 kHz into 48 kHz is six device frames per
         * source frame. The truncated step runs a hair fast by a margin that grows
         * with the buffer (~0.006%), which is precisely why the capacity cannot be a
         * fixed slack over the ideal count. */
        const size_t ideal = src_frames * 6U;
        assert(produced >= ideal);
        assert(produced <= ideal + (ideal / 1000U) + 1U);

        free(src);
        free(dst);
    }

    dsd_audio_close(stream);
}

/*
 * The playback cushion is built once, at stream start. Clearing `priming` only when
 * the ring actually reached prime_samples left it set when a short tail was released
 * by DSD_AAUDIO_PRIME_FLUSH_MS instead -- so the *next* burst waited out the same
 * 200 ms, and on a channel whose first transmission is shorter than the cushion, so
 * did every burst after it.
 */
static void
test_prime_flush_ends_priming(void) {
    dsd_audio_params params = valid_params(8000, 2);

    reset_fakes();
    params.async_output = 1;
    dsd_audio_stream* stream = dsd_audio_open_output(&params);
    assert(stream != NULL);
    assert(stream->priming == 1);

    /* A burst far shorter than the cushion, and nothing to conceal with, so the only
     * way out of the wait is the prime flush. */
    assert(stream->prime_samples > 8U);
    stream->conceal_inited = 0;
    stream->conceal_has_good = 0;
    ring_write_samples(stream, (const int16_t[]){1, 1, 1, 1, 1, 1, 1, 1}, 8);
    g.cond_timedwait_calls = 0;

    dsd_mutex_lock(&stream->mu);
    assert(aaudio_output_wait_for_work_locked(stream) == 0);
    dsd_mutex_unlock(&stream->mu);

    /* It did wait out the flush window rather than breaking out early... */
    assert(g.cond_timedwait_calls >= DSD_AAUDIO_PRIME_FLUSH_MS / DSD_AAUDIO_OUTPUT_CHUNK_MS);
    /* ...and the cushion is done, even though the ring never reached prime_samples. */
    assert(stream->ring_samples_count < stream->prime_samples);
    assert(stream->priming == 0);

    /* So the next equally short burst goes out on the first pass, with no wait. */
    ring_write_samples(stream, (const int16_t[]){2, 2, 2, 2}, 4);
    g.cond_timedwait_calls = 0;
    dsd_mutex_lock(&stream->mu);
    assert(aaudio_output_wait_for_work_locked(stream) == 0);
    dsd_mutex_unlock(&stream->mu);
    assert(g.cond_timedwait_calls == 0);

    stream->stop = 1;
    dsd_audio_close(stream);
}

static void
test_api_guards(void) {
    dsd_audio_params params = valid_params(8000, 2);
    dsd_audio_device inputs[4];
    dsd_audio_device outputs[4];

    reset_fakes();
    assert(strcmp(dsd_audio_backend_name(), "aaudio") == 0);
    assert(dsd_audio_init() == 0);
    assert(dsd_audio_init() == 0);
    dsd_audio_cleanup();
    assert(dsd_audio_init() == 0);

    assert(dsd_audio_open_output(NULL) == NULL);
    assert(strcmp(dsd_audio_get_error(), "NULL parameters") == 0);

    params.sample_rate = 0;
    assert(dsd_audio_open_output(&params) == NULL);
    assert(strcmp(dsd_audio_get_error(), "Invalid sample rate") == 0);

    params = valid_params(8000, 0);
    assert(dsd_audio_open_input(&params) == NULL);
    assert(strcmp(dsd_audio_get_error(), "Invalid channel count") == 0);

    assert(dsd_audio_read(NULL, NULL, 4) == -1);
    assert(dsd_audio_write(NULL, NULL, 4) == -1);
    dsd_audio_close(NULL);

    assert(dsd_audio_enumerate_devices(inputs, outputs, 0) == -1);
    assert(dsd_audio_enumerate_devices(inputs, outputs, 4) == 0);
    assert(inputs[0].initialized == 1 && inputs[0].is_input == 1);
    assert(outputs[0].initialized == 1 && outputs[0].is_output == 1);
    assert(inputs[1].initialized == 0);
    assert(dsd_audio_list_devices() == 0);

    /* Reading an output stream (and writing an input one) is refused. */
    reset_fakes();
    dsd_audio_params output_params = valid_params(8000, 2);
    dsd_audio_stream* stream = dsd_audio_open_output(&output_params);
    assert(stream != NULL);
    int16_t buffer[4] = {0};
    assert(dsd_audio_read(stream, buffer, 2) == -1);
    assert(strcmp(dsd_audio_get_error(), "Cannot read from output stream") == 0);
    dsd_audio_close(stream);

    /* Issue #947: AAudio reports no per-stream loss count (it reopens a disconnected input behind the handle). */
    reset_fakes();
    g.device_rate = 8000;
    g.device_channels = 1;
    dsd_audio_params input_params = valid_params(8000, 1);
    stream = dsd_audio_open_input(&input_params);
    assert(stream != NULL);
    uint64_t losses = 7U;
    assert(dsd_audio_input_loss_count(stream, &losses) == -1 && losses == 0U);
    dsd_audio_close(stream);

    /* Issue #947: AAudio follows the route Android chooses, so an exact-device input is refused. exact_device is input
       only: an output open ignores it, as on every backend. */
    reset_fakes();
    input_params.exact_device = 1;
    assert(dsd_audio_open_input(&input_params) == NULL);
    assert(strcmp(dsd_audio_get_error(), "AAudio cannot open an exact device") == 0);
    reset_fakes();
    dsd_audio_params exact_output = valid_params(8000, 2);
    exact_output.exact_device = 1;
    stream = dsd_audio_open_output(&exact_output);
    assert(stream != NULL);
    dsd_audio_close(stream);
}

/* Issue #834: the frames a device discard keeps are the time since the mark at the stream's rate, saturated only at the
   frames held: a buffer that holds 12 s, all captured after the mark, keeps all 12 s (no fixed time cut short of it),
   and the longest time counts without overflow. */
static void
test_keep_frames_saturate_at_the_limit_only(void) {
    const uint64_t kept = audio_input_keep_frames(12000000000ULL, 48000, 600000U);
    if (kept != 576000U) {
        DSD_FPRINTF(stderr, "12 s at 48 kHz of 600000 frames held keeps %llu (want 576000)\n",
                    (unsigned long long)kept);
    }
    assert(kept == 576000U);
    assert(audio_input_keep_frames(UINT64_MAX, 48000, 700000U) == 700000U);
    assert(audio_input_keep_frames(UINT64_MAX, 192000, UINT64_MAX) == 3541774862152234ULL); /* no overflow */
    assert(audio_input_keep_frames(1U, 48000, 10U) == 1U);                                  /* rounded up */
    assert(audio_input_keep_frames(0U, 48000, 10U) == 0U);
    assert(audio_input_keep_frames(1000000000ULL, 0, 10U) == 0U);
}

int
main(void) {
    test_keep_frames_saturate_at_the_limit_only();
    test_size_and_ring_helpers();
    test_open_output_native_format();
    test_output_buffer_size_clamped_to_capacity();
    test_open_output_rate_fallback();
    test_open_output_rate_fallback_requests_capacity();
    test_channel_conversion();
    test_write_recovery_paths();
    test_partial_write_does_not_clear_the_backoff();
    test_open_failure_paths();
    test_input_stream();
    test_input_reopen_recovery();
    test_held_read_clears_the_recovery_streak();
    test_held_read_never_reopens_the_device();
    test_write_rejects_overflowing_frame_count();
    test_drain_paths();
    test_async_output_setup_and_pump();
    test_pump_waits_while_device_is_buffered();
    test_pump_conceals_when_device_is_dry();
    test_conceal_run_is_bounded_and_reprimes();
    test_device_drop_accounting_while_converting();
    test_map_frame_always_writes_its_slot();
    test_convert_capacity_covers_long_buffers();
    test_prime_flush_ends_priming();
    test_ring_overflow_drop_accounting();
    test_underrun_classification();
    test_api_guards();
    return 0;
}

// NOLINTEND(bugprone-suspicious-include)

int32_t
AAudioStream_getDeviceId(AAudioStream* stream) {
    (void)stream;
    return 42;
}
