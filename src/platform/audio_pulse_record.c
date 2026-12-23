// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief A PulseAudio record stream whose queued audio can be read without waiting (issue #834; audio_pulse_record.h).
 *
 * The context, the stream, their callbacks and the blocking read follow pa_simple (libpulse's simple.c), so the audio
 * read and the errors met are pa_simple's: the same latency flag, the same wait on the mainloop for audio, the same
 * check that the context and the stream are still up, the same skip of a hole in the stream.
 */

#include "audio_pulse_record.h"

#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/audio.h>
#include <pulse/context.h>
#include <pulse/def.h>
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

/* How long an open waits for the server once pa_context_connect() returned: for its context to connect, for a pinned
   open's default-source query, then for the stream to be ready. A server that does not answer (stalled, or a socket
   nobody serves) fails the open with PA_ERR_TIMEOUT instead of holding its caller (issue #947). The bound covers the
   waits after the context is created and pa_context_connect() returned: libpulse can block before that, outside it
   (pa_context_new() may ask the X11 display for client settings). A pinned open connects without autospawn, so
   libpulse starts no daemon itself (a socket the service manager listens on can still start one, which the open then
   waits for within the bound); an ordinary open keeps pa_simple_new()'s autospawn, and a daemon libpulse starts and
   waits for inside pa_context_connect() is outside the bound. */
#define PULSE_RECORD_OPEN_TIMEOUT_US (5ULL * PA_USEC_PER_SEC)

struct pulse_record {
    pa_threaded_mainloop* mainloop;
    pa_context* context;
    pa_stream* stream;
    /* The fragment pa_stream_peek() handed over and the reads have not used up (NULL: none): its bytes left, from
       `index` on. It is dropped (pa_stream_drop()) once used up. */
    const uint8_t* data;
    size_t len;
    size_t index;
    /* Audio the stream lost or skipped since it opened (issue #947): a hole skipped, a suspend of its source, a move
       to another one. Read and written with the mainloop lock held (its callbacks run under it). */
    uint64_t losses;
    /* A pinned stream (PA_STREAM_DONT_MOVE), and whether the server moved it anyway (a server can override the pin):
       from then on it records another source, so every read fails (PA_ERR_KILLED, as when the server ends a pinned
       stream whose source went), one that would return audio an input discard kept included
       (pulse_record_moved_off()). moved_off is under the mainloop lock; pinned is set by the open, before it returns,
       and never changed. */
    int pinned;
    int moved_off;
    /* The open's deadline (PULSE_RECORD_OPEN_TIMEOUT_US): its timer while the open waits, and whether it fired. */
    pa_time_event* deadline;
    int timed_out;
    /* A pinned open of the default source: the server's default source as it is at the open, by name
       (pulse_record_default_source_locked()), "" until the server says; default_source_bad when it named none, or one
       too long to open by; default_source_err the error of a query the server answered with a failure (0: none). */
    char default_source[DSD_AUDIO_DEVICE_NAME_MAX + 1];
    int default_source_bad;
    int default_source_err;
};

/* Every state change and every arrival of audio wakes a thread waiting on the mainloop. */
static void
pulse_record_context_cb(pa_context* context, void* userdata) {
    (void)context;
    pa_threaded_mainloop_signal(((struct pulse_record*)userdata)->mainloop, 0);
}

static void
pulse_record_stream_cb(pa_stream* stream, void* userdata) {
    (void)stream;
    pa_threaded_mainloop_signal(((struct pulse_record*)userdata)->mainloop, 0);
}

static void
pulse_record_read_cb(pa_stream* stream, size_t bytes, void* userdata) {
    (void)stream;
    (void)bytes;
    pa_threaded_mainloop_signal(((struct pulse_record*)userdata)->mainloop, 0);
}

/* The source the stream records stopped delivering (suspended): the audio from then until it resumes is lost. Its
   resume, which this also hears, loses nothing more. Mainloop thread, lock held. */
static void
pulse_record_suspended_cb(pa_stream* stream, void* userdata) {
    struct pulse_record* rec = (struct pulse_record*)userdata;
    if (pa_stream_is_suspended(stream) > 0) {
        rec->losses++;
    }
    pa_threaded_mainloop_signal(rec->mainloop, 0);
}

/* The server moved the stream to another source: what it records from now is another device's. A pinned stream that
   moved anyway fails, so no read returns the other source's audio. Mainloop thread, lock held. */
static void
pulse_record_moved_cb(pa_stream* stream, void* userdata) {
    (void)stream;
    struct pulse_record* rec = (struct pulse_record*)userdata;
    rec->losses++;
    if (rec->pinned) {
        rec->moved_off = 1;
    }
    pa_threaded_mainloop_signal(rec->mainloop, 0);
}

/* The open's deadline passed: the waits for the context and the stream give up. Mainloop thread, lock held. */
static void
pulse_record_deadline_cb(pa_mainloop_api* api, pa_time_event* event, const struct timeval* tv, void* userdata) {
    (void)api;
    (void)event;
    (void)tv;
    struct pulse_record* rec = (struct pulse_record*)userdata;
    rec->timed_out = 1;
    pa_threaded_mainloop_signal(rec->mainloop, 0);
}

/* The context's error, or @p fallback when it reports none. */
static int
pulse_record_error_or(const pa_context* context, int fallback) {
    const int e = pa_context_errno(context);
    return e != PA_OK ? e : fallback;
}

/* Whether the context and the stream are up; if not, the error in @p err: the context's own when either failed,
   PA_ERR_BADSTATE when it ended, PA_ERR_KILLED when a pinned stream was moved to another source. Mainloop lock held. */
static int
pulse_record_alive_locked(const struct pulse_record* rec, int* err) {
    if (rec->moved_off) {
        *err = PA_ERR_KILLED;
        return 0;
    }
    const pa_context_state_t cstate = pa_context_get_state(rec->context);
    const pa_stream_state_t sstate = pa_stream_get_state(rec->stream);
    if (PA_CONTEXT_IS_GOOD(cstate) && PA_STREAM_IS_GOOD(sstate)) {
        return 1;
    }
    *err =
        (cstate == PA_CONTEXT_FAILED || sstate == PA_STREAM_FAILED) ? pa_context_errno(rec->context) : PA_ERR_BADSTATE;
    return 0;
}

/* Make rec->data the next fragment the client holds, without waiting: 1 when it holds bytes, 0 when the client holds
   none now, -1 on error. A hole in the stream is skipped. Mainloop lock held. */
static int
pulse_record_peek_locked(struct pulse_record* rec, int* err) {
    while (rec->data == NULL) {
        const void* data = NULL;
        size_t len = 0U;
        if (pa_stream_peek(rec->stream, &data, &len) < 0) {
            *err = pa_context_errno(rec->context);
            return -1;
        }
        if (len == 0U) {
            return 0;
        }
        if (data == NULL) {
            /* A hole: audio missing from the stream at the read index (the stream does not say why). Skipped, and
               counted. */
            rec->losses++;
            if (pa_stream_drop(rec->stream) < 0) {
                *err = pa_context_errno(rec->context);
                return -1;
            }
            continue;
        }
        rec->data = (const uint8_t*)data;
        rec->len = len;
        rec->index = 0U;
    }
    return 1;
}

/* Copy up to @p bytes of the fragment held into @p out, dropping it once used up: the bytes copied, or -1 on error.
   Mainloop lock held. */
static long
pulse_record_take_locked(struct pulse_record* rec, uint8_t* out, size_t bytes, int* err) {
    const size_t n = rec->len < bytes ? rec->len : bytes;
    DSD_MEMCPY(out, rec->data + rec->index, n);
    rec->index += n;
    rec->len -= n;
    if (rec->len == 0U) {
        rec->data = NULL;
        rec->index = 0U;
        if (pa_stream_drop(rec->stream) < 0) {
            *err = pa_context_errno(rec->context);
            return -1;
        }
    }
    return (long)n;
}

/* Wait until the context is ready: 0, or -1 when it failed or ended, or the open's deadline passed (PA_ERR_TIMEOUT).
   A deadline that fired wins over a context that got ready on the same wakeup, so nothing more is asked of the server
   once it passed. Mainloop lock held. */
static int
pulse_record_wait_context_locked(const struct pulse_record* rec, int* err) {
    for (;;) {
        const pa_context_state_t state = pa_context_get_state(rec->context);
        if (!PA_CONTEXT_IS_GOOD(state)) {
            *err = pa_context_errno(rec->context);
            return -1;
        }
        if (rec->timed_out) {
            *err = PA_ERR_TIMEOUT;
            return -1;
        }
        if (state == PA_CONTEXT_READY) {
            return 0;
        }
        pa_threaded_mainloop_wait(rec->mainloop);
    }
}

/* Wait until the stream is ready: 0, or -1 when it failed or ended, or the open's deadline passed (PA_ERR_TIMEOUT).
   A deadline that fired wins over a stream that got ready on the same wakeup. Mainloop lock held. */
static int
pulse_record_wait_stream_locked(const struct pulse_record* rec, int* err) {
    for (;;) {
        const pa_stream_state_t state = pa_stream_get_state(rec->stream);
        if (!PA_STREAM_IS_GOOD(state)) {
            *err = pa_context_errno(rec->context);
            return -1;
        }
        if (rec->timed_out) {
            *err = PA_ERR_TIMEOUT;
            return -1;
        }
        if (state == PA_STREAM_READY) {
            return 0;
        }
        pa_threaded_mainloop_wait(rec->mainloop);
    }
}

/* The server's answer to pulse_record_default_source_locked(): its default source's name, or (no @p info) the error
   the query failed with. Mainloop thread, lock held. */
static void
pulse_record_server_info_cb(pa_context* context, const pa_server_info* info, void* userdata) {
    (void)context; /* rec->context, the one context the query went to */
    struct pulse_record* rec = (struct pulse_record*)userdata;
    if (info == NULL) {
        rec->default_source_err = pulse_record_error_or(rec->context, PA_ERR_UNKNOWN);
        pa_threaded_mainloop_signal(rec->mainloop, 0);
        return;
    }
    const char* name = info->default_source_name;
    if (name == NULL || name[0] == '\0' || strlen(name) > DSD_AUDIO_DEVICE_NAME_MAX) {
        rec->default_source_bad = 1;
    } else {
        DSD_SNPRINTF(rec->default_source, sizeof rec->default_source, "%s", name);
    }
    pa_threaded_mainloop_signal(rec->mainloop, 0);
}

/* For a pinned open with no source named: ask the server for its default source now, within the open's deadline, so
   the stream connects to that source by name and is pinned to it (with no name, the server's stream-restore rules,
   not the default, would choose the source the pin then holds). 0 with the name in rec->default_source, or -1 with
   @p err set: the context's error when it failed, or when the query failed or was cancelled (a disconnect cancels
   it); PA_ERR_TIMEOUT when the deadline fired first, even on the wakeup that brought the answer; PA_ERR_NOENTITY only
   when the server answered and named no default source, or one too long to open by. Context ready, mainloop lock
   held. */
static int
pulse_record_default_source_locked(struct pulse_record* rec, int* err) {
    pa_operation* op = pa_context_get_server_info(rec->context, pulse_record_server_info_cb, rec);
    if (op == NULL) {
        *err = pa_context_errno(rec->context);
        return -1;
    }
    int rc = 0;
    for (;;) {
        const pa_operation_state_t state = pa_operation_get_state(op);
        if (!PA_CONTEXT_IS_GOOD(pa_context_get_state(rec->context))) {
            *err = pa_context_errno(rec->context);
            rc = -1;
            break;
        }
        if (rec->timed_out) {
            if (state == PA_OPERATION_RUNNING) {
                pa_operation_cancel(op);
            }
            *err = PA_ERR_TIMEOUT;
            rc = -1;
            break;
        }
        if (state != PA_OPERATION_RUNNING) {
            if (state != PA_OPERATION_DONE) {
                *err = pulse_record_error_or(rec->context, PA_ERR_BADSTATE);
                rc = -1;
            }
            break;
        }
        pa_threaded_mainloop_wait(rec->mainloop);
    }
    pa_operation_unref(op);
    if (rc == 0 && rec->default_source_err != 0) {
        *err = rec->default_source_err;
        rc = -1;
    } else if (rc == 0 && (rec->default_source_bad || rec->default_source[0] == '\0')) {
        *err = PA_ERR_NOENTITY;
        rc = -1;
    }
    return rc;
}

/* A pinned stream once ready: whether the server attached it to @p dev, the source it was connected to by name.
   PA_STREAM_DONT_MOVE holds a stream on the source it is attached to and says nothing of which source that is: a
   session policy can route the stream to another as it connects, and no move is reported then. 0 when the stream
   records @p dev; -1 otherwise, with @p err PA_ERR_KILLED when it records another source (as a pinned stream moved
   later fails), or the context's error (PA_ERR_NOTSUPPORTED when it reports none) when the stream cannot name its
   source. Mainloop lock held. */
static int
pulse_record_check_source_locked(const struct pulse_record* rec, const char* dev, int* err) {
    const char* attached = pa_stream_get_device_name(rec->stream);
    if (attached == NULL) {
        *err = pulse_record_error_or(rec->context, PA_ERR_NOTSUPPORTED);
        return -1;
    }
    if (strcmp(attached, dev) != 0) {
        *err = PA_ERR_KILLED;
        return -1;
    }
    return 0;
}

/* Whether @p dev starts as atoi() reads a number: blanks, a sign, a digit. */
static int
pulse_record_starts_as_number(const char* dev) {
    dev += strspn(dev, " \t\n\v\f\r");
    if (*dev == '+' || *dev == '-') {
        dev++;
    }
    return *dev >= '0' && *dev <= '9';
}

/* A stream that is not pinned, once ready, opened by a @p dev that starts as a number: 0 when it records the source of
   that name or index, else -1 with PA_ERR_NOENTITY in @p err. PipeWire takes what atoi() reads from a name for an
   index, and 0 for the default source, so it records source 57 for "57abc", "+57abc" and " 57abc", and the default for
   "0" (measured on 1.6). Another name nobody has fails on every server. Mainloop lock held. */
static int
pulse_record_check_number_locked(const struct pulse_record* rec, const char* dev, int* err) {
    if (dev == NULL || !pulse_record_starts_as_number(dev)) {
        return 0;
    }
    const char* attached = pa_stream_get_device_name(rec->stream);
    if (attached == NULL) {
        *err = pulse_record_error_or(rec->context, PA_ERR_NOTSUPPORTED);
        return -1;
    }
    char index[16];
    DSD_SNPRINTF(index, sizeof index, "%lu", (unsigned long)pa_stream_get_device_index(rec->stream));
    if (strcmp(attached, dev) != 0 && strcmp(index, dev) != 0) {
        *err = PA_ERR_NOENTITY;
        return -1;
    }
    return 0;
}

/* Stop the open's deadline timer, if it runs. Mainloop lock held (or the mainloop stopped). */
static void
pulse_record_deadline_free_locked(struct pulse_record* rec) {
    if (rec->deadline != NULL) {
        const pa_mainloop_api* api = pa_threaded_mainloop_get_api(rec->mainloop);
        api->time_free(rec->deadline);
        rec->deadline = NULL;
    }
}

/* With the mainloop running and its lock held: the context connected and ready, then the stream, both within the
   open's deadline. 0 or -1. */
static int
pulse_record_connect_locked(struct pulse_record* rec, const char* dev, const pa_sample_spec* spec,
                            const pa_buffer_attr* attr, int pin, int* err) {
    rec->deadline = pa_context_rttime_new(rec->context, pa_rtclock_now() + PULSE_RECORD_OPEN_TIMEOUT_US,
                                          pulse_record_deadline_cb, rec);
    if (rec->deadline == NULL) {
        *err = PA_ERR_INTERNAL; /* libpulse reports no error for it */
        return -1;
    }
    if (pulse_record_wait_context_locked(rec, err) != 0) {
        return -1;
    }
    if (pin && (dev == NULL || dev[0] == '\0')) {
        if (pulse_record_default_source_locked(rec, err) != 0) {
            return -1;
        }
        dev = rec->default_source;
    }
    rec->stream = pa_stream_new(rec->context, "Audio Input", spec, NULL);
    if (rec->stream == NULL) {
        *err = pa_context_errno(rec->context);
        return -1;
    }
    pa_stream_set_state_callback(rec->stream, pulse_record_stream_cb, rec);
    pa_stream_set_read_callback(rec->stream, pulse_record_read_cb, rec);
    pa_stream_set_suspended_callback(rec->stream, pulse_record_suspended_cb, rec);
    pa_stream_set_moved_callback(rec->stream, pulse_record_moved_cb, rec);
    rec->pinned = pin;
    /* An unpinned stream connects with the latency flag pa_simple_new() sets, which has the server size its source
       latency to the fragment asked for. The timing flags it sets beside it serve pa_simple_get_latency() only, and
       nothing here reads the latency. A pinned stream stays on the source it opened on (the one named, or the default
       one at the open): the server ends it rather than move it to another when that source goes. It connects with
       PA_STREAM_DONT_MOVE alone, without the latency flag (the two together are no value of the flags enum), so its
       source's latency is not sized to the fragment: the source keeps the latency it runs at. For both, the fragment
       size in @p attr is a request: the server may settle on another (pa_stream_get_buffer_attr() gives the size in
       force), and the reads take whatever blocks it sends. */
    const int connected =
        pa_stream_connect_record(rec->stream, dev, attr, pin ? PA_STREAM_DONT_MOVE : PA_STREAM_ADJUST_LATENCY);
    if (connected < 0) {
        *err = pa_context_errno(rec->context);
        return -1;
    }
    if (pulse_record_wait_stream_locked(rec, err) != 0) {
        return -1;
    }
    if (!pin) {
        return pulse_record_check_number_locked(rec, dev, err);
    }
    /* The server can move the stream while the open waits, away and back included: its name then matches, but the
       move is latched and every read would fail, so the open fails now (PA_ERR_KILLED, as a read would). */
    if (rec->moved_off) {
        *err = PA_ERR_KILLED;
        return -1;
    }
    return pulse_record_check_source_locked(rec, dev, err);
}

struct pulse_record*
pulse_record_open(const char* app, const char* dev, const pa_sample_spec* spec, const pa_buffer_attr* attr, int pin,
                  int* err) {
    *err = PA_ERR_INTERNAL;
    struct pulse_record* rec = (struct pulse_record*)calloc(1, sizeof(*rec));
    if (rec == NULL) {
        return NULL;
    }
    rec->mainloop = pa_threaded_mainloop_new();
    if (rec->mainloop == NULL) {
        pulse_record_free(rec);
        return NULL;
    }
    rec->context = pa_context_new(pa_threaded_mainloop_get_api(rec->mainloop), app);
    if (rec->context == NULL) {
        pulse_record_free(rec);
        return NULL;
    }
    pa_context_set_state_callback(rec->context, pulse_record_context_cb, rec);
    /* pa_simple_new() connects with autospawn, and libpulse may then start a daemon and wait for it inside
       pa_context_connect(), where no timer reaches. A pinned open connects without it, so libpulse starts no daemon
       there; a socket the service manager listens on can still start one, and the open waits for it within
       PULSE_RECORD_OPEN_TIMEOUT_US. An ordinary one keeps autospawn, as before. pa_context_new() above can block too
       (it may ask the X11 display for client settings), before any timer exists: outside the bound for both. */
    if (pa_context_connect(rec->context, NULL, pin ? PA_CONTEXT_NOAUTOSPAWN : PA_CONTEXT_NOFLAGS, NULL) < 0) {
        *err = pa_context_errno(rec->context);
        pulse_record_free(rec);
        return NULL;
    }
    pa_threaded_mainloop_lock(rec->mainloop);
    const int rc = pa_threaded_mainloop_start(rec->mainloop) < 0
                       ? -1
                       : pulse_record_connect_locked(rec, dev, spec, attr, pin, err);
    pulse_record_deadline_free_locked(rec);
    pa_threaded_mainloop_unlock(rec->mainloop);
    if (rc != 0) {
        pulse_record_free(rec);
        return NULL;
    }
    *err = 0;
    return rec;
}

int
pulse_record_read(struct pulse_record* rec, void* data, size_t bytes, int* err) {
    uint8_t* out = (uint8_t*)data;
    int rc = 0;
    pa_threaded_mainloop_lock(rec->mainloop);
    while (bytes > 0U) {
        if (!pulse_record_alive_locked(rec, err)) {
            rc = -1;
            break;
        }
        const int held = pulse_record_peek_locked(rec, err);
        if (held < 0) {
            rc = -1;
            break;
        }
        if (held == 0) {
            /* No bound here, as in pa_simple_read(): the decoder's own reads wait for the source. */
            pa_threaded_mainloop_wait(rec->mainloop);
            continue;
        }
        const long took = pulse_record_take_locked(rec, out, bytes, err);
        if (took < 0) {
            rc = -1;
            break;
        }
        out += took;
        bytes -= (size_t)took;
    }
    pa_threaded_mainloop_unlock(rec->mainloop);
    return rc;
}

long
pulse_record_read_held(struct pulse_record* rec, void* data, size_t bytes, int* err) {
    uint8_t* out = (uint8_t*)data;
    long total = 0;
    pa_threaded_mainloop_lock(rec->mainloop);
    while (bytes > 0U) {
        if (!pulse_record_alive_locked(rec, err)) {
            total = -1;
            break;
        }
        const int held = pulse_record_peek_locked(rec, err);
        if (held <= 0) {
            total = held < 0 ? -1 : total;
            break;
        }
        const long took = pulse_record_take_locked(rec, out, bytes, err);
        if (took < 0) {
            total = -1;
            break;
        }
        out += took;
        bytes -= (size_t)took;
        total += took;
    }
    pa_threaded_mainloop_unlock(rec->mainloop);
    return total;
}

int
pulse_record_moved_off(struct pulse_record* rec, int* err) {
    if (!rec->pinned) {
        return 0; /* set by the open, before it returned, and never changed: only a pinned stream fails on a move */
    }
    pa_threaded_mainloop_lock(rec->mainloop);
    const int moved = rec->moved_off;
    pa_threaded_mainloop_unlock(rec->mainloop);
    if (moved) {
        *err = PA_ERR_KILLED;
        return 1;
    }
    return 0;
}

uint64_t
pulse_record_losses(struct pulse_record* rec) {
    pa_threaded_mainloop_lock(rec->mainloop);
    const uint64_t losses = rec->losses;
    pa_threaded_mainloop_unlock(rec->mainloop);
    return losses;
}

void
pulse_record_free(struct pulse_record* rec) {
    if (rec == NULL) {
        return;
    }
    /* pa_simple_free()'s order: the mainloop thread stops first, so no callback runs while the rest goes. */
    if (rec->mainloop != NULL) {
        pa_threaded_mainloop_stop(rec->mainloop);
    }
    if (rec->stream != NULL) {
        pa_stream_unref(rec->stream);
    }
    if (rec->context != NULL) {
        pa_context_disconnect(rec->context);
        pa_context_unref(rec->context);
    }
    if (rec->mainloop != NULL) {
        pa_threaded_mainloop_free(rec->mainloop);
    }
    free(rec);
}
