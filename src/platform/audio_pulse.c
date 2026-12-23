// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2025 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief PulseAudio backend implementation for the audio abstraction layer.
 *
 * This file provides the PulseAudio implementation of the cross-platform
 * audio API defined in dsd-neo/platform/audio.h. It wraps the pa_simple API
 * for output, records input through a threaded-mainloop record stream
 * (audio_pulse_record.h), and uses the mainloop API for device enumeration.
 */

#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/string_utils.h>
#include <dsd-neo/platform/atomic_compat.h>
#include <dsd-neo/platform/audio.h>
#include <dsd-neo/platform/audio_concealment.h>
#include <dsd-neo/platform/env.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/platform/threading.h>
#include <dsd-neo/platform/timing.h>
#include <pulse/context.h>
#include <pulse/def.h>
#include <pulse/error.h>
#include <pulse/introspect.h>
#include <pulse/mainloop-api.h>
#include <pulse/mainloop.h>
#include <pulse/operation.h>
#include <pulse/sample.h>
#include <pulse/simple.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define DSD_NEO_AUDIO_BACKEND_PULSE 1
#include "audio_error_internal.h"
#include "audio_output_recovery.h"
#include "audio_pulse_record.h"
#include "audio_stream_internal.h"

#if DSD_PLATFORM_POSIX

/*============================================================================
 * Internal Types
 *============================================================================*/

/*============================================================================
 * Module State
 *============================================================================*/

static int s_initialized = 0;

/*============================================================================
 * Internal Helpers
 *============================================================================*/

static void
set_error_pa(int pa_errno) {
    set_error(pa_strerror(pa_errno));
}

static int
validate_stream_params(const dsd_audio_params* params) {
    if (!params) {
        set_error("NULL parameters");
        return 0;
    }
    if (params->sample_rate <= 0) {
        set_error("Invalid sample rate");
        return 0;
    }
    if (params->channels <= 0 || params->channels > UINT8_MAX) {
        set_error("Invalid channel count");
        return 0;
    }
    return 1;
}

static int
size_mul_nonzero(size_t a, size_t b, size_t* result) {
    if (!result) {
        return 0;
    }
    *result = 0;
    if (a == 0 || b == 0 || a > SIZE_MAX / b) {
        return 0;
    }
    *result = a * b;
    return 1;
}

/*============================================================================
 * Async Output Pump Helpers
 *============================================================================*/

#define DSD_PULSE_OUTPUT_TLENGTH_MS 125
#define DSD_PULSE_OUTPUT_PREBUF_MS  60
#define DSD_PULSE_OUTPUT_RING_MS    1000
#define DSD_PULSE_OUTPUT_CHUNK_MS   20
/* The longest a blocking drain waits. Longer than any device holds, a network speaker's two seconds included. */
#define DSD_PULSE_SYNC_DRAIN_MAX_NS 5000000000ULL

static uint32_t
ms_to_bytes(int sample_rate, int channels, int ms) {
    if (sample_rate <= 0 || channels <= 0 || ms <= 0) {
        return 0;
    }
    uint64_t bytes_per_sec = (uint64_t)sample_rate * (uint64_t)channels * (uint64_t)sizeof(int16_t);
    uint64_t bytes = (bytes_per_sec * (uint64_t)ms) / 1000U;
    if (bytes == 0) {
        bytes = (uint64_t)channels * sizeof(int16_t);
    }
    if (bytes > UINT32_MAX) {
        bytes = UINT32_MAX;
    }
    return (uint32_t)bytes;
}

static size_t
ms_to_frames(int sample_rate, int ms) {
    if (sample_rate <= 0 || ms <= 0) {
        return 0;
    }
    uint64_t frames = ((uint64_t)sample_rate * (uint64_t)ms) / 1000U;
    if (frames == 0) {
        frames = 1;
    }
    if (frames > SIZE_MAX) {
        frames = SIZE_MAX;
    }
    return (size_t)frames;
}

static size_t
calc_chunk_frames(int sample_rate) {
    size_t frames = ms_to_frames(sample_rate, DSD_PULSE_OUTPUT_CHUNK_MS);
    if (frames < 1) {
        frames = 1;
    }
    return frames;
}

static void
ring_drop_oldest(dsd_audio_stream* stream, size_t drop_samples) {
    if (!stream || !stream->ring || stream->ring_samples_capacity == 0 || drop_samples == 0) {
        return;
    }
    if (drop_samples > stream->ring_samples_count) {
        drop_samples = stream->ring_samples_count;
    }
    stream->ring_samples_head = (stream->ring_samples_head + drop_samples) % stream->ring_samples_capacity;
    stream->ring_samples_count -= drop_samples;
}

static void
ring_write_samples(dsd_audio_stream* stream, const int16_t* src, size_t samples) {
    if (!stream || !stream->ring || !src || stream->ring_samples_capacity == 0 || samples == 0) {
        return;
    }
    /* assumes sufficient free capacity */
    size_t cap = stream->ring_samples_capacity;
    size_t tail = stream->ring_samples_tail;
    size_t first = cap - tail;
    if (samples <= first) {
        DSD_MEMCPY(&stream->ring[tail], src, samples * sizeof(int16_t));
    } else {
        DSD_MEMCPY(&stream->ring[tail], src, first * sizeof(int16_t));
        DSD_MEMCPY(&stream->ring[0], src + first, (samples - first) * sizeof(int16_t));
    }
    stream->ring_samples_tail = (tail + samples) % cap;
    stream->ring_samples_count += samples;
}

static size_t
ring_read_samples(dsd_audio_stream* stream, int16_t* dst, size_t samples) {
    if (!stream || !stream->ring || !dst || stream->ring_samples_capacity == 0 || samples == 0) {
        return 0;
    }
    if (samples > stream->ring_samples_count) {
        samples = stream->ring_samples_count;
    }
    size_t cap = stream->ring_samples_capacity;
    size_t head = stream->ring_samples_head;
    size_t first = cap - head;
    if (samples <= first) {
        DSD_MEMCPY(dst, &stream->ring[head], samples * sizeof(int16_t));
    } else {
        DSD_MEMCPY(dst, &stream->ring[head], first * sizeof(int16_t));
        DSD_MEMCPY(dst + first, &stream->ring[0], (samples - first) * sizeof(int16_t));
    }
    stream->ring_samples_head = (head + samples) % cap;
    stream->ring_samples_count -= samples;
    return samples;
}

static void pulse_output_init_attr(const dsd_audio_params* params, pa_buffer_attr* attr);

