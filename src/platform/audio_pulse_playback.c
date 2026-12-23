// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief A PulseAudio playback device that opens on the sink it names, and whose waits end (audio_pulse_playback.h).
 *
 * Every libpulse object but the mainloop is made, used and released with the lock of the running mainloop held, so its
 * callbacks see whole state and pulse_playback_cancel() can reach a wait at any time.
 */

#include "audio_pulse_playback.h"

#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/audio.h>
#include <pulse/context.h>
#include <pulse/def.h>
#include <pulse/error.h>
#include <pulse/introspect.h>
#include <pulse/mainloop-api.h>
#include <pulse/operation.h>
#include <pulse/rtclock.h>
#include <pulse/sample.h>
#include <pulse/stream.h>
#include <pulse/thread-mainloop.h>
#include <pulse/timeval.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

struct timeval;

/* How long an open waits for the server, once pa_context_connect() returned: for its context to connect, for the answer
   about a named sink, then for the stream to be ready. */
#ifndef PULSE_PLAYBACK_OPEN_TIMEOUT_MS
#define PULSE_PLAYBACK_OPEN_TIMEOUT_MS 5000U
#endif

/* The longest name of a sink the server may answer with: longer than one a sink can be asked for by, since a sink with
   such a name can still be asked for by its index. */
#define PULSE_PLAYBACK_SINK_NAME_MAX 4095

struct pulse_playback {
    pa_threaded_mainloop* mainloop;
    pa_context* context; /* NULL, as `stream`: shut */
    pa_stream* stream;
    pa_sample_spec spec;
    pa_buffer_attr attr;
    char app[64];
    /* The sink asked for ("": the default), and the name of the one the first open found for it ("": none yet). */
    char device[DSD_AUDIO_DEVICE_NAME_MAX + 1];
    char sink[PULSE_PLAYBACK_SINK_NAME_MAX + 1];
    /* The server's answer about the sink asked for: its name ("": no such sink) and its index. */
    char answer[PULSE_PLAYBACK_SINK_NAME_MAX + 1];
    uint32_t answer_index;
    /* Whether the stream is pinned to its sink, and whether the server moved it anyway: it plays on another one from
       then on. */
    int pinned;
    int moved_off;
    int cancelled;
    int interrupted; /* until the device is shut */
    /* The deadline of the call that waits: its timer (NULL: none runs), and whether it passed. */
    pa_time_event* deadline;
    int timed_out;
    int drained; /* the server's answer to a drain: it played everything */
    char error[2 * DSD_AUDIO_DEVICE_NAME_MAX + 128];
};

/* ---- Callbacks: mainloop thread, lock held. Each wakes the thread that waits. ---- */

static void
pulse_playback_context_cb(pa_context* context, void* userdata) {
    (void)context;
    pa_threaded_mainloop_signal(((struct pulse_playback*)userdata)->mainloop, 0);
}

static void
pulse_playback_stream_cb(pa_stream* stream, void* userdata) {
    (void)stream;
    pa_threaded_mainloop_signal(((struct pulse_playback*)userdata)->mainloop, 0);
}

static void
pulse_playback_write_cb(pa_stream* stream, size_t bytes, void* userdata) {
    (void)stream;
    (void)bytes;
    pa_threaded_mainloop_signal(((struct pulse_playback*)userdata)->mainloop, 0);
}

static void
pulse_playback_moved_cb(pa_stream* stream, void* userdata) {
    (void)stream;
    struct pulse_playback* pb = (struct pulse_playback*)userdata;
    if (pb->pinned) {
        pb->moved_off = 1;
    }
    pa_threaded_mainloop_signal(pb->mainloop, 0);
}

static void
pulse_playback_deadline_cb(pa_mainloop_api* api, pa_time_event* event, const struct timeval* tv, void* userdata) {
    (void)api;
    (void)event;
    (void)tv;
    struct pulse_playback* pb = (struct pulse_playback*)userdata;
    pb->timed_out = 1;
    pa_threaded_mainloop_signal(pb->mainloop, 0);
}

static void
pulse_playback_sink_cb(pa_context* context, const pa_sink_info* info, int eol, void* userdata) {
    (void)context;
    struct pulse_playback* pb = (struct pulse_playback*)userdata;
    if (eol == 0 && info != NULL && info->name != NULL && strlen(info->name) <= PULSE_PLAYBACK_SINK_NAME_MAX) {
        DSD_SNPRINTF(pb->answer, sizeof pb->answer, "%s", info->name);
        pb->answer_index = info->index;
    }
    pa_threaded_mainloop_signal(pb->mainloop, 0);
}

