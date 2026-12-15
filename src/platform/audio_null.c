// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Null backend implementation for the audio abstraction layer.
 *
 * Selected with -DDSD_AUDIO_BACKEND=none. It lets the tree build and link with
 * no audio library present: device-audio output becomes a no-op sink instead of
 * a configure failure, and device-audio input yields silence.
 *
 * Output deliberately does not pace itself. Realtime sources pace on the input
 * side, and file/IQ replay is intentionally faster than realtime. Input does
 * pace, because an instantly-returning silent microphone busy-spins the caller.
 */

#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/string_utils.h>
#include <dsd-neo/platform/audio.h>
#include <dsd-neo/platform/timing.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define DSD_NEO_AUDIO_BACKEND_NULL 1
#include "audio_error_internal.h"
#include "audio_stream_internal.h"

/*============================================================================
 * Module State
 *============================================================================*/

static int s_initialized = 0;

/*============================================================================
 * Internal Helpers
 *============================================================================*/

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

static dsd_audio_stream*
null_open(const dsd_audio_params* params, int is_input) {
    if (!validate_stream_params(params)) {
        return NULL;
    }
    /* The null backend has one input device, "null" (null_fill_device()): an input of any other name is refused rather
       than opened as it, and so is an exact-device input, which it cannot honour (its paced silence never ends or
       moves). An output discards what it is given whatever device it names (a saved output device of another backend
       included), and ignores exact_device, as every output open does. */
    if (is_input) {
        if (params->device != NULL && params->device[0] != '\0' && strcmp(params->device, "null") != 0) {
            set_error("The null audio backend has no device by that name");
            return NULL;
        }
        if (params->exact_device) {
            set_error("The null audio backend cannot open an exact device");
            return NULL;
        }
    }

    dsd_audio_stream* stream = calloc(1, sizeof(dsd_audio_stream));
    if (!stream) {
        set_error("Out of memory");
        return NULL;
    }

    stream->handle = NULL;
    stream->is_input = is_input;
    stream->channels = params->channels;
    stream->sample_rate = params->sample_rate;
    set_error(NULL);
    return stream;
}

static void
null_fill_device(dsd_audio_device* dev, int is_input) {
    if (!dev) {
        return;
    }
    dev->index = 0;
    DSD_STRNCPY(dev->name, "null", sizeof(dev->name) - 1);
    dev->name[sizeof(dev->name) - 1] = '\0';
    DSD_STRNCPY(dev->description, is_input ? "Null audio input" : "Null audio output", sizeof(dev->description) - 1);
    dev->description[sizeof(dev->description) - 1] = '\0';
    dev->is_input = is_input;
    dev->is_output = !is_input;
    dev->initialized = 1;
}

/*============================================================================
 * Public API Implementation
 *============================================================================*/

int
dsd_audio_init(void) {
    if (s_initialized) {
        return 0;
    }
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
    if (max_count <= 0) {
        set_error("Invalid device array size");
        return -1;
    }

    if (inputs) {
        DSD_MEMSET(inputs, 0, (size_t)max_count * sizeof(dsd_audio_device));
        null_fill_device(&inputs[0], 1);
    }
    if (outputs) {
        DSD_MEMSET(outputs, 0, (size_t)max_count * sizeof(dsd_audio_device));
        null_fill_device(&outputs[0], 0);
    }

    set_error(NULL);
    return 0;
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
    printf("=======[ Output Device #1 ]=======\n");
    printf("Description: %s\n", outputs[0].description);
    printf("Name: %s\n", outputs[0].name);
    printf("Index: %d\n", outputs[0].index);
    printf("\n");
    printf("=======[ Input Device #1 ]=======\n");
    printf("Description: %s\n", inputs[0].description);
    printf("Name: %s\n", inputs[0].name);
    printf("Index: %d\n", inputs[0].index);
    printf("\n");

    return 0;
}

dsd_audio_stream*
dsd_audio_open_input(const dsd_audio_params* params) {
    return null_open(params, 1);
}

dsd_audio_stream*
dsd_audio_open_output(const dsd_audio_params* params) {
    return null_open(params, 0);
}

int
// cppcheck-suppress constParameterPointer -- signature fixed by dsd-neo/platform/audio.h
dsd_audio_read(dsd_audio_stream* stream, int16_t* buffer, size_t frames) {
    if (!stream || !buffer) {
        set_error("Invalid arguments");
        return -1;
    }

    if (!stream->is_input) {
        set_error("Cannot read from output stream");
        return -1;
    }

    if (frames == 0) {
        return 0;
    }

    /* Pace to the requested rate: an instant silent read busy-spins the caller. */
    uint64_t us = ((uint64_t)frames * 1000000U) / (uint64_t)stream->sample_rate;
    if (us > 0) {
        dsd_sleep_us(us);
    }

    DSD_MEMSET(buffer, 0, frames * (size_t)stream->channels * sizeof(int16_t));
    return (int)frames;
}

int
dsd_audio_read_held(dsd_audio_stream* stream, int16_t* buffer, size_t frames, int recover) {
    (void)recover; /* the input stays open for the stream's life: nothing to bring back */
    /* No device holds anything: the null input's frames are made, paced, as dsd_audio_read() makes them. */
    return dsd_audio_read(stream, buffer, frames);
}

int
// cppcheck-suppress constParameterPointer -- signature fixed by dsd-neo/platform/audio.h
dsd_audio_write(dsd_audio_stream* stream, const int16_t* buffer, size_t frames) {
    if (!stream || !buffer) {
        set_error("Invalid arguments");
        return -1;
    }

    if (stream->is_input) {
        set_error("Cannot write to input stream");
        return -1;
    }

    /* Discard immediately; no pacing (see file header). */
    return (int)frames;
}

void
dsd_audio_close(dsd_audio_stream* stream) {
    free(stream);
}

int
dsd_audio_discard_input(const dsd_audio_stream* stream, uint64_t marked_ns) {
    (void)marked_ns;
    if (!stream || !stream->is_input) {
        set_error("Invalid arguments");
        return -1;
    }
    return 0; /* the null device holds nothing */
}

int
dsd_audio_input_loss_count(const dsd_audio_stream* stream, uint64_t* out) {
    if (out) {
        *out = 0U;
    }
    if (!stream || !out || !stream->is_input) {
        set_error("Invalid arguments");
        return -1;
    }
    return 0; /* paced silence: nothing is ever lost */
}

int
// cppcheck-suppress constParameterPointer -- signature fixed by dsd-neo/platform/audio.h
dsd_audio_drain(dsd_audio_stream* stream) {
    if (!stream) {
        return -1;
    }
    return 0;
}

int
// cppcheck-suppress constParameterPointer -- signature fixed by dsd-neo/platform/audio.h
dsd_audio_output_health_get(dsd_audio_stream* stream, dsd_audio_output_health* out) {
    if (!out) {
        return -1;
    }
    DSD_MEMSET(out, 0, sizeof(*out));
    /* Nothing is ever written to a device, so nothing fails. */
    return (stream && !stream->is_input) ? 0 : -1;
}

const char*
dsd_audio_get_error(void) {
    return audio_error_get();
}

const char*
dsd_audio_backend_name(void) {
    return "null";
}

int
dsd_audio_output_device_id(void) {
    return -1;
}