/* Open the playback device with what the stream was opened with (dsd_audio_open_output() and every reopen). */
static pa_simple*
pulse_output_open_handle(const dsd_audio_stream* stream, int* err) {
    dsd_audio_params params;
    DSD_MEMSET(&params, 0, sizeof(params));
    params.sample_rate = stream->sample_rate;
    params.channels = stream->channels;
    params.start_at_once = stream->start_at_once;
    pa_buffer_attr attr;
    pulse_output_init_attr(&params, &attr);

    pa_sample_spec ss;
    ss.format = PA_SAMPLE_S16NE;
    ss.channels = (uint8_t)stream->channels;
    ss.rate = (uint32_t)stream->sample_rate;

    const char* dev = stream->has_device_name ? stream->device_name : NULL;
    return pa_simple_new(NULL, stream->app_name, PA_STREAM_PLAYBACK, dev, "Audio Output", &ss, NULL, &attr, err);
}

/* The pump's device write failed: close the device (only the pump touches it), drop what was queued for it, and owe a
   reopen. Writes fail until a reopened device takes one again. Called without the stream lock. */
static void
pulse_output_device_failed(dsd_audio_stream* stream, int pa_errno) {
    set_error_pa(pa_errno);
    pa_simple* dead = stream->handle;
    stream->handle = NULL;
    if (dead) {
        pa_simple_free(dead);
    }
    dsd_mutex_lock(&stream->mu);
    audio_recovery_note_device_failed(&stream->recovery, dsd_time_monotonic_ns(), pa_strerror(pa_errno));
    stream->drops += stream->ring_samples_count;
    stream->ring_samples_head = 0;
    stream->ring_samples_tail = 0;
    stream->ring_samples_count = 0;
    stream->conceal_has_good = 0;
    dsd_cond_broadcast(&stream->cv);
    dsd_mutex_unlock(&stream->mu);
}

static void
pulse_output_complete_drain_locked(dsd_audio_stream* stream, int drain_failed) {
    stream->drain_requested = 0;
    stream->drain_failed = drain_failed;
    stream->drain_completed = 1;
    dsd_cond_broadcast(&stream->cv);
}

/* While the device is down: sleep until a reopen is due, answering a drain at once (there is nothing to drain).
   Returns 0 when a reopen is due, -1 on stop. */
static int
pulse_output_wait_for_reopen_locked(dsd_audio_stream* stream) {
    while (!stream->stop) {
        if (stream->drain_requested) {
            pulse_output_complete_drain_locked(stream, 1);
            continue;
        }
        const uint64_t now = dsd_time_monotonic_ns();
        if (audio_recovery_reopen_due(&stream->recovery, now)) {
            return 0;
        }
        uint64_t wait_ms = (stream->recovery.retry_at_ns - now) / 1000000ULL + 1U;
        if (wait_ms > (uint64_t)DSD_AUDIO_RECOVERY_BACKOFF_MAX_MS) {
            wait_ms = DSD_AUDIO_RECOVERY_BACKOFF_MAX_MS;
        }
        (void)dsd_cond_timedwait(&stream->cv, &stream->mu, (unsigned int)wait_ms);
    }
    return -1;
}

/* Reopen the device from the pump. Called without the stream lock; pa_simple_new() may take a while. */
static void
pulse_output_try_reopen(dsd_audio_stream* stream) {
    int err = 0;
    pa_simple* handle = pulse_output_open_handle(stream, &err);
    if (!handle) {
        set_error_pa(err);
    }
    dsd_mutex_lock(&stream->mu);
    if (handle) {
        stream->handle = handle;
        audio_recovery_note_reopened(&stream->recovery);
    } else {
        audio_recovery_note_reopen_failed(&stream->recovery, dsd_time_monotonic_ns(), pa_strerror(err));
    }
    dsd_mutex_unlock(&stream->mu);
}

static void
pulse_output_note_write_ok(dsd_audio_stream* stream) {
    const uint64_t now = dsd_time_monotonic_ns();
    dsd_mutex_lock(&stream->mu);
    audio_recovery_note_write_ok(&stream->recovery, now);
    dsd_mutex_unlock(&stream->mu);
}

static int
pulse_output_wait_for_work_locked(dsd_audio_stream* stream) {
    int synthesize_underrun = 0;

    /* Sleep until we have audio to push or a control event (drain/stop).
     * Once a good chunk exists, timed waits let the pump bridge total
     * starvation with a few attenuated repeats instead of waiting until the
     * Pulse server underruns abruptly. */
    while (!stream->stop && !stream->drain_requested && stream->ring_samples_count == 0) {
        if (stream->conceal_inited && stream->conceal_has_good) {
            int ret = dsd_cond_timedwait(&stream->cv, &stream->mu, DSD_PULSE_OUTPUT_CHUNK_MS);
            if (ret != 0 && !stream->stop && !stream->drain_requested && stream->ring_samples_count == 0) {
                synthesize_underrun = 1;
                break;
            }
        } else {
            (void)dsd_cond_wait(&stream->cv, &stream->mu);
        }
    }

    if (stream->stop) {
        return -1;
    }

    return synthesize_underrun;
}

static int
pulse_output_handle_drain_locked(dsd_audio_stream* stream) {
    int drain_failed = 0;
    int err;

    /* Flush remaining queued audio without padding, then drain Pulse buffers. */
    while (!stream->stop && stream->ring_samples_count > 0) {
        size_t take = stream->ring_samples_count;
        if (take > stream->chunk_samples) {
            take = stream->chunk_samples;
        }
        (void)ring_read_samples(stream, stream->chunk, take);
        dsd_mutex_unlock(&stream->mu);

        err = 0;
        if (pa_simple_write(stream->handle, stream->chunk, take * sizeof(int16_t), &err) < 0) {
            pulse_output_device_failed(stream, err);
            dsd_mutex_lock(&stream->mu);
            pulse_output_complete_drain_locked(stream, 1);
            dsd_mutex_unlock(&stream->mu);
            return 0;
        }
        pulse_output_note_write_ok(stream);

        dsd_mutex_lock(&stream->mu);
    }

    if (!stream->stop) {
        dsd_mutex_unlock(&stream->mu);
        err = 0;
        if (pa_simple_drain(stream->handle, &err) < 0) {
            set_error_pa(err);
            drain_failed = 1;
        }
        dsd_mutex_lock(&stream->mu);
    }

    pulse_output_complete_drain_locked(stream, drain_failed);
    dsd_mutex_unlock(&stream->mu);
    return 0;
}

static void
pulse_output_prepare_chunk_locked(dsd_audio_stream* stream, int synthesize_underrun) {
    size_t take = stream->chunk_samples;
    if (synthesize_underrun) {
        take = 0;
    } else if (take > stream->ring_samples_count) {
        take = stream->ring_samples_count;
    }

    if (take > 0) {
        (void)ring_read_samples(stream, stream->chunk, take);
    }

    if (take < stream->chunk_samples) {
        stream->underruns++;
        if (stream->conceal_inited && stream->conceal_has_good) {
            size_t missing_frames = (stream->chunk_samples - take) / (size_t)stream->channels;
            size_t written = audio_conceal_on_underrun(&stream->conceal, stream->chunk + take, missing_frames);
            size_t written_samples = written * (size_t)stream->channels;
            if (written_samples < (stream->chunk_samples - take)) {
                DSD_MEMSET(stream->chunk + take + written_samples, 0,
                           (stream->chunk_samples - take - written_samples) * sizeof(int16_t));
            }
        } else {
            DSD_MEMSET(stream->chunk + take, 0, (stream->chunk_samples - take) * sizeof(int16_t));
        }
        return;
    }

    if (stream->conceal_inited) {
        audio_conceal_on_good_buffer(&stream->conceal, stream->chunk, stream->chunk_frames);
        stream->conceal_has_good = 1;
    }
}