static void
pulse_playback_drained_cb(pa_stream* stream, int success, void* userdata) {
    (void)stream;
    struct pulse_playback* pb = (struct pulse_playback*)userdata;
    pb->drained = success;
    pa_threaded_mainloop_signal(pb->mainloop, 0);
}

/* ---- The calling thread, mainloop lock held ---- */

/* The context's error, or @p fallback when it reports none. */
static int
pulse_playback_context_error(const struct pulse_playback* pb, int fallback) {
    const int code = pa_context_errno(pb->context);
    return code != PA_OK ? code : fallback;
}

/* Why a wait must end though what it waits for has not come: 0 when it need not. */
static int
pulse_playback_give_up(const struct pulse_playback* pb) {
    if (pb->cancelled) {
        return PA_ERR_KILLED;
    }
    return pb->timed_out ? PA_ERR_TIMEOUT : 0;
}

static void
pulse_playback_stop_deadline(struct pulse_playback* pb) {
    if (pb->deadline != NULL) {
        const pa_mainloop_api* api = pa_threaded_mainloop_get_api(pb->mainloop);
        api->time_free(pb->deadline);
        pb->deadline = NULL;
    }
    pb->timed_out = 0;
}

/* The calls that wait from now on end after @p limit_ms, together. 0 or an error code. */
static int
pulse_playback_start_deadline(struct pulse_playback* pb, unsigned int limit_ms) {
    pulse_playback_stop_deadline(pb);
    pb->deadline = pa_context_rttime_new(pb->context, pa_rtclock_now() + (pa_usec_t)limit_ms * PA_USEC_PER_MSEC,
                                         pulse_playback_deadline_cb, pb);
    return pb->deadline != NULL ? 0 : PA_ERR_INTERNAL; /* libpulse reports no error for it */
}

static int
pulse_playback_wait_context(const struct pulse_playback* pb) {
    for (;;) {
        const pa_context_state_t state = pa_context_get_state(pb->context);
        if (!PA_CONTEXT_IS_GOOD(state)) {
            return pulse_playback_context_error(pb, PA_ERR_CONNECTIONTERMINATED);
        }
        const int gave_up = pulse_playback_give_up(pb);
        if (gave_up != 0) {
            return gave_up;
        }
        if (state == PA_CONTEXT_READY) {
            return 0;
        }
        pa_threaded_mainloop_wait(pb->mainloop);
    }
}

/* Whether the device can still play on the sink it was opened for: 0, or an error code. */
static int
pulse_playback_check(const struct pulse_playback* pb) {
    if (pb->cancelled || pb->moved_off) {
        return PA_ERR_KILLED;
    }
    if (pb->interrupted) {
        return PA_ERR_TIMEOUT;
    }
    if (pb->stream == NULL) {
        return PA_ERR_BADSTATE;
    }
    if (!PA_CONTEXT_IS_GOOD(pa_context_get_state(pb->context)) || !PA_STREAM_IS_GOOD(pa_stream_get_state(pb->stream))) {
        return pulse_playback_context_error(pb, PA_ERR_BADSTATE);
    }
    return 0;
}

static int
pulse_playback_wait_stream(const struct pulse_playback* pb) {
    for (;;) {
        const int failed = pulse_playback_check(pb);
        if (failed != 0) {
            return failed;
        }
        if (pb->timed_out) {
            return PA_ERR_TIMEOUT;
        }
        if (pa_stream_get_state(pb->stream) == PA_STREAM_READY) {
            return 0;
        }
        pa_threaded_mainloop_wait(pb->mainloop);
    }
}

/* Wait for the server's answer to @p op, and release it: one that has not come is cancelled, so its callback never runs
   later. 0 once answered, or an error code. */
static int
pulse_playback_finish(const struct pulse_playback* pb, pa_operation* op) {
    if (op == NULL) {
        return pulse_playback_context_error(pb, PA_ERR_INTERNAL);
    }
    int rc = 0;
    for (;;) {
        /* Looked at first on every wakeup: a cancel or a deadline that came with the answer wins over it. */
        rc = pulse_playback_give_up(pb);
        if (rc == 0 && pb->stream != NULL) {
            rc = pulse_playback_check(pb);
        }
        if (rc != 0 || pa_operation_get_state(op) != PA_OPERATION_RUNNING) {
            break;
        }
        pa_threaded_mainloop_wait(pb->mainloop);
    }
    if (pa_operation_get_state(op) == PA_OPERATION_RUNNING) {
        pa_operation_cancel(op);
    } else if (rc == 0 && pa_operation_get_state(op) != PA_OPERATION_DONE) {
        rc = pulse_playback_context_error(pb, PA_ERR_CONNECTIONTERMINATED);
    }
    pa_operation_unref(op);
    return rc;
}