static int
pulse_output_write_chunk(dsd_audio_stream* stream) {
    int err = 0;
    if (pa_simple_write(stream->handle, stream->chunk, stream->chunk_samples * sizeof(int16_t), &err) < 0) {
        pulse_output_device_failed(stream, err);
        return -1;
    }
    pulse_output_note_write_ok(stream);
    return 0;
}

/* One pass of the pump: reopen a device that is down once that is due, else feed the device one chunk or serve a
   drain. Returns -1 when the stream stops. */
static int
pulse_output_pump_step(dsd_audio_stream* stream) {
    dsd_mutex_lock(&stream->mu);
    if (stream->recovery.down) {
        const int due = pulse_output_wait_for_reopen_locked(stream);
        dsd_mutex_unlock(&stream->mu);
        if (due < 0) {
            return -1;
        }
        pulse_output_try_reopen(stream);
        return 0;
    }

    int synthesize_underrun = pulse_output_wait_for_work_locked(stream);
    if (synthesize_underrun < 0) {
        dsd_mutex_unlock(&stream->mu);
        return -1;
    }

    if (stream->drain_requested) {
        return pulse_output_handle_drain_locked(stream);
    }

    pulse_output_prepare_chunk_locked(stream, synthesize_underrun);
    dsd_mutex_unlock(&stream->mu);
    (void)pulse_output_write_chunk(stream);
    return 0;
}

static DSD_THREAD_RETURN_TYPE
pulse_output_pump_thread(void* arg) {
    dsd_audio_stream* stream = (dsd_audio_stream*)arg;
    if (!stream || !stream->handle) {
        DSD_THREAD_RETURN;
    }

    while (pulse_output_pump_step(stream) == 0) {}

    DSD_THREAD_RETURN;
}

/*============================================================================
 * Device Enumeration Callbacks
 *============================================================================*/

typedef struct {
    dsd_audio_device* devices;
    int max_count;
    int current;
} enum_context;

/* A device's index, name and description as the server lists them. A name longer than the longest one a stream can be
   opened by (DSD_AUDIO_DEVICE_NAME_MAX) is not copied, cut, as another device's name: the device is marked
   name_too_long, with an empty name. */
static void
pulse_enum_fill_device(dsd_audio_device* dev, uint32_t index, const char* name, const char* description) {
    dev->index = (int)index;
    dev->name[0] = '\0';
    dev->name_too_long = 0;
    if (name != NULL && strlen(name) > DSD_AUDIO_DEVICE_NAME_MAX) {
        dev->name_too_long = 1;
    } else if (name != NULL) {
        DSD_SNPRINTF(dev->name, sizeof(dev->name), "%s", name);
    }
    if (description) {
        DSD_STRNCPY(dev->description, description, sizeof(dev->description) - 1);
        dev->description[sizeof(dev->description) - 1] = '\0';
    } else {
        dev->description[0] = '\0';
    }
}

static void
pa_sink_enum_cb(pa_context* c, const pa_sink_info* info, int eol, void* userdata) {
    enum_context* ctx = userdata;
    (void)c;

    if (eol > 0 || !info) {
        return;
    }

    if (ctx->current >= ctx->max_count) {
        return;
    }

    dsd_audio_device* dev = &ctx->devices[ctx->current];
    pulse_enum_fill_device(dev, info->index, info->name, info->description);
    dev->is_input = 0;
    dev->is_output = 1;
    dev->initialized = 1;
    ctx->current++;
}

static void
pa_source_enum_cb(pa_context* c, const pa_source_info* info, int eol, void* userdata) {
    enum_context* ctx = userdata;
    (void)c;

    if (eol > 0 || !info) {
        return;
    }

    if (ctx->current >= ctx->max_count) {
        return;
    }

    dsd_audio_device* dev = &ctx->devices[ctx->current];
    pulse_enum_fill_device(dev, info->index, info->name, info->description);
    dev->is_input = 1;
    dev->is_output = 0;
    dev->initialized = 1;
    ctx->current++;
}

static void
pulse_enum_reset_devices(dsd_audio_device* devices, int max_count) {
    if (devices) {
        DSD_MEMSET(devices, 0, (size_t)max_count * sizeof(dsd_audio_device));
    }
}

static int
pulse_enum_connect(pa_mainloop** ml_out, pa_context** ctx_out) {
    pa_mainloop* ml = pa_mainloop_new();
    if (!ml) {
        set_error("Failed to create PulseAudio mainloop");
        return -1;
    }

    pa_mainloop_api* mlapi = pa_mainloop_get_api(ml);
    pa_context* ctx = pa_context_new(mlapi, "dsd-neo-enum");
    if (!ctx) {
        set_error("Failed to create PulseAudio context");
        pa_mainloop_free(ml);
        return -1;
    }

    if (pa_context_connect(ctx, NULL, PA_CONTEXT_NOFLAGS, NULL) < 0) {
        set_error_pa(pa_context_errno(ctx));
        pa_context_unref(ctx);
        pa_mainloop_free(ml);
        return -1;
    }

    *ml_out = ml;
    *ctx_out = ctx;
    return 0;
}

static int
pulse_enum_start_query(pa_context* ctx, pa_operation** op, int state, enum_context* out_ctx, enum_context* in_ctx) {
    *op = NULL;
    if (state == 0) {
        if (out_ctx->devices) {
            *op = pa_context_get_sink_info_list(ctx, pa_sink_enum_cb, out_ctx);
        }
        return 0;
    }
    if (state == 1) {
        if (in_ctx->devices) {
            *op = pa_context_get_source_info_list(ctx, pa_source_enum_cb, in_ctx);
        }
        return 0;
    }
    set_error("Internal error: unexpected enumeration state");
    return -1;
}

static int
pulse_enum_op_done(pa_operation* op) {
    if (!op) {
        return 1;
    }
    return pa_operation_get_state(op) == PA_OPERATION_DONE;
}

static int
pulse_enum_run_loop(pa_mainloop* ml, pa_context* ctx, enum_context* out_ctx, enum_context* in_ctx) {
    pa_operation* op = NULL;
    int state = 0;

    /* The context's state is read after each pass of the mainloop, which runs every callback: no state callback holds
       a pointer into this call. */
    for (;;) {
        const pa_context_state_t context_state = pa_context_get_state(ctx);
        if (context_state == PA_CONTEXT_FAILED || context_state == PA_CONTEXT_TERMINATED) {
            set_error("PulseAudio connection failed");
            break;
        }
        if (context_state != PA_CONTEXT_READY) {
            pa_mainloop_iterate(ml, 1, NULL);
            continue;
        }

        if (state == 0) {
            if (pulse_enum_start_query(ctx, &op, 0, out_ctx, in_ctx) < 0) {
                break;
            }
            state = 1;
        } else if (state == 1) {
            if (!pulse_enum_op_done(op)) {
                pa_mainloop_iterate(ml, 1, NULL);
                continue;
            }
            if (op) {
                pa_operation_unref(op);
            }
            if (pulse_enum_start_query(ctx, &op, 1, out_ctx, in_ctx) < 0) {
                op = NULL;
                break;
            }
            state = 2;
        } else if (state == 2) {
            if (pulse_enum_op_done(op)) {
                if (op) {
                    pa_operation_unref(op);
                }
                return 0;
            }
        } else {
            set_error("Internal error: unexpected enumeration state");
            break;
        }

        pa_mainloop_iterate(ml, 1, NULL);
    }

    if (op) {
        pa_operation_unref(op);
    }
    return -1;
}

/*============================================================================
 * Public API Implementation
 *============================================================================*/

int
dsd_audio_init(void) {
    if (s_initialized) {
        return 0;
    }
    /* PulseAudio doesn't require explicit initialization for pa_simple */
    s_initialized = 1;
    set_error(NULL);
    return 0;
}

void
dsd_audio_cleanup(void) {
    s_initialized = 0;
}

int
dsd_audio_enumerate_devices(dsd_audio_device* inputs, dsd_audio_device* outputs, int max_count) {
    pa_mainloop* ml = NULL;
    pa_context* ctx = NULL;
    int ret = 0;

    enum_context out_ctx = {outputs, max_count, 0};
    enum_context in_ctx = {inputs, max_count, 0};

    pulse_enum_reset_devices(inputs, max_count);
    pulse_enum_reset_devices(outputs, max_count);

    if (pulse_enum_connect(&ml, &ctx) < 0) {
        return -1;
    }
    ret = pulse_enum_run_loop(ml, ctx, &out_ctx, &in_ctx);
    pa_context_disconnect(ctx);
    pa_context_unref(ctx);
    pa_mainloop_free(ml);
    return ret;
}

int
dsd_audio_list_devices(void) {
    dsd_audio_device inputs[16];
    dsd_audio_device outputs[16];

    if (dsd_audio_enumerate_devices(inputs, outputs, 16) < 0) {
        DSD_DIAG_FPRINTF(stderr, "Error: Failed to enumerate audio devices: %s\n", dsd_audio_get_error());
        return -1;
    }

    printf("\n");

    /* Print outputs (sinks) */
    for (int i = 0; i < 16; i++) {
        if (!outputs[i].initialized) {
            break;
        }
        printf("=======[ Output Device #%d ]=======\n", i + 1);
        printf("Description: %s\n", outputs[i].description);
        printf("Name: %s\n",
               outputs[i].name_too_long ? "(longer than 511 bytes: cannot be opened by name)" : outputs[i].name);
        printf("Index: %d\n", outputs[i].index);
        printf("\n");
    }

    /* Print inputs (sources) */
    for (int i = 0; i < 16; i++) {
        if (!inputs[i].initialized) {
            break;
        }
        printf("=======[ Input Device #%d ]=======\n", i + 1);
        printf("Description: %s\n", inputs[i].description);
        printf("Name: %s\n",
               inputs[i].name_too_long ? "(longer than 511 bytes: cannot be opened by name)" : inputs[i].name);
        printf("Index: %d\n", inputs[i].index);
        printf("\n");
    }

    return 0;
}

dsd_audio_stream*
dsd_audio_open_input(const dsd_audio_params* params) {
    if (!validate_stream_params(params)) {
        return NULL;
    }

    dsd_audio_stream* stream = calloc(1, sizeof(dsd_audio_stream));
    if (!stream) {
        set_error("Out of memory");
        return NULL;
    }

    pa_sample_spec ss;
    ss.format = PA_SAMPLE_S16NE;
    ss.channels = (uint8_t)params->channels;
    ss.rate = (uint32_t)params->sample_rate;

    /* Buffer attributes for low latency input */
    pa_buffer_attr attr;
    DSD_MEMSET(&attr, 0, sizeof(attr));
    attr.maxlength = (uint32_t)-1;
    attr.tlength = (uint32_t)-1;
    attr.prebuf = (uint32_t)-1;
    attr.minreq = (uint32_t)-1;
    /* fragsize tuned for ~100ms latency at 48kHz stereo */
    attr.fragsize = (uint32_t)(params->sample_rate * params->channels * 2 / 10);

    int err = 0;
    const char* dev = (params->device && params->device[0]) ? params->device : NULL;
    const char* app = (params->app_name && params->app_name[0]) ? params->app_name : "DSD-neo";

    stream->input_carry = (struct audio_input_carry*)calloc(1, sizeof(*stream->input_carry));
    if (!stream->input_carry) {
        set_error("Out of memory");
        free(stream);
        return NULL;
    }
    stream->record = pulse_record_open(app, dev, &ss, &attr, params->exact_device != 0, &err);

    if (!stream->record) {
        set_error_pa(err);
        free(stream->input_carry);
        free(stream);
        return NULL;
    }

    stream->is_input = 1;
    stream->channels = params->channels;
    stream->sample_rate = params->sample_rate;

    return stream;
}

static void
pulse_output_init_attr(const dsd_audio_params* params, pa_buffer_attr* attr) {
    /* Playback buffering: keep ~125ms in the server to tolerate jitter. */
    DSD_MEMSET(attr, 0, sizeof(*attr));
    attr->maxlength = (uint32_t)-1;
    attr->fragsize = (uint32_t)-1;
    attr->tlength = ms_to_bytes(params->sample_rate, params->channels, DSD_PULSE_OUTPUT_TLENGTH_MS);
    attr->prebuf = ms_to_bytes(params->sample_rate, params->channels,
                               params->start_at_once ? DSD_PULSE_OUTPUT_CHUNK_MS : DSD_PULSE_OUTPUT_PREBUF_MS);
    attr->minreq = ms_to_bytes(params->sample_rate, params->channels, DSD_PULSE_OUTPUT_CHUNK_MS);
    if (attr->minreq > attr->tlength) {
        attr->minreq = attr->tlength;
    }
    if (attr->prebuf > attr->tlength) {
        attr->prebuf = attr->tlength;
    }
}

static void
pulse_output_init_async_state(dsd_audio_stream* stream, int async_output) {
    /* Async output pump: decouple decode thread from Pulse writes. */
    stream->use_async = async_output ? 1 : 0;
    stream->thread_started = 0;
    stream->stop = 0;
    stream->drain_requested = 0;
    stream->drain_completed = 0;
    stream->drain_failed = 0;
    stream->underruns = 0;
    stream->drops = 0;
    stream->conceal_has_good = 0;
}