/* Whether the server's answer is the sink asked for, not one it offers in its place: PipeWire reads the "595" that
   "595abc" starts with as an index, and "0" as the default sink. */
static int
pulse_playback_answers(const struct pulse_playback* pb, const char* asked) {
    if (pb->answer[0] == '\0') {
        return 0;
    }
    if (strcmp(pb->answer, asked) == 0) {
        return 1;
    }
    if (pb->sink[0] != '\0') {
        return 0; /* a sink found before is looked for by its name */
    }
    char index[16];
    DSD_SNPRINTF(index, sizeof index, "%lu", (unsigned long)pb->answer_index);
    return strcmp(index, asked) == 0;
}

/* Find the sink named, so pb->sink is its name. 0 or an error code. */
static int
pulse_playback_find_sink(struct pulse_playback* pb) {
    const char* asked = pb->sink[0] != '\0' ? pb->sink : pb->device;
    pb->answer[0] = '\0';
    const int rc =
        pulse_playback_finish(pb, pa_context_get_sink_info_by_name(pb->context, asked, pulse_playback_sink_cb, pb));
    if (rc != 0) {
        return rc;
    }
    if (!pulse_playback_answers(pb, asked)) {
        /* An answer with no sink in it is an error the context keeps: no such sink, a name no sink can have (which
           PulseAudio calls an invalid argument), or another one, such as a refusal. */
        const int code = pb->answer[0] == '\0' ? pulse_playback_context_error(pb, PA_ERR_NOENTITY) : PA_ERR_NOENTITY;
        if (code != PA_ERR_NOENTITY && code != PA_ERR_INVALID) {
            return code;
        }
        DSD_SNPRINTF(pb->error, sizeof pb->error, "No output device is named \"%s\"", asked);
        return PA_ERR_NOENTITY;
    }
    DSD_SNPRINTF(pb->sink, sizeof pb->sink, "%s", pb->answer);
    return 0;
}

/* A pinned stream connects without PA_STREAM_ADJUST_LATENCY (the two together are no value of the flags enum), and the
   server then sizes its buffers another way. With T bytes asked and a request size of m, an adjusted stream gets a sink
   latency of (T - 2m) / 2 and a buffer of (T + 2m) / 2; one that is not gets a sink latency of T - 2m and a buffer of
   T. Asking for (T + 2m) / 2 gives both, where the sink grants the latency asked for. */
static pa_buffer_attr
pulse_playback_pinned_attr(const struct pulse_playback* pb) {
    pa_buffer_attr attr = pb->attr;
    const uint64_t frame = (uint64_t)pa_frame_size(&pb->spec);
    uint64_t tlength = ((uint64_t)attr.tlength + 2U * (uint64_t)attr.minreq) / 2U;
    tlength -= frame > 0U ? tlength % frame : 0U;
    if (tlength > 0U && tlength < attr.tlength) {
        attr.tlength = (uint32_t)tlength;
    }
    if (attr.prebuf > attr.tlength) {
        attr.prebuf = attr.tlength;
    }
    return attr;
}

/* A pinned stream that is ready: whether the server attached it to the sink it was connected to, by its name and, since
   PipeWire allows two of one name, its index. PA_STREAM_DONT_MOVE holds a stream where it is attached and says nothing
   of where that is. */
static int
pulse_playback_check_sink(struct pulse_playback* pb) {
    const char* attached = pa_stream_get_device_name(pb->stream);
    if (attached == NULL) {
        return pulse_playback_context_error(pb, PA_ERR_NOTSUPPORTED);
    }
    if (strcmp(attached, pb->sink) != 0) {
        DSD_SNPRINTF(pb->error, sizeof pb->error, "The sound server plays output for \"%s\" on \"%s\"", pb->sink,
                     attached);
        return PA_ERR_KILLED;
    }
    if (pa_stream_get_device_index(pb->stream) != pb->answer_index) {
        DSD_SNPRINTF(pb->error, sizeof pb->error,
                     "The sound server plays output for device %lu on another one named \"%s\"",
                     (unsigned long)pb->answer_index, attached);
        return PA_ERR_KILLED;
    }
    return 0;
}

static int
pulse_playback_connect_stream(struct pulse_playback* pb) {
    pb->stream = pa_stream_new(pb->context, "Audio Output", &pb->spec, NULL);
    if (pb->stream == NULL) {
        return pulse_playback_context_error(pb, PA_ERR_INTERNAL);
    }
    pa_stream_set_state_callback(pb->stream, pulse_playback_stream_cb, pb);
    pa_stream_set_write_callback(pb->stream, pulse_playback_write_cb, pb);
    pa_stream_set_moved_callback(pb->stream, pulse_playback_moved_cb, pb);
    const pa_buffer_attr attr = pb->pinned ? pulse_playback_pinned_attr(pb) : pb->attr;
    const char* dev = pb->pinned ? pb->sink : pb->device;
    if (pa_stream_connect_playback(pb->stream, dev[0] != '\0' ? dev : NULL, &attr,
                                   pb->pinned ? PA_STREAM_DONT_MOVE : PA_STREAM_ADJUST_LATENCY, NULL, NULL)
        < 0) {
        return pulse_playback_context_error(pb, PA_ERR_INTERNAL);
    }
    const int rc = pulse_playback_wait_stream(pb);
    return rc == 0 && pb->pinned ? pulse_playback_check_sink(pb) : rc;
}

static int
pulse_playback_connect(struct pulse_playback* pb) {
    if (pb->cancelled) {
        return PA_ERR_KILLED;
    }
    pb->moved_off = 0;
    pb->context = pa_context_new(pa_threaded_mainloop_get_api(pb->mainloop), pb->app);
    if (pb->context == NULL) {
        return PA_ERR_INTERNAL;
    }
    pa_context_set_state_callback(pb->context, pulse_playback_context_cb, pb);
    if (pa_context_connect(pb->context, NULL, PA_CONTEXT_NOFLAGS, NULL) < 0) {
        return pulse_playback_context_error(pb, PA_ERR_CONNECTIONREFUSED);
    }
    int rc = pulse_playback_start_deadline(pb, PULSE_PLAYBACK_OPEN_TIMEOUT_MS);
    if (rc == 0) {
        rc = pulse_playback_wait_context(pb);
    }
    if (rc == 0 && pb->pinned) {
        rc = pulse_playback_find_sink(pb);
    }
    return rc == 0 ? pulse_playback_connect_stream(pb) : rc;
}

static void
pulse_playback_shut_locked(struct pulse_playback* pb) {
    pulse_playback_stop_deadline(pb);
    pb->interrupted = 0;
    if (pb->stream != NULL) {
        pa_stream_unref(pb->stream); /* the context lets go of it when it disconnects */
        pb->stream = NULL;
    }
    if (pb->context != NULL) {
        pa_context_disconnect(pb->context);
        pa_context_unref(pb->context);
        pb->context = NULL;
    }
}

/* End a call that returns @p code: say what went wrong, unless the call already did. */
static int
pulse_playback_result(struct pulse_playback* pb, int code) {
    if (code != 0 && pb->error[0] == '\0') {
        DSD_SNPRINTF(pb->error, sizeof pb->error, "%s", pa_strerror(code));
    }
    return code;
}

/* ---- The interface ---- */

struct pulse_playback*
pulse_playback_create(const char* app, const char* dev, const pa_sample_spec* spec, const pa_buffer_attr* attr) {
    struct pulse_playback* pb = (struct pulse_playback*)calloc(1, sizeof(*pb));
    if (pb == NULL) {
        return NULL;
    }
    pb->spec = *spec;
    pb->attr = *attr;
    DSD_SNPRINTF(pb->app, sizeof pb->app, "%s", app);
    DSD_SNPRINTF(pb->device, sizeof pb->device, "%s", dev != NULL ? dev : "");
    pb->pinned = pb->device[0] != '\0' && strcmp(pb->device, "@DEFAULT_SINK@") != 0;
    pb->mainloop = pa_threaded_mainloop_new();
    if (pb->mainloop == NULL || pa_threaded_mainloop_start(pb->mainloop) < 0) {
        pulse_playback_free(pb);
        return NULL;
    }
    return pb;
}