static int
pulse_output_init_async_sync(dsd_audio_stream* stream) {
    if (dsd_mutex_init(&stream->mu) != 0) {
        return 0;
    }
    if (dsd_cond_init(&stream->cv) != 0) {
        (void)dsd_mutex_destroy(&stream->mu);
        return 0;
    }
    return 1;
}

static int
pulse_output_prepare_async_buffers(dsd_audio_stream* stream) {
    const size_t channel_count = (size_t)stream->channels;
    size_t min_ring_frames = 0;
    size_t ring_frames = 0;

    stream->chunk_frames = calc_chunk_frames(stream->sample_rate);
    if (!size_mul_nonzero(stream->chunk_frames, channel_count, &stream->chunk_samples)) {
        return 0;
    }

    stream->chunk = calloc(stream->chunk_samples, sizeof(int16_t));
    if (audio_conceal_init(&stream->conceal, stream->chunk_frames, stream->channels) == 0) {
        stream->conceal_inited = 1;
    }

    if (!size_mul_nonzero(stream->chunk_frames, 8U, &min_ring_frames)) {
        return 0;
    }
    ring_frames = ms_to_frames(stream->sample_rate, DSD_PULSE_OUTPUT_RING_MS);
    if (ring_frames < min_ring_frames) {
        ring_frames = min_ring_frames;
    }
    if (!size_mul_nonzero(ring_frames, channel_count, &stream->ring_samples_capacity)) {
        return 0;
    }

    stream->ring = calloc(stream->ring_samples_capacity, sizeof(int16_t));
    stream->ring_samples_head = 0;
    stream->ring_samples_tail = 0;
    stream->ring_samples_count = 0;
    return stream->chunk && stream->ring;
}

static int
pulse_output_start_async_thread(dsd_audio_stream* stream) {
    if (dsd_thread_create(&stream->thread, pulse_output_pump_thread, stream) != 0) {
        return 0;
    }
    stream->thread_started = 1;
    return 1;
}

static void
pulse_output_disable_async(dsd_audio_stream* stream, int async_sync_inited) {
    stream->use_async = 0;

    if (stream->thread_started) {
        (void)dsd_thread_join(stream->thread);
        stream->thread_started = 0;
    }
    if (stream->chunk) {
        free(stream->chunk);
        stream->chunk = NULL;
    }
    if (stream->conceal_inited) {
        audio_conceal_destroy(&stream->conceal);
        stream->conceal_inited = 0;
    }
    if (stream->ring) {
        free(stream->ring);
        stream->ring = NULL;
    }
    stream->ring_samples_capacity = 0;
    if (async_sync_inited) {
        (void)dsd_cond_destroy(&stream->cv);
        (void)dsd_mutex_destroy(&stream->mu);
    }
}

/* Keep the device and application names a reopen uses (pulse_output_open_handle()). */
static int
pulse_output_remember_names(dsd_audio_stream* stream, const dsd_audio_params* params) {
    const char* app = (params->app_name && params->app_name[0]) ? params->app_name : "DSD-neo";
    if (params->device && params->device[0]) {
        if (strlen(params->device) >= sizeof(stream->device_name)) {
            set_error("Output device name too long");
            return -1;
        }
        DSD_STRNCPY(stream->device_name, params->device, sizeof(stream->device_name) - 1);
        stream->device_name[sizeof(stream->device_name) - 1] = '\0';
        stream->has_device_name = 1;
    }
    DSD_STRNCPY(stream->app_name, app, sizeof(stream->app_name) - 1);
    stream->app_name[sizeof(stream->app_name) - 1] = '\0';
    return 0;
}

dsd_audio_stream*
dsd_audio_open_output(const dsd_audio_params* params) {
    if (!validate_stream_params(params)) {
        return NULL;
    }

    dsd_audio_stream* stream = calloc(1, sizeof(dsd_audio_stream));
    if (!stream) {
        set_error("Out of memory");
        return NULL;
    }

    int err = 0;
    if (pulse_output_remember_names(stream, params) != 0) {
        free(stream);
        return NULL;
    }

    stream->is_input = 0;
    stream->channels = params->channels;
    stream->sample_rate = params->sample_rate;
    stream->start_at_once = params->start_at_once;
    stream->handle = pulse_output_open_handle(stream, &err);

    if (!stream->handle) {
        set_error_pa(err);
        free(stream);
        return NULL;
    }

    pulse_output_init_async_state(stream, params->async_output);

    if (stream->use_async) {
        int async_sync_inited = pulse_output_init_async_sync(stream);
        if (!async_sync_inited || !pulse_output_prepare_async_buffers(stream)
            || !pulse_output_start_async_thread(stream)) {
            pulse_output_disable_async(stream, async_sync_inited);
        }
    }

    return stream;
}

/* Whether a read of @p frames must fail before it touches what an input discard kept (issue #947): a pinned stream
   was moved off its source and records another now, so every read fails, one of no frames included. 1 with the error
   in @p err. Only a read that would not reach the stream asks (one of no frames, or one the carry can serve in part
   or whole; the stream's lock is taken for a pinned stream only); one that reads the stream finds the move there. */
static int
pulse_carry_moved_off(const dsd_audio_stream* stream, size_t frames, int* err) {
    return (frames == 0U || audio_input_carry_left(stream->input_carry) > 0U)
           && pulse_record_moved_off(stream->record, err);
}

int
dsd_audio_read(dsd_audio_stream* stream, int16_t* buffer, size_t frames) {
    if (!stream || !buffer) {
        set_error("Invalid arguments");
        return -1;
    }

    if (!stream->is_input) {
        set_error("Cannot read from output stream");
        return -1;
    }

    if (!stream->record) {
        set_error("Invalid arguments");
        return -1;
    }

    int err = 0;
    if (pulse_carry_moved_off(stream, frames, &err)) {
        set_error_pa(err);
        return -1;
    }
    const size_t carried = audio_input_carry_take(stream->input_carry, stream->channels, buffer, frames);
    if (carried == frames) {
        return (int)frames;
    }
    size_t bytes = (frames - carried) * (size_t)stream->channels * sizeof(int16_t);

    if (pulse_record_read(stream->record, buffer + carried * (size_t)stream->channels, bytes, &err) < 0) {
        set_error_pa(err);
        return -1;
    }

    return (int)frames;
}