int
pulse_playback_open(struct pulse_playback* pb) {
    pa_threaded_mainloop_lock(pb->mainloop);
    pulse_playback_shut_locked(pb);
    pb->error[0] = '\0';
    const int rc = pulse_playback_result(pb, pulse_playback_connect(pb));
    if (rc != 0) {
        pulse_playback_shut_locked(pb);
    }
    pulse_playback_stop_deadline(pb);
    pa_threaded_mainloop_unlock(pb->mainloop);
    return rc;
}

void
pulse_playback_shut(struct pulse_playback* pb) {
    pa_threaded_mainloop_lock(pb->mainloop);
    pulse_playback_shut_locked(pb);
    pa_threaded_mainloop_unlock(pb->mainloop);
}

int
pulse_playback_write(struct pulse_playback* pb, const void* data, size_t bytes, unsigned int limit_ms) {
    const uint8_t* from = (const uint8_t*)data;
    pa_threaded_mainloop_lock(pb->mainloop);
    pb->error[0] = '\0';
    int rc = pulse_playback_check(pb);
    while (rc == 0 && bytes > 0U) {
        size_t room = pa_stream_writable_size(pb->stream);
        if (pb->timed_out) {
            rc = PA_ERR_TIMEOUT; /* also when the server asks for audio on the same wakeup */
        } else if (room == (size_t)-1) {
            rc = pulse_playback_context_error(pb, PA_ERR_BADSTATE);
        } else if (room > 0U) {
            pulse_playback_stop_deadline(pb); /* the server takes audio: the next wait has its whole time */
            room = room < bytes ? room : bytes;
            if (pa_stream_write(pb->stream, from, room, NULL, 0, PA_SEEK_RELATIVE) < 0) {
                rc = pulse_playback_context_error(pb, PA_ERR_BADSTATE);
            }
            from += room;
            bytes -= room;
        } else {
            if (limit_ms != 0U && pb->deadline == NULL) {
                rc = pulse_playback_start_deadline(pb, limit_ms);
            }
            if (rc == 0) {
                pa_threaded_mainloop_wait(pb->mainloop);
                rc = pulse_playback_check(pb);
            }
        }
    }
    pulse_playback_stop_deadline(pb);
    rc = pulse_playback_result(pb, rc);
    pa_threaded_mainloop_unlock(pb->mainloop);
    return rc;
}

int
pulse_playback_drain(struct pulse_playback* pb, unsigned int limit_ms) {
    pa_threaded_mainloop_lock(pb->mainloop);
    pb->error[0] = '\0';
    pb->drained = 0;
    int rc = pulse_playback_check(pb);
    if (rc == 0 && limit_ms != 0U) {
        rc = pulse_playback_start_deadline(pb, limit_ms);
    }
    if (rc == 0) {
        rc = pulse_playback_finish(pb, pa_stream_drain(pb->stream, pulse_playback_drained_cb, pb));
    }
    if (rc == 0 && !pb->drained) {
        rc = pulse_playback_context_error(pb, PA_ERR_UNKNOWN);
    }
    pulse_playback_stop_deadline(pb);
    rc = pulse_playback_result(pb, rc);
    pa_threaded_mainloop_unlock(pb->mainloop);
    return rc;
}

int
pulse_playback_alive(struct pulse_playback* pb) {
    pa_threaded_mainloop_lock(pb->mainloop);
    pb->error[0] = '\0';
    const int rc = pulse_playback_result(pb, pulse_playback_check(pb));
    pa_threaded_mainloop_unlock(pb->mainloop);
    return rc == 0;
}

void
pulse_playback_interrupt(struct pulse_playback* pb) {
    pa_threaded_mainloop_lock(pb->mainloop);
    pb->interrupted = 1;
    pa_threaded_mainloop_signal(pb->mainloop, 0);
    pa_threaded_mainloop_unlock(pb->mainloop);
}

void
pulse_playback_cancel(struct pulse_playback* pb) {
    pa_threaded_mainloop_lock(pb->mainloop);
    pb->cancelled = 1;
    pa_threaded_mainloop_signal(pb->mainloop, 0);
    pa_threaded_mainloop_unlock(pb->mainloop);
}

const char*
pulse_playback_error(const struct pulse_playback* pb) {
    return pb->error;
}

void
pulse_playback_free(struct pulse_playback* pb) {
    if (pb == NULL) {
        return;
    }
    if (pb->mainloop != NULL) {
        pulse_playback_shut(pb);
        pa_threaded_mainloop_stop(pb->mainloop);
        pa_threaded_mainloop_free(pb->mainloop);
    }
    free(pb);
}