int
dsd_audio_read_held(dsd_audio_stream* stream, int16_t* buffer, size_t frames, int recover) {
    (void)recover; /* the input stays open for the stream's life: nothing to bring back */
    if (!stream || !buffer || !stream->is_input || !stream->record) {
        set_error("Invalid arguments");
        return -1;
    }
    int err = 0;
    if (pulse_carry_moved_off(stream, frames, &err)) {
        set_error_pa(err);
        return -1;
    }
    const size_t carried = audio_input_carry_take(stream->input_carry, stream->channels, buffer, frames);
    if (carried == frames) {
        return (int)frames;
    }
    const size_t frame_bytes = (size_t)stream->channels * sizeof(int16_t);
    const long got = pulse_record_read_held(stream->record, buffer + carried * (size_t)stream->channels,
                                            (frames - carried) * frame_bytes, &err);
    if (got < 0) {
        set_error_pa(err);
        return -1;
    }
    return (int)(carried + (size_t)got / frame_bytes);
}

int
dsd_audio_input_loss_count(const dsd_audio_stream* stream, uint64_t* out) {
    if (out) {
        *out = 0U;
    }
    if (!stream || !out || !stream->is_input || !stream->record) {
        set_error("Invalid arguments");
        return -1;
    }
    *out = pulse_record_losses(stream->record);
    return 0;
}

/* An input discard (dsd_audio_discard_input()) reads 32-frame chunks, of at most 8 channels, of what the client holds,
   never waiting for more. It stops when the client holds no more, after about 2 s of frames, or after 250 ms on the
   monotonic clock. */
#define PULSE_DISCARD_CHUNK_FRAMES 32U
#define PULSE_DISCARD_MAX_CHANNELS 8U
#define PULSE_DISCARD_MAX_S        2U
#define PULSE_DISCARD_MAX_NS       250000000ULL

/* The newest frames a discard reads, kept in a ring of `cap` frames: `count` frames passed through it so far. */
typedef struct {
    int16_t* buf;
    size_t cap;
    size_t ch;
    size_t count;
} pulse_keep_ring;

static void
pulse_keep_push(pulse_keep_ring* ring, const int16_t* frames, size_t n) {
    for (size_t i = 0; ring->cap > 0U && i < n; i++) {
        const size_t at = (ring->count + i) % ring->cap;
        DSD_MEMCPY(ring->buf + at * ring->ch, frames + i * ring->ch, ring->ch * sizeof(int16_t));
    }
    ring->count += n;
}

/* Swap frames @p a and @p b of the ring's buffer. */
static void
pulse_keep_swap(const pulse_keep_ring* ring, size_t a, size_t b) {
    for (size_t c = 0; c < ring->ch; c++) {
        const int16_t t = ring->buf[a * ring->ch + c];
        ring->buf[a * ring->ch + c] = ring->buf[b * ring->ch + c];
        ring->buf[b * ring->ch + c] = t;
    }
}

/* Reverse the ring buffer's frames [@p from, @p to). */
static void
pulse_keep_reverse(const pulse_keep_ring* ring, size_t from, size_t to) {
    while (from + 1U < to) {
        pulse_keep_swap(ring, from, to - 1U);
        from++;
        to--;
    }
}

/* The carry becomes the ring's newest @p keep frames, oldest first, held in the ring's own buffer, whose ownership
   passes to the carry (issue #834): nothing is allocated once the frames were read from the client. The others go.
   Only frames the ring was written are moved: a ring that never wrapped holds its frames from its front, and the room
   past them (sized for the most a discard could keep) was never written. */
static void
pulse_keep_to_carry(struct audio_input_carry* carry, pulse_keep_ring* ring, size_t keep) {
    size_t held = ring->count < ring->cap ? ring->count : ring->cap;
    if (held > keep) {
        held = keep;
    }
    if (held == 0U) {
        audio_input_carry_adopt(carry, NULL, 0U);
        free(ring->buf);
        ring->buf = NULL;
        return;
    }
    const size_t first = (ring->count - held) % ring->cap;
    if (ring->count <= ring->cap) {
        /* Never wrapped: the kept frames are the last held of the frames written, in order; moved to the front. */
        if (first > 0U) {
            DSD_MEMMOVE(ring->buf, ring->buf + first * ring->ch, held * ring->ch * sizeof(int16_t));
        }
    } else if (first > 0U) {
        /* Wrapped, so every frame of it was written: rotated left so its frame first comes to the front, the kept
           frames its first held, in order. */
        pulse_keep_reverse(ring, 0U, first);
        pulse_keep_reverse(ring, first, ring->cap);
        pulse_keep_reverse(ring, 0U, ring->cap);
    }
    audio_input_carry_adopt(carry, ring->buf, held);
    ring->buf = NULL;
}

/* What the client holds is read without a wait (pulse_record_read_held()): the fragment the stream handed over and
   what it queued behind it. A source that stops delivering ends the discard at once: it never waits for one. What the
   server has not sent the client yet stays there, read after the discard as new audio (it was captured last).

   The client cannot say when a frame it holds was captured, so the frames captured after the mark cannot be told
   apart before they are read: the discard reads everything and keeps the newest of it in the stream's carry, which
   reads return first: as much as was captured from the mark until the end of the discard, the time before the discard
   began (the decoder may have waited) included. A server overrun throws the oldest audio away, so what remains is the
   newest, and the keep holds. */
/* Read what the client holds into @p ring, at most @p limit frames, no read begun after the time cap from @p start_ns:
   the frames read, or -1 on a read error. */
static long
pulse_discard_read_held(const dsd_audio_stream* stream, pulse_keep_ring* ring, size_t limit, uint64_t start_ns) {
    int16_t chunk[PULSE_DISCARD_CHUNK_FRAMES * PULSE_DISCARD_MAX_CHANNELS];
    const size_t frame_bytes = ring->ch * sizeof(int16_t);
    size_t read_frames = 0U;
    while (read_frames < limit && dsd_time_monotonic_ns() - start_ns < PULSE_DISCARD_MAX_NS) {
        int err = 0;
        const long got = pulse_record_read_held(stream->record, chunk, PULSE_DISCARD_CHUNK_FRAMES * frame_bytes, &err);
        if (got < 0) {
            set_error_pa(err);
            return -1;
        }
        const size_t frames = (size_t)got / frame_bytes;
        pulse_keep_push(ring, chunk, frames);
        read_frames += frames;
        if (frames < PULSE_DISCARD_CHUNK_FRAMES) {
            break; /* the client holds no more */
        }
    }
    return (long)read_frames;
}

/* A ring for the newest @p keep frames of @p ch channels, with what an earlier discard kept and no read took yet: the
   oldest of what the stream holds. Without memory for it the ring has no buffer (and the discard reads nothing). */
static pulse_keep_ring
pulse_keep_ring_open(const struct audio_input_carry* carry, size_t keep, size_t ch) {
    pulse_keep_ring ring = {keep > 0U ? (int16_t*)malloc(keep * ch * sizeof(int16_t)) : NULL, 0U, ch, 0U};
    ring.cap = ring.buf != NULL ? keep : 0U;
    if (carry->pos < carry->len) {
        pulse_keep_push(&ring, carry->frames + carry->pos * ch, carry->len - carry->pos);
    }
    return ring;
}

static int
pulse_discard_input_valid(const dsd_audio_stream* stream) {
    return stream && stream->record && stream->is_input && stream->input_carry && stream->channels > 0
           && (unsigned int)stream->channels <= PULSE_DISCARD_MAX_CHANNELS;
}

static uint64_t
pulse_ns_sum(uint64_t a, uint64_t b) {
    return a > UINT64_MAX - b ? UINT64_MAX : a + b;
}

int
dsd_audio_discard_input(const dsd_audio_stream* stream, uint64_t marked_ns) {
    if (!pulse_discard_input_valid(stream)) {
        set_error("Invalid arguments");
        return -1;
    }
    const uint64_t start_ns = dsd_time_monotonic_ns();
    const uint64_t waited_ns = start_ns > marked_ns ? start_ns - marked_ns : 0U;
    const size_t rate = (size_t)(stream->sample_rate > 0 ? stream->sample_rate : 48000);
    const size_t limit = rate * PULSE_DISCARD_MAX_S;
    /* The most it can keep: what was captured from the mark until the time cap (no read begins past it), and a chunk
       more for the time the last read took. */
    const size_t room = (size_t)audio_input_keep_frames(pulse_ns_sum(waited_ns, PULSE_DISCARD_MAX_NS), (int)rate, limit)
                        + PULSE_DISCARD_CHUNK_FRAMES;
    struct audio_input_carry* carry = stream->input_carry;
    pulse_keep_ring ring = pulse_keep_ring_open(carry, room, (size_t)stream->channels);
    if (ring.buf == NULL) {
        /* No room for the newest frames (issue #834): reading the client would lose them. Nothing is read, and what the
           stream holds stays to be read, old audio included. */
        set_error("Out of memory");
        return -1;
    }
    const size_t carried = ring.count;
    const long got = pulse_discard_read_held(stream, &ring, limit, start_ns);
    const size_t keep = (size_t)audio_input_keep_since(marked_ns, dsd_time_monotonic_ns(), (int)rate, room);
    pulse_keep_to_carry(carry, &ring, keep);
    if (got < 0) {
        return -1;
    }
    const size_t dropped = carried + (size_t)got - carry->len;
    return dropped > (size_t)INT32_MAX ? INT32_MAX : (int)dropped;
}

/* Blocking output: the caller's thread owns the device. A failed write closes it, and the next write that finds a
   reopen due reopens it (audio_output_recovery.h); until then writes fail at once. */
static int
pulse_output_sync_write(dsd_audio_stream* stream, const int16_t* buffer, size_t frames) {
    int err = 0;
    if (!stream->handle) {
        if (!audio_recovery_reopen_due(&stream->recovery, dsd_time_monotonic_ns())) {
            set_error(stream->recovery.error);
            return -1;
        }
        stream->handle = pulse_output_open_handle(stream, &err);
        if (!stream->handle) {
            set_error_pa(err);
            /* Timed after the attempt: an open that blocks past the wait must not make the next one due at once. */
            audio_recovery_note_reopen_failed(&stream->recovery, dsd_time_monotonic_ns(), pa_strerror(err));
            return -1;
        }
        audio_recovery_note_reopened(&stream->recovery);
    }

    size_t bytes = frames * (size_t)stream->channels * sizeof(int16_t);
    err = 0;
    const int rc = pa_simple_write(stream->handle, buffer, bytes, &err);
    const uint64_t now = dsd_time_monotonic_ns();
    if (rc < 0) {
        set_error_pa(err);
        pa_simple_free(stream->handle);
        stream->handle = NULL;
        audio_recovery_note_device_failed(&stream->recovery, now, pa_strerror(err));
        return -1;
    }
    audio_recovery_note_write_ok(&stream->recovery, now);
    return (int)frames;
}

int
dsd_audio_write(dsd_audio_stream* stream, const int16_t* buffer, size_t frames) {
    /* A NULL device handle is legal on an output stream: it is down and owed a reopen. */
    if (!stream || !buffer) {
        set_error("Invalid arguments");
        return -1;
    }

    if (stream->is_input) {
        set_error("Cannot write to input stream");
        return -1;
    }

    if (!stream->use_async) {
        return pulse_output_sync_write(stream, buffer, frames);
    }

    size_t samples = frames * (size_t)stream->channels;
    if (samples == 0) {
        return 0;
    }

    dsd_mutex_lock(&stream->mu);

    if (stream->stop) {
        dsd_mutex_unlock(&stream->mu);
        return -1;
    }

    /* The device is down: nothing queued now would play before the reopen, and stale audio after it is worse than a
       gap. */
    if (stream->recovery.down) {
        stream->drops += samples;
        set_error(stream->recovery.error);
        dsd_mutex_unlock(&stream->mu);
        return -1;
    }

    /* During drain, ignore new writes to guarantee completion. */
    if (stream->drain_requested) {
        stream->drops += samples;
        dsd_mutex_unlock(&stream->mu);
        return (int)frames;
    }

    if (!stream->ring || stream->ring_samples_capacity == 0) {
        dsd_mutex_unlock(&stream->mu);
        return -1;
    }

    if (samples >= stream->ring_samples_capacity) {
        /* Keep only the newest window. */
        const int16_t* src = buffer + (samples - stream->ring_samples_capacity);
        stream->drops += stream->ring_samples_count;
        stream->ring_samples_head = 0;
        stream->ring_samples_tail = 0;
        stream->ring_samples_count = 0;
        samples = stream->ring_samples_capacity;
        ring_write_samples(stream, src, samples);
    } else {
        size_t free_samples = stream->ring_samples_capacity - stream->ring_samples_count;
        if (free_samples < samples) {
            size_t drop = samples - free_samples;
            ring_drop_oldest(stream, drop);
            stream->drops += drop;
        }
        ring_write_samples(stream, buffer, samples);
    }

    dsd_cond_signal(&stream->cv);
    dsd_mutex_unlock(&stream->mu);

    return (int)frames;
}

void
dsd_audio_close(dsd_audio_stream* stream) {
    if (!stream) {
        return;
    }

    if (!stream->is_input && stream->use_async) {
        dsd_mutex_lock(&stream->mu);
        stream->stop = 1;
        dsd_cond_broadcast(&stream->cv);
        dsd_mutex_unlock(&stream->mu);

        if (stream->thread_started) {
            (void)dsd_thread_join(stream->thread);
            stream->thread_started = 0;
        }

        /* DSD_NEO_AUDIO_STATS set and non-empty: the length plus one exceeds 1. */
        if (dsd_env_copy("DSD_NEO_AUDIO_STATS", NULL, 0) > 1U && (stream->underruns || stream->drops)) {
            DSD_FPRINTF(stderr, "PulseAudio output stats: rate=%d ch=%d underruns=%llu drops=%llu\n",
                        stream->sample_rate, stream->channels, (unsigned long long)stream->underruns,
                        (unsigned long long)stream->drops);
        }

        (void)dsd_cond_destroy(&stream->cv);
        (void)dsd_mutex_destroy(&stream->mu);

        if (stream->chunk) {
            free(stream->chunk);
            stream->chunk = NULL;
        }
        if (stream->conceal_inited) {
            audio_conceal_destroy(&stream->conceal);
            stream->conceal_inited = 0;
        }
        if (stream->ring) {
            free(stream->ring);
            stream->ring = NULL;
        }
    }

    if (stream->handle) {
        pa_simple_free(stream->handle);
    }
    pulse_record_free(stream->record);

    audio_input_carry_free(stream->input_carry);
    free(stream);
}

/* A given-up drain's thread is still in it. No other drain starts meanwhile, so a device that stays suspended holds one
   thread and one stream, however many sessions end on it. */
static atomic_int g_pulse_drain_abandoned = 0;

/* A blocking drain on a thread of its own: pa_simple_drain() waits for the device to play, which one that is suspended
   never does, and nothing interrupts it. Shared by the caller and the thread; the last of the two frees it. */
typedef struct {
    dsd_mutex_t mu;
    dsd_cond_t cv;
    pa_simple* handle;
    int refs;
    int done;
    int abandoned; /* the caller gave up: the thread owns the handle */
    int rc;
    int err;
} pulse_drain_job;

static void
pulse_drain_job_unref_unlock(pulse_drain_job* job) {
    const int last = --job->refs == 0;
    (void)dsd_mutex_unlock(&job->mu);
    if (last) {
        (void)dsd_cond_destroy(&job->cv);
        (void)dsd_mutex_destroy(&job->mu);
        free(job);
    }
}

static DSD_THREAD_RETURN_TYPE
pulse_drain_thread(void* arg) {
    pulse_drain_job* const job = (pulse_drain_job*)arg;
    pa_simple* const handle = job->handle;
    int err = 0;
    const int rc = pa_simple_drain(handle, &err);
    (void)dsd_mutex_lock(&job->mu);
    job->rc = rc;
    job->err = err;
    job->done = 1;
    const int abandoned = job->abandoned;
    (void)dsd_cond_signal(&job->cv);
    pulse_drain_job_unref_unlock(job);
    if (abandoned) {
        pa_simple_free(handle);
        atomic_store(&g_pulse_drain_abandoned, 0);
    }
    DSD_THREAD_RETURN;
}

/* The job for @p handle with its thread started, or NULL. */
static pulse_drain_job*
pulse_drain_job_start(pa_simple* handle) {
    pulse_drain_job* const job = (pulse_drain_job*)malloc(sizeof(*job));
    if (!job) {
        return NULL;
    }
    DSD_MEMSET(job, 0, sizeof(*job));
    job->handle = handle;
    job->refs = 2;
    if (dsd_mutex_init(&job->mu) != 0) {
        free(job);
        return NULL;
    }
    if (dsd_cond_init_monotonic(&job->cv) != 0) {
        (void)dsd_mutex_destroy(&job->mu);
        free(job);
        return NULL;
    }
    dsd_thread_t thread;
    if (dsd_thread_create(&thread, pulse_drain_thread, job) != 0) {
        (void)dsd_cond_destroy(&job->cv);
        (void)dsd_mutex_destroy(&job->mu);
        free(job);
        return NULL;
    }
    (void)dsd_thread_detach(thread);
    return job;
}

/* Waits for the blocking output to play out, DSD_PULSE_SYNC_DRAIN_MAX_NS at most: past that the device is not playing,
   and the stream is given up, as after a failed write, so that its close does not wait either. */
static int
pulse_output_sync_drain(dsd_audio_stream* stream) {
    if (atomic_load(&g_pulse_drain_abandoned)) {
        set_error("PulseAudio output drain skipped: an earlier one still waits for the device");
        return -1;
    }
    pulse_drain_job* const job = pulse_drain_job_start(stream->handle);
    if (!job) {
        set_error("PulseAudio output drain could not start");
        return -1;
    }
    const uint64_t deadline_ns = dsd_time_monotonic_ns() + DSD_PULSE_SYNC_DRAIN_MAX_NS;
    (void)dsd_mutex_lock(&job->mu);
    while (!job->done && dsd_time_monotonic_ns() < deadline_ns) {
        (void)dsd_cond_timedwait_monotonic(&job->cv, &job->mu, deadline_ns);
    }
    const int done = job->done;
    const int rc = job->rc;
    const int err = job->err;
    job->abandoned = !done;
    if (!done) {
        atomic_store(&g_pulse_drain_abandoned, 1);
    }
    pulse_drain_job_unref_unlock(job);
    if (!done) {
        stream->handle = NULL;
        set_error("PulseAudio output drain timed out");
        audio_recovery_note_device_failed(&stream->recovery, dsd_time_monotonic_ns(), dsd_audio_get_error());
        return -1;
    }
    if (rc < 0) {
        set_error_pa(err);
        return -1;
    }
    return 0;
}

int
dsd_audio_drain(dsd_audio_stream* stream) {
    if (!stream) {
        return -1;
    }

    if (stream->is_input) {
        /* Drain doesn't apply to input streams */
        return 0;
    }

    if (!stream->use_async) {
        return stream->handle ? pulse_output_sync_drain(stream) : -1;
    }

    dsd_mutex_lock(&stream->mu);
    if (stream->recovery.down) {
        /* Nothing is queued for a device that is down, and the pump may be busy reopening it. */
        dsd_mutex_unlock(&stream->mu);
        return -1;
    }
    stream->drain_failed = 0;
    stream->drain_completed = 0;
    stream->drain_requested = 1;
    dsd_cond_broadcast(&stream->cv);
    while (!stream->drain_completed && !stream->stop) {
        (void)dsd_cond_wait(&stream->cv, &stream->mu);
    }
    int stopped = stream->stop;
    int drain_failed = stream->drain_failed;
    dsd_mutex_unlock(&stream->mu);

    if (stopped || drain_failed) {
        return -1;
    }

    return 0;
}

int
dsd_audio_output_health_get(dsd_audio_stream* stream, dsd_audio_output_health* out) {
    if (!out) {
        return -1;
    }
    DSD_MEMSET(out, 0, sizeof(*out));
    if (!stream || stream->is_input) {
        return -1;
    }
    if (stream->use_async) {
        dsd_mutex_lock(&stream->mu);
    }
    out->failures = stream->recovery.failures;
    out->recoveries = stream->recovery.recoveries;
    out->down = stream->recovery.down;
    DSD_STRNCPY(out->error, stream->recovery.error, sizeof(out->error) - 1);
    out->error[sizeof(out->error) - 1] = '\0';
    if (stream->use_async) {
        dsd_mutex_unlock(&stream->mu);
    }
    return 0;
}

const char*
dsd_audio_get_error(void) {
    return audio_error_get();
}

const char*
dsd_audio_backend_name(void) {
    return "pulse";
}

#endif /* DSD_PLATFORM_POSIX */

int
dsd_audio_output_device_id(void) {
    return -1;
}
