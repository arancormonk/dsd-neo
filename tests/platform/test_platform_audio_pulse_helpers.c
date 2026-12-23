// SPDX-License-Identifier: GPL-3.0-or-later
// Coverage fixtures intentionally use private-source inclusion, synthetic sentinels,
// invalid-value negative vectors, or wrapper symbols to exercise guarded behavior.
// NOLINTBEGIN(bugprone-suspicious-include)
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <pulse/channelmap.h>
#include <pulse/context.h>
#include <pulse/def.h>
#include <pulse/error.h>
#include <pulse/introspect.h>
#include <pulse/mainloop-api.h>
#include <pulse/mainloop.h>
#include <pulse/operation.h>
#include <pulse/rtclock.h>
#include <pulse/sample.h>
#include <pulse/simple.h>
#include <pulse/stream.h>
#include <pulse/thread-mainloop.h>
#include <pulse/timeval.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <dsd-neo/platform/env.h>
#include <stdlib.h>
/* Issue #834: while set, every allocation the backend under test makes fails (the macro below renames its calls; the
   test's own go to the C library), so a discard is seen to lose no new audio when memory runs out. */
static int g_backend_alloc_fails;

static void*
backend_alloc(size_t bytes) {
    return g_backend_alloc_fails ? NULL : malloc(bytes);
}

#define malloc(bytes) backend_alloc(bytes)
#include "../../src/platform/audio_pulse.c"
#include "../../src/platform/audio_pulse_record.c"
#undef malloc
#include "audio_error_internal.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/platform/audio.h"
#include "dsd-neo/platform/audio_concealment.h"
#include "dsd-neo/platform/threading.h"
#include "dsd-neo/platform/timing.h"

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

static int g_pa_simple_new_fail;
static int g_pa_simple_new_calls;
static uint64_t g_pa_simple_new_delay_ns; /* how long an open takes on the fake clock */
static char g_pa_simple_new_dev[64];
static char g_pa_simple_new_app[64];
static int g_pa_simple_error;
/* The input's record stream (audio_pulse_record.c) over a fake threaded mainloop, context and stream. Its open fails
   at the connect, with g_pa_simple_error, when g_pa_simple_new_fail; a peek fails with it when g_pa_record_peek_fail;
   the stream reads as failed when g_pa_record_failed. */
static int g_pa_record_peek_fail;
static int g_pa_record_failed;
static int g_pa_record_peeks;
static int g_pa_record_frees;
static int g_pa_lock_depth;
/* The capture the input reads (issue #834): mono frames numbered from g_pa_capture_next, g_pa_capture_held of them held
   by the client, handed over in fragments of at most g_pa_fragment_frames (frames handed over stay held until dropped).
   A wait on the mainloop for audio (a read that found none held) takes 2 ms on the fake clock and brings 96 frames,
   unless the source stopped delivering (g_pa_capture_stopped: suspended during a retune): then nothing would ever come,
   so the wait is counted as one without end and the stream fails, which ends the read. Off unless g_pa_capture_on. */
static int g_pa_capture_on;
static int16_t g_pa_capture_next;
static size_t g_pa_capture_held;
static size_t g_pa_fragment_frames;
static int g_pa_capture_stopped;
static int g_pa_waits;
static int g_pa_unbounded_waits;
/* At the g_pa_overrun_at_peek-th peek from then on (0: never), the decoder is preempted for g_pa_overrun_ns on the
   fake clock, and the server's record queue overruns meanwhile (issue #834): it throws its oldest frames away, so what
   the client holds is g_pa_overrun_held frames numbered from g_pa_overrun_next. */
static int g_pa_overrun_at_peek;
static uint64_t g_pa_overrun_ns;
static int16_t g_pa_overrun_next;
static size_t g_pa_overrun_held;
/* The next peek finds a hole in the stream of this many bytes (issue #834), once. */
static size_t g_pa_hole_bytes;
/* Issue #947: the states the fake context and stream report while an open waits (a server that never answers keeps
   them connecting), the flags the record stream connected with, the open's deadline timer (armed, fired by a wait
   with no answer to come, freed), and the suspend and move callbacks the stream registered. */
static pa_context_state_t g_pa_context_state;
static pa_stream_state_t g_pa_stream_state;
static pa_stream_flags_t g_pa_connect_flags;
static int g_pa_deadlines_armed;
static int g_pa_deadlines_fired;
static int g_pa_deadlines_freed;
static pa_time_event_cb_t g_pa_deadline_cb;
static void* g_pa_deadline_userdata;
static int g_pa_suspended;
/* Issue #947: the objects an open acquires, counted as each is made and released, and whether the mainloop thread runs:
   a stream or context released while it runs could meet a callback, and the deadline timer must be freed under the
   mainloop lock. */
static int g_pa_mainloops_live;
static int g_pa_contexts_live;
static int g_pa_streams_live;
static int g_pa_mainloop_running;

/* The server's default source, as pa_context_get_server_info() answers (NULL: it names none), and the queries made.
   How the server meets the query (g_pa_server_info_mode): SERVER_INFO_ANSWERS, its answer delivered while the opener
   waits for it; SERVER_INFO_FAILS, a reply with no info, delivered the same way, and the context's error set to
   g_pa_server_info_error; SERVER_INFO_STALLS, no answer (the operation
   runs until cancelled); SERVER_INFO_DISCONNECTS, the context fails (its error g_pa_server_info_error) and cancels
   the operation before any answer; SERVER_INFO_CANCELLED, the operation ends cancelled with no answer while the
   context stays up (its error g_pa_server_info_error). The operation's state, its references and its
   cancellations. */
enum { SERVER_INFO_ANSWERS, SERVER_INFO_FAILS, SERVER_INFO_STALLS, SERVER_INFO_DISCONNECTS, SERVER_INFO_CANCELLED };

static const char* g_pa_default_source;
static int g_pa_server_info_queries;
static int g_pa_server_info_mode;
static int g_pa_server_info_error;
static pa_operation_state_t g_pa_operation_state;
static int g_pa_operations_live;
static int g_pa_operations_cancelled;
/* The flags the context connected with, the streams made, the contexts disconnected, and the mainloop signals given
   (a waiter wakes only on one). With g_pa_ready_at_deadline, the wakeup that fires the deadline also brings what the
   open waits for (the context or the stream ready, the server-info answer), as when the two land together. A stream
   event (g_pa_event_cb) the mainloop thread delivers, its lock held, before the next lock call returns. And the lock
   calls made. */
static pa_context_flags_t g_pa_context_connect_flags;
static int g_pa_streams_made;
static int g_pa_context_disconnects;
static int g_pa_signals;
static int g_pa_ready_at_deadline;
static pa_stream_notify_cb_t g_pa_event_cb;
static void* g_pa_event_userdata;
static int g_pa_lock_calls;
static pa_stream_notify_cb_t g_pa_suspended_cb;
static pa_stream_notify_cb_t g_pa_moved_cb;
static void* g_pa_stream_userdata;
/* A stream event the mainloop thread delivers right after the next unlock, taking the lock again for it, once
   (g_pa_unlock_event_cb, to g_pa_unlock_event_userdata). With g_pa_move_at_wait, the next wait of a read that found no
   audio held brings no audio but a move of the stream, once, and checks the move's callback signals the waiter. */
static pa_stream_notify_cb_t g_pa_unlock_event_cb;
static void* g_pa_unlock_event_userdata;
static int g_pa_move_at_wait;
/* The source the ready stream reports it records (pa_stream_get_device_name()): the one it connected to, or
   g_pa_attached_source when set (a session policy routed it elsewhere, no move reported); with g_pa_attached_unnamed,
   none, the context's error then g_pa_attached_error. And the times it was asked. */
static const char* g_pa_attached_source;
static int g_pa_attached_unnamed;
static int g_pa_attached_error;
static int g_pa_device_name_queries;
/* A server that answers the open (g_pa_ready_on_wait): a context or stream still connecting gets ready on the open's
   next wait, each told by the state callback the open registered (saved here), before any deadline. With
   g_pa_move_at_open, the server moves the stream, once, before it is ready (away and back: it then records the source
   it connected to). With g_pa_deadline_unavailable the deadline timer cannot be made, and with
   g_pa_server_info_unavailable the server-info query cannot be sent (the context's error g_pa_server_info_error). */
static int g_pa_ready_on_wait;
static int g_pa_move_at_open;
static int g_pa_deadline_unavailable;
static int g_pa_server_info_unavailable;
static pa_context_notify_cb_t g_pa_context_state_cb;
static void* g_pa_context_state_userdata;
static pa_stream_notify_cb_t g_pa_stream_state_cb;
static void* g_pa_stream_state_userdata;
static int g_pa_simple_write_fail;
static int g_pa_simple_write_calls;
static int g_pa_simple_drain_fail;
static int g_pa_simple_drain_calls;
static uint32_t g_pa_simple_new_prebuf; /* the last open's */
/* A device that is suspended: a drain waits until the test lets it go. */
static pthread_mutex_t g_stall_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_stall_cv = PTHREAD_COND_INITIALIZER;
static int g_stalled;
static int g_pa_simple_free_calls;

static void
reset_pa_simple_fakes(void) {
    g_pa_simple_new_fail = 0;
    g_pa_simple_new_calls = 0;
    g_pa_simple_new_delay_ns = 0;
    g_pa_simple_new_dev[0] = '\0';
    g_pa_simple_new_app[0] = '\0';
    g_pa_simple_error = 0;
    g_pa_record_peek_fail = 0;
    g_pa_record_failed = 0;
    g_pa_record_peeks = 0;
    g_pa_record_frees = 0;
    g_pa_lock_depth = 0;
    g_pa_capture_on = 0;
    g_pa_capture_next = 0;
    g_pa_capture_held = 0U;
    g_pa_fragment_frames = 100U;
    g_pa_capture_stopped = 0;
    g_pa_waits = 0;
    g_pa_unbounded_waits = 0;
    g_pa_overrun_at_peek = 0;
    g_pa_overrun_ns = 0U;
    g_pa_overrun_next = 0;
    g_pa_overrun_held = 0U;
    g_pa_hole_bytes = 0U;
    g_pa_context_state = PA_CONTEXT_READY;
    g_pa_stream_state = PA_STREAM_READY;
    g_pa_connect_flags = PA_STREAM_NOFLAGS;
    g_pa_deadlines_armed = 0;
    g_pa_deadlines_fired = 0;
    g_pa_deadlines_freed = 0;
    g_pa_deadline_cb = NULL;
    g_pa_deadline_userdata = NULL;
    g_pa_suspended = 0;
    g_pa_default_source = "fake.default.source";
    g_pa_server_info_queries = 0;
    g_pa_server_info_mode = SERVER_INFO_ANSWERS;
    g_pa_server_info_error = 0;
    g_pa_operation_state = PA_OPERATION_DONE;
    g_pa_operations_live = 0;
    g_pa_operations_cancelled = 0;
    g_pa_context_connect_flags = PA_CONTEXT_NOFAIL; /* any value no open passes */
    g_pa_streams_made = 0;
    g_pa_context_disconnects = 0;
    g_pa_signals = 0;
    g_pa_ready_at_deadline = 0;
    g_pa_event_cb = NULL;
    g_pa_event_userdata = NULL;
    g_pa_lock_calls = 0;
    g_pa_suspended_cb = NULL;
    g_pa_moved_cb = NULL;
    g_pa_stream_userdata = NULL;
    g_pa_unlock_event_cb = NULL;
    g_pa_unlock_event_userdata = NULL;
    g_pa_move_at_wait = 0;
    g_pa_attached_source = NULL;
    g_pa_attached_unnamed = 0;
    g_pa_attached_error = 0;
    g_pa_device_name_queries = 0;
    g_pa_ready_on_wait = 0;
    g_pa_move_at_open = 0;
    g_pa_deadline_unavailable = 0;
    g_pa_server_info_unavailable = 0;
    g_pa_context_state_cb = NULL;
    g_pa_context_state_userdata = NULL;
    g_pa_stream_state_cb = NULL;
    g_pa_stream_state_userdata = NULL;
    g_pa_simple_write_fail = 0;
    g_pa_simple_write_calls = 0;
    g_pa_simple_drain_fail = 0;
    g_pa_simple_drain_calls = 0;
}

/* The device recovery's clock (audio_output_recovery.h), set by the tests. */
static uint64_t g_now_ns = 1000000000ULL;
/* The next clock read is late (issue #834): the clock moves this far first, while the capture holds
   g_late_clock_frames more, once. */
static uint64_t g_late_clock_ns;
static size_t g_late_clock_frames;

uint64_t
dsd_time_monotonic_ns(void) {
    if (g_late_clock_ns > 0U) {
        g_now_ns += g_late_clock_ns;
        g_pa_capture_held += g_late_clock_frames;
        g_late_clock_ns = 0U;
        g_late_clock_frames = 0U;
    }
    return g_now_ns;
}

/* dsd_thread_create()'s SIGTSTP halves (threading_posix.c): no assertion here reads a thread's signal mask. */
void
dsd_thread_create_stop_hold(void) {}

int
dsd_thread_create_stop_release(int rc) {
    return rc;
}

/* The blocking drain runs on a thread of its own: the lock and the condition are real on that thread, and on the test's
   while it drains (g_real_sync); not else, since the rest of the test drives the pump inline on streams it never
   initialized. */
static int g_real_sync;
static pthread_t g_main_thread;

static int
real_sync(void) {
    return !pthread_equal(pthread_self(), g_main_thread) || g_real_sync;
}

int
dsd_mutex_init(dsd_mutex_t* mutex) {
    return real_sync() ? pthread_mutex_init(mutex, NULL) : 0;
}

void
dsd_thread_yield(void) {
    /* Nothing to yield to: this test drives the pump body inline. */
}

int
dsd_mutex_destroy(dsd_mutex_t* mutex) {
    return real_sync() ? pthread_mutex_destroy(mutex) : 0;
}

int
dsd_mutex_lock(dsd_mutex_t* mutex) {
    return real_sync() ? pthread_mutex_lock(mutex) : 0;
}

int
dsd_mutex_unlock(dsd_mutex_t* mutex) {
    return real_sync() ? pthread_mutex_unlock(mutex) : 0;
}

int
dsd_cond_init(dsd_cond_t* cond) {
    return real_sync() ? pthread_cond_init(cond, NULL) : 0;
}

int
dsd_cond_destroy(dsd_cond_t* cond) {
    return real_sync() ? pthread_cond_destroy(cond) : 0;
}

int
dsd_cond_signal(dsd_cond_t* cond) {
    return real_sync() ? pthread_cond_signal(cond) : 0;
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

/* A wait with no one to wake it runs its whole timeout: the fake clock moves on by it. */
int
dsd_cond_timedwait(dsd_cond_t* cond, dsd_mutex_t* mutex, unsigned int timeout_ms) {
    (void)cond;
    (void)mutex;
    g_now_ns += (uint64_t)timeout_ms * 1000000ULL;
    return 0;
}

/* The blocking drain's wait. On a device that plays it lasts until the drain ends, however late its thread is scheduled;
   on one that does not (g_stalled) the deadline passes at once, on the fake clock. */
int
dsd_cond_init_monotonic(dsd_cond_t* cond) {
    return pthread_cond_init(cond, NULL);
}

int
dsd_cond_timedwait_monotonic(dsd_cond_t* cond, dsd_mutex_t* mutex, uint64_t deadline_ns) {
    (void)pthread_mutex_lock(&g_stall_mu);
    const int stalled = g_stalled;
    (void)pthread_mutex_unlock(&g_stall_mu);
    if (!stalled) {
        return pthread_cond_wait(cond, mutex);
    }
    assert(deadline_ns > g_now_ns);
    g_now_ns = deadline_ns;
    return ETIMEDOUT;
}

int
audio_conceal_init(struct audio_conceal_state* cs, size_t buffer_frames, int channels) {
    (void)cs;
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

pa_simple*
pa_simple_new(const char* server, const char* name, pa_stream_direction_t dir, const char* dev, const char* stream_name,
              const pa_sample_spec* ss, const pa_channel_map* map, const pa_buffer_attr* attr, int* error) {
    (void)server;
    (void)dir;
    (void)stream_name;
    (void)ss;
    (void)map;
    g_pa_simple_new_prebuf = attr != NULL ? attr->prebuf : 0U;
    g_pa_simple_new_calls++;
    g_now_ns += g_pa_simple_new_delay_ns;
    DSD_SNPRINTF(g_pa_simple_new_dev, sizeof(g_pa_simple_new_dev), "%s", dev ? dev : "");
    DSD_SNPRINTF(g_pa_simple_new_app, sizeof(g_pa_simple_new_app), "%s", name ? name : "");
    if (g_pa_simple_new_fail) {
        if (error != NULL) {
            *error = g_pa_simple_error;
        }
        return NULL;
    }
    if (error != NULL) {
        *error = 0;
    }
    return (pa_simple*)0x1;
}

void
pa_simple_free(pa_simple* s) {
    (void)s;
    (void)pthread_mutex_lock(&g_stall_mu);
    g_pa_simple_free_calls++;
    (void)pthread_cond_broadcast(&g_stall_cv);
    (void)pthread_mutex_unlock(&g_stall_mu);
}

/* ---- The fake record stream (audio_pulse_record.c) ---- */

static char g_fake_mainloop;
static char g_fake_context;
static char g_fake_stream;
static pa_mainloop_api g_fake_api;
static int16_t g_fake_fragment[4096];
static size_t g_fake_fragment_out; /* frames handed over by the last peek and not dropped yet */
static size_t g_fake_hole_out;     /* bytes of a hole handed over and not dropped yet */

pa_threaded_mainloop*
pa_threaded_mainloop_new(void) {
    g_pa_mainloops_live++;
    return (pa_threaded_mainloop*)&g_fake_mainloop;
}

void
pa_threaded_mainloop_free(pa_threaded_mainloop* m) {
    (void)m;
    assert(!g_pa_mainloop_running);
    g_pa_mainloops_live--;
    g_pa_record_frees++;
}

int
pa_threaded_mainloop_start(pa_threaded_mainloop* m) {
    (void)m;
    g_pa_mainloop_running = 1;
    return 0;
}

void
pa_threaded_mainloop_stop(pa_threaded_mainloop* m) {
    (void)m;
    assert(g_pa_lock_depth == 0);
    g_pa_mainloop_running = 0;
}

/* The lock: a stream event the mainloop thread is delivering (g_pa_event_cb) completes, under the lock, before the
   caller gets it. */
void
pa_threaded_mainloop_lock(pa_threaded_mainloop* m) {
    (void)m;
    g_pa_lock_calls++;
    g_pa_lock_depth++;
    if (g_pa_event_cb != NULL) {
        const pa_stream_notify_cb_t cb = g_pa_event_cb;
        g_pa_event_cb = NULL;
        cb((pa_stream*)&g_fake_stream, g_pa_event_userdata);
    }
}

/* The unlock: a stream event due at it (g_pa_unlock_event_cb) is delivered by the mainloop thread, which takes the lock
   for it once the caller released it. */
void
pa_threaded_mainloop_unlock(pa_threaded_mainloop* m) {
    (void)m;
    assert(g_pa_lock_depth > 0);
    g_pa_lock_depth--;
    if (g_pa_unlock_event_cb != NULL && g_pa_lock_depth == 0) {
        const pa_stream_notify_cb_t cb = g_pa_unlock_event_cb;
        g_pa_unlock_event_cb = NULL;
        g_pa_lock_depth++;
        cb((pa_stream*)&g_fake_stream, g_pa_unlock_event_userdata);
        g_pa_lock_depth--;
    }
}

static void fake_server_info_answer(void);
static void fake_server_info_reply(void);

/* A read that found no audio held waits here for the source. An open waits here for the server: a server-info query
   the server answers (or fails) gets its reply here, which wakes the open only if the reply's callback signals the
   mainloop (a real waiter sleeps until a signal); one that never answers (its context or stream still connecting, its
   server-info query unanswered) wakes only when the open's deadline fires, and only if the deadline's callback
   signals. With g_pa_ready_on_wait, a context or stream still connecting gets ready on the wait instead, told by its
   state callback, which must signal. */
void
pa_threaded_mainloop_wait(pa_threaded_mainloop* m) {
    (void)m;
    assert(g_pa_lock_depth == 1);
    g_pa_waits++;
    if (g_pa_operation_state == PA_OPERATION_RUNNING
        && (g_pa_server_info_mode == SERVER_INFO_ANSWERS || g_pa_server_info_mode == SERVER_INFO_FAILS)) {
        const int signals = g_pa_signals;
        fake_server_info_reply();
        assert(g_pa_signals > signals);
        return;
    }
    if (g_pa_ready_on_wait && g_pa_context_state != PA_CONTEXT_READY) {
        assert(g_pa_context_state_cb != NULL);
        const int signals = g_pa_signals;
        g_pa_context_state = PA_CONTEXT_READY;
        g_pa_context_state_cb((pa_context*)&g_fake_context, g_pa_context_state_userdata);
        assert(g_pa_signals > signals);
        return;
    }
    if (g_pa_ready_on_wait && g_pa_stream_state != PA_STREAM_READY) {
        assert(g_pa_stream_state_cb != NULL && g_pa_streams_live == 1);
        if (g_pa_move_at_open) {
            g_pa_move_at_open = 0;
            g_pa_moved_cb((pa_stream*)&g_fake_stream, g_pa_stream_userdata);
        }
        const int signals = g_pa_signals;
        g_pa_stream_state = PA_STREAM_READY;
        g_pa_stream_state_cb((pa_stream*)&g_fake_stream, g_pa_stream_state_userdata);
        assert(g_pa_signals > signals);
        return;
    }
    if (g_pa_context_state != PA_CONTEXT_READY || g_pa_stream_state != PA_STREAM_READY
        || g_pa_operation_state == PA_OPERATION_RUNNING) {
        assert(g_pa_deadline_cb != NULL && g_pa_deadlines_fired < 1);
        g_pa_deadlines_fired++;
        const int signals = g_pa_signals;
        g_pa_deadline_cb(&g_fake_api, (pa_time_event*)&g_fake_api, NULL, g_pa_deadline_userdata);
        assert(g_pa_signals > signals);
        if (g_pa_ready_at_deadline) {
            g_pa_context_state = PA_CONTEXT_READY;
            g_pa_stream_state = PA_STREAM_READY;
            if (g_pa_operation_state == PA_OPERATION_RUNNING) {
                fake_server_info_answer();
            }
        }
        return;
    }
    if (g_pa_move_at_wait) {
        g_pa_move_at_wait = 0;
        const int signals = g_pa_signals;
        g_pa_moved_cb((pa_stream*)&g_fake_stream, g_pa_stream_userdata);
        assert(g_pa_signals > signals);
        return;
    }
    if (g_pa_capture_stopped) {
        g_pa_unbounded_waits++;
        g_pa_record_failed = 1;
        return;
    }
    g_now_ns += 2000000ULL;
    g_pa_capture_held += 96U;
}

void
pa_threaded_mainloop_signal(pa_threaded_mainloop* m, int wait_for_accept) {
    (void)m;
    (void)wait_for_accept;
    assert(g_pa_lock_depth > 0); /* callbacks run, and signal, under the lock */
    g_pa_signals++;
}

pa_mainloop_api*
pa_threaded_mainloop_get_api(pa_threaded_mainloop* m) {
    (void)m;
    return &g_fake_api;
}

pa_context*
pa_context_new(pa_mainloop_api* mainloop, const char* name) {
    (void)mainloop;
    DSD_SNPRINTF(g_pa_simple_new_app, sizeof(g_pa_simple_new_app), "%s", name ? name : "");
    g_pa_contexts_live++;
    return (pa_context*)&g_fake_context;
}

void
pa_context_set_state_callback(pa_context* c, pa_context_notify_cb_t cb, void* userdata) {
    (void)c;
    g_pa_context_state_cb = cb;
    g_pa_context_state_userdata = userdata;
}

int
pa_context_connect(pa_context* c, const char* server, pa_context_flags_t flags, const pa_spawn_api* api) {
    (void)c;
    (void)server;
    (void)api;
    g_pa_context_connect_flags = flags;
    g_pa_simple_new_calls++;
    return g_pa_simple_new_fail ? -1 : 0;
}

pa_context_state_t
pa_context_get_state(const pa_context* c) {
    (void)c;
    return g_pa_context_state;
}

pa_usec_t
pa_rtclock_now(void) {
    return 1000000U;
}

static void
fake_time_free(pa_time_event* e) {
    assert(e == (pa_time_event*)&g_fake_api);
    assert(g_pa_lock_depth == 1 || !g_pa_mainloop_running);
    g_pa_deadlines_freed++;
}

static char g_fake_operation;
static pa_server_info_cb_t g_fake_server_info_cb;
static void* g_fake_server_info_userdata;

/* The server's answer to the query in flight: its default source (the callback runs with the mainloop lock held, as on
   the mainloop thread), and the operation is done. */
static void
fake_server_info_answer(void) {
    pa_server_info info;
    DSD_MEMSET(&info, 0, sizeof info);
    info.default_source_name = g_pa_default_source;
    g_pa_operation_state = PA_OPERATION_DONE;
    g_fake_server_info_cb((pa_context*)&g_fake_context, &info, g_fake_server_info_userdata);
}

/* The reply a server that answers (or fails) the query gives, delivered while the opener waits: its answer, or a
   failure with no info and the context's error set. */
static void
fake_server_info_reply(void) {
    if (g_pa_server_info_mode == SERVER_INFO_ANSWERS) {
        fake_server_info_answer();
        return;
    }
    g_pa_simple_error = g_pa_server_info_error;
    g_pa_operation_state = PA_OPERATION_DONE;
    g_fake_server_info_cb((pa_context*)&g_fake_context, NULL, g_fake_server_info_userdata);
}

/* The query, met as g_pa_server_info_mode says: a reply comes only while the opener waits (fake_server_info_reply()),
   a disconnect or a cancellation here. */
pa_operation*
pa_context_get_server_info(pa_context* c, pa_server_info_cb_t cb, void* userdata) {
    (void)c;
    assert(g_pa_lock_depth == 1 && g_pa_operations_live == 0);
    g_pa_server_info_queries++;
    if (g_pa_server_info_unavailable) {
        g_pa_simple_error = g_pa_server_info_error;
        return NULL;
    }
    g_pa_operations_live++;
    g_fake_server_info_cb = cb;
    g_fake_server_info_userdata = userdata;
    g_pa_operation_state = PA_OPERATION_RUNNING;
    if (g_pa_server_info_mode == SERVER_INFO_DISCONNECTS) {
        g_pa_simple_error = g_pa_server_info_error;
        g_pa_context_state = PA_CONTEXT_FAILED;
        g_pa_operation_state = PA_OPERATION_CANCELLED;
    } else if (g_pa_server_info_mode == SERVER_INFO_CANCELLED) {
        g_pa_simple_error = g_pa_server_info_error;
        g_pa_operation_state = PA_OPERATION_CANCELLED;
    }
    return (pa_operation*)&g_fake_operation;
}

pa_operation_state_t
pa_operation_get_state(const pa_operation* o) {
    assert(o == (pa_operation*)&g_fake_operation && g_pa_operations_live == 1);
    return g_pa_operation_state;
}

void
pa_operation_unref(pa_operation* o) {
    assert(o == (pa_operation*)&g_fake_operation && g_pa_operations_live == 1);
    /* Released while it runs, its callback could still come, to a record the failed open freed. */
    assert(g_pa_operation_state != PA_OPERATION_RUNNING);
    g_pa_operations_live--;
}

void
pa_operation_cancel(pa_operation* o) {
    assert(o == (pa_operation*)&g_fake_operation && g_pa_operations_live == 1);
    g_pa_operations_cancelled++;
    g_pa_operation_state = PA_OPERATION_CANCELLED;
}

pa_time_event*
pa_context_rttime_new(const pa_context* c, pa_usec_t usec, pa_time_event_cb_t cb, void* userdata) {
    (void)c;
    assert(usec == 1000000U + 5U * PA_USEC_PER_SEC);
    if (g_pa_deadline_unavailable) {
        return NULL;
    }
    g_pa_deadlines_armed++;
    g_pa_deadline_cb = cb;
    g_pa_deadline_userdata = userdata;
    g_fake_api.time_free = fake_time_free;
    return (pa_time_event*)&g_fake_api;
}

int
pa_context_errno(const pa_context* c) {
    (void)c;
    return g_pa_simple_error;
}

void
pa_context_disconnect(pa_context* c) {
    (void)c;
    assert(!g_pa_mainloop_running);
    g_pa_context_disconnects++;
}

/* The context's callbacks go with it, as a real context's do. */
void
pa_context_unref(pa_context* c) {
    (void)c;
    assert(!g_pa_mainloop_running);
    g_pa_contexts_live--;
    g_pa_context_state_cb = NULL;
    g_pa_context_state_userdata = NULL;
}

pa_stream*
pa_stream_new(pa_context* c, const char* name, const pa_sample_spec* ss, const pa_channel_map* map) {
    (void)c;
    (void)name;
    (void)ss;
    (void)map;
    g_pa_streams_live++;
    g_pa_streams_made++;
    return (pa_stream*)&g_fake_stream;
}

void
pa_stream_set_state_callback(pa_stream* s, pa_stream_notify_cb_t cb, void* userdata) {
    (void)s;
    g_pa_stream_state_cb = cb;
    g_pa_stream_state_userdata = userdata;
}

void
pa_stream_set_read_callback(pa_stream* p, pa_stream_request_cb_t cb, void* userdata) {
    (void)p;
    (void)cb;
    (void)userdata;
}

void
pa_stream_set_suspended_callback(pa_stream* p, pa_stream_notify_cb_t cb, void* userdata) {
    (void)p;
    g_pa_suspended_cb = cb;
    g_pa_stream_userdata = userdata;
}

void
pa_stream_set_moved_callback(pa_stream* p, pa_stream_notify_cb_t cb, void* userdata) {
    (void)p;
    g_pa_moved_cb = cb;
    g_pa_stream_userdata = userdata;
}

int
pa_stream_is_suspended(const pa_stream* s) {
    (void)s;
    return g_pa_suspended;
}

int
pa_stream_connect_record(pa_stream* s, const char* dev, const pa_buffer_attr* attr, pa_stream_flags_t flags) {
    (void)s;
    (void)attr;
    g_pa_connect_flags = flags;
    DSD_SNPRINTF(g_pa_simple_new_dev, sizeof(g_pa_simple_new_dev), "%s", dev ? dev : "");
    g_fake_fragment_out = 0U;
    g_fake_hole_out = 0U;
    return 0;
}

const char*
pa_stream_get_device_name(const pa_stream* s) {
    (void)s;
    assert(g_pa_lock_depth == 1 && g_pa_stream_state == PA_STREAM_READY);
    g_pa_device_name_queries++;
    if (g_pa_attached_unnamed) {
        g_pa_simple_error = g_pa_attached_error;
        return NULL;
    }
    return g_pa_attached_source != NULL ? g_pa_attached_source : g_pa_simple_new_dev;
}

pa_stream_state_t
pa_stream_get_state(const pa_stream* p) {
    (void)p;
    return g_pa_record_failed ? PA_STREAM_FAILED : g_pa_stream_state;
}

/* From the next peek on, the backend's allocations fail (g_backend_alloc_fails). */
static int g_pa_peek_runs_out_of_memory;

/* The next fragment the client holds, numbered frames, or none (no data and no length) when it holds none. */
int
pa_stream_peek(pa_stream* p, const void** data, size_t* nbytes) {
    (void)p;
    assert(g_pa_lock_depth == 1 && g_fake_fragment_out == 0U && g_fake_hole_out == 0U);
    g_pa_record_peeks++;
    *data = NULL;
    *nbytes = 0U;
    if (g_pa_record_peek_fail) {
        return -1;
    }
    if (g_pa_hole_bytes > 0U) {
        *nbytes = g_pa_hole_bytes;
        g_fake_hole_out = g_pa_hole_bytes;
        g_pa_hole_bytes = 0U;
        return 0;
    }
    if (g_pa_peek_runs_out_of_memory) {
        g_backend_alloc_fails = 1; /* from the discard's first read of the client on */
    }
    const int overrun_now = g_pa_overrun_at_peek == 1;
    if (g_pa_overrun_at_peek > 0) {
        g_pa_overrun_at_peek--;
    }
    if (overrun_now) {
        g_now_ns += g_pa_overrun_ns;
        g_pa_capture_next = g_pa_overrun_next;
        g_pa_capture_held = g_pa_overrun_held;
    }
    size_t frames = g_pa_capture_on ? g_pa_capture_held : 0U;
    if (frames > g_pa_fragment_frames) {
        frames = g_pa_fragment_frames;
    }
    if (frames > sizeof g_fake_fragment / sizeof g_fake_fragment[0]) {
        frames = sizeof g_fake_fragment / sizeof g_fake_fragment[0];
    }
    for (size_t i = 0; i < frames; i++) {
        g_fake_fragment[i] = (int16_t)(g_pa_capture_next + (int16_t)i);
    }
    g_fake_fragment_out = frames;
    *data = frames > 0U ? g_fake_fragment : NULL;
    *nbytes = frames * sizeof(int16_t);
    return 0;
}

int
pa_stream_drop(pa_stream* p) {
    (void)p;
    assert(g_pa_lock_depth == 1 && (g_fake_fragment_out > 0U || g_fake_hole_out > 0U));
    g_pa_capture_next = (int16_t)(g_pa_capture_next + (int16_t)g_fake_fragment_out);
    g_pa_capture_held -= g_fake_fragment_out;
    g_fake_fragment_out = 0U;
    g_fake_hole_out = 0U;
    return 0;
}

void
pa_stream_unref(pa_stream* s) {
    (void)s;
    assert(!g_pa_mainloop_running);
    g_pa_streams_live--;
}

int
pa_simple_drain(pa_simple* s, int* error) {
    (void)s;
    (void)pthread_mutex_lock(&g_stall_mu);
    g_pa_simple_drain_calls++;
    while (g_stalled) {
        (void)pthread_cond_wait(&g_stall_cv, &g_stall_mu);
    }
    (void)pthread_mutex_unlock(&g_stall_mu);
    if (g_pa_simple_drain_fail) {
        if (error != NULL) {
            *error = g_pa_simple_error;
        }
        return -1;
    }
    if (error != NULL) {
        *error = 0;
    }
    return 0;
}

int
pa_simple_write(pa_simple* s, const void* data, size_t bytes, int* error) {
    (void)s;
    (void)data;
    (void)bytes;
    g_pa_simple_write_calls++;
    if (g_pa_simple_write_fail) {
        if (error != NULL) {
            *error = g_pa_simple_error;
        }
        return -1;
    }
    if (error != NULL) {
        *error = 0;
    }
    return 0;
}

static void
test_pulse_size_helpers(void) {
    size_t result = 99;

    assert(ms_to_bytes(0, 1, 20) == 0);
    assert(ms_to_bytes(48000, 0, 20) == 0);
    assert(ms_to_bytes(48000, 1, 0) == 0);
    assert(ms_to_bytes(1, 1, 1) == sizeof(int16_t));
    assert(ms_to_bytes(48000, 2, 125) == 24000U);
    assert(ms_to_bytes(INT32_MAX, UINT8_MAX, INT32_MAX) == UINT32_MAX);

    assert(ms_to_frames(0, 20) == 0);
    assert(ms_to_frames(48000, 0) == 0);
    assert(ms_to_frames(1, 1) == 1);
    assert(ms_to_frames(48000, 20) == 960);
    assert(calc_chunk_frames(0) == 1);
    assert(calc_chunk_frames(48000) == 960);

    assert(size_mul_nonzero(3, 4, &result) == 1);
    assert(result == 12);
    assert(size_mul_nonzero(0, 4, &result) == 0);
    assert(result == 0);
    assert(size_mul_nonzero(SIZE_MAX, 2, &result) == 0);
    assert(result == 0);
    assert(size_mul_nonzero(1, 1, NULL) == 0);
}

static void
test_pulse_ring_wrap_read_and_drop(void) {
    dsd_audio_stream stream;
    int16_t ring[5] = {0};
    int16_t first_write[3] = {1, 2, 3};
    int16_t second_write[4] = {4, 5, 6, 7};
    int16_t third_write[4] = {10, 11, 12, 13};
    int16_t fourth_write[2] = {20, 21};
    int16_t out[6] = {0};

    DSD_MEMSET(&stream, 0, sizeof(stream));
    stream.ring = ring;
    stream.ring_samples_capacity = 5;

    ring_write_samples(NULL, first_write, 3);
    ring_write_samples(&stream, NULL, 3);
    ring_write_samples(&stream, first_write, 0);
    assert(stream.ring_samples_count == 0);

    ring_write_samples(&stream, first_write, 3);
    assert(stream.ring_samples_tail == 3);
    assert(stream.ring_samples_count == 3);
    assert(ring[0] == 1 && ring[1] == 2 && ring[2] == 3);

    assert(ring_read_samples(&stream, out, 2) == 2);
    assert(out[0] == 1 && out[1] == 2);
    assert(stream.ring_samples_head == 2);
    assert(stream.ring_samples_count == 1);

    ring_write_samples(&stream, second_write, 4);
    assert(stream.ring_samples_tail == 2);
    assert(stream.ring_samples_count == 5);
    DSD_MEMSET(out, 0, sizeof(out));
    assert(ring_read_samples(&stream, out, 5) == 5);
    assert(out[0] == 3 && out[1] == 4 && out[2] == 5 && out[3] == 6 && out[4] == 7);
    assert(stream.ring_samples_head == 2);
    assert(stream.ring_samples_count == 0);

    ring_write_samples(&stream, third_write, 4);
    ring_drop_oldest(&stream, 2);
    assert(stream.ring_samples_head == 4);
    assert(stream.ring_samples_count == 2);
    DSD_MEMSET(out, 0, sizeof(out));
    assert(ring_read_samples(&stream, out, 4) == 2);
    assert(out[0] == 12 && out[1] == 13);

    ring_write_samples(&stream, fourth_write, 2);
    ring_drop_oldest(&stream, 99);
    assert(stream.ring_samples_count == 0);
    assert(ring_read_samples(&stream, out, 1) == 0);
}

static void
test_pulse_output_attr_and_async_buffers(void) {
    dsd_audio_params params;
    dsd_audio_stream stream;
    pa_buffer_attr attr;

    DSD_MEMSET(&params, 0, sizeof(params));
    params.sample_rate = 48000;
    params.channels = 2;
    pulse_output_init_attr(&params, &attr);
    assert(attr.tlength == 24000U);
    assert(attr.prebuf == 11520U);
    assert(attr.minreq == 3840U);
    /* One 20 ms block starts it (issue #1093). */
    params.start_at_once = 1;
    pulse_output_init_attr(&params, &attr);
    assert(attr.prebuf == 3840U && attr.tlength == 24000U);

    DSD_MEMSET(&params, 0, sizeof(params));
    params.sample_rate = 1;
    params.channels = 1;
    pulse_output_init_attr(&params, &attr);
    assert(attr.tlength == sizeof(int16_t));
    assert(attr.prebuf == sizeof(int16_t));
    assert(attr.minreq == sizeof(int16_t));

    DSD_MEMSET(&stream, 0, sizeof(stream));
    stream.sample_rate = 8000;
    stream.channels = 1;
    pulse_output_init_async_state(&stream, 1);
    assert(stream.use_async == 1);
    assert(stream.stop == 0);
    assert(stream.drain_requested == 0);
    assert(stream.conceal_has_good == 0);

    assert(pulse_output_init_async_sync(&stream) == 1);
    assert(pulse_output_prepare_async_buffers(&stream) == 1);
    assert(stream.chunk_frames == 160U);
    assert(stream.chunk_samples == 160U);
    assert(stream.ring_samples_capacity >= 1280U);
    assert(stream.chunk != NULL);
    assert(stream.ring != NULL);

    pulse_output_disable_async(&stream, 1);
    assert(stream.use_async == 0);
    assert(stream.chunk == NULL);
    assert(stream.ring == NULL);
    assert(stream.ring_samples_capacity == 0);

    DSD_MEMSET(&stream, 0, sizeof(stream));
    pulse_output_init_async_state(&stream, 0);
    assert(stream.use_async == 0);
}

static void
test_pulse_async_write_policy(void) {
    dsd_audio_stream stream;
    int16_t samples[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    int16_t ring[4] = {0};

    DSD_MEMSET(&stream, 0, sizeof(stream));
    stream.handle = (pa_simple*)0x1;
    stream.is_input = 0;
    stream.use_async = 1;
    stream.channels = 1;
    stream.ring = ring;
    stream.ring_samples_capacity = 4;
    assert(dsd_mutex_init(&stream.mu) == 0);
    assert(dsd_cond_init(&stream.cv) == 0);

    assert(dsd_audio_write(&stream, samples, 0) == 0);
    assert(stream.ring_samples_count == 0);

    assert(dsd_audio_write(&stream, samples, 3) == 3);
    assert(stream.ring_samples_count == 3);
    assert(stream.ring_samples_head == 0);
    assert(stream.ring_samples_tail == 3);
    assert(ring[0] == 1 && ring[1] == 2 && ring[2] == 3);

    assert(dsd_audio_write(&stream, samples + 3, 3) == 3);
    assert(stream.drops == 2U);
    assert(stream.ring_samples_count == 4);
    assert(stream.ring_samples_head == 2);

    int16_t out[4] = {0};
    assert(ring_read_samples(&stream, out, 4) == 4);
    assert(out[0] == 3 && out[1] == 4 && out[2] == 5 && out[3] == 6);

    assert(dsd_audio_write(&stream, samples, 8) == 8);
    assert(stream.ring_samples_count == 4);
    DSD_MEMSET(out, 0, sizeof(out));
    assert(ring_read_samples(&stream, out, 4) == 4);
    assert(out[0] == 5 && out[1] == 6 && out[2] == 7 && out[3] == 8);

    stream.drain_requested = 1;
    assert(dsd_audio_write(&stream, samples, 2) == 2);
    assert(stream.drops == 4U);
    assert(stream.ring_samples_count == 0);

    stream.drain_requested = 0;
    stream.ring = NULL;
    assert(dsd_audio_write(&stream, samples, 1) == -1);

    stream.ring = ring;
    stream.stop = 1;
    assert(dsd_audio_write(&stream, samples, 1) == -1);

    stream.stop = 0;
    stream.is_input = 1;
    assert(dsd_audio_write(&stream, samples, 1) == -1);
    assert(strcmp(dsd_audio_get_error(), "Cannot write to input stream") == 0);

    assert(dsd_cond_destroy(&stream.cv) == 0);
    assert(dsd_mutex_destroy(&stream.mu) == 0);
}

static dsd_audio_params
pulse_test_valid_params(void) {
    dsd_audio_params params;
    DSD_MEMSET(&params, 0, sizeof(params));
    params.sample_rate = 48000;
    params.channels = 1;
    params.bits_per_sample = 16;
    params.app_name = "dsd-neo-pulse-helper-test";
    return params;
}

static void
test_pulse_sync_output_open_uses_blocking_write(void) {
    dsd_audio_params params = pulse_test_valid_params();
    int16_t samples[4] = {1, 2, 3, 4};

    params.async_output = 0;
    reset_pa_simple_fakes();

    dsd_audio_stream* stream = dsd_audio_open_output(&params);
    assert(stream != NULL);
    assert(stream->use_async == 0);

    assert(dsd_audio_write(stream, samples, 4) == 4);
    assert(g_pa_simple_write_calls == 1);

    g_real_sync = 1;
    assert(dsd_audio_drain(stream) == 0);
    g_real_sync = 0;
    assert(g_pa_simple_drain_calls == 1);

    dsd_audio_close(stream);
}

/* Issue #1093: a stream asked to start at once starts with its first 20 ms block, also when a write reopens its device;
   any other waits for 60 ms. */
static void
test_pulse_output_start_at_once_reaches_the_device(void) {
    dsd_audio_params params = pulse_test_valid_params();
    int16_t samples[4] = {0};
    params.async_output = 0;
    const uint32_t block = (uint32_t)params.sample_rate / 50U * (uint32_t)params.channels * (uint32_t)sizeof(int16_t);
    for (int at_once = 0; at_once <= 1; at_once++) {
        const uint32_t want = at_once ? block : 3U * block;
        params.start_at_once = at_once;
        reset_pa_simple_fakes();
        dsd_audio_stream* stream = dsd_audio_open_output(&params);
        assert(stream != NULL);
        assert(g_pa_simple_new_prebuf == want);
        g_pa_simple_write_fail = 1;
        assert(dsd_audio_write(stream, samples, 4) == -1);
        g_pa_simple_write_fail = 0;
        g_pa_simple_new_prebuf = 0U;
        g_now_ns += 60000000000ULL;
        assert(dsd_audio_write(stream, samples, 4) == 4);
        assert(g_pa_simple_new_prebuf == want);
        dsd_audio_close(stream);
    }
}

/* Issue #1093: a blocking drain on a device that does not play gives up and lets go of the stream, so neither it nor the
   close waits for the device; the thread still in the drain frees the stream once that returns. Until then no other
   drain starts, so such a device never holds more than the one. */
static void
test_pulse_sync_drain_gives_up_on_a_stalled_device(void) {
    dsd_audio_params params = pulse_test_valid_params();
    params.async_output = 0;
    reset_pa_simple_fakes();
    dsd_audio_stream* stream = dsd_audio_open_output(&params);
    dsd_audio_stream* next = dsd_audio_open_output(&params);
    assert(stream != NULL && next != NULL);
    const int frees = g_pa_simple_free_calls;
    const uint64_t start_ns = g_now_ns;
    g_stalled = 1;
    g_real_sync = 1;
    assert(dsd_audio_drain(stream) == -1);
    assert(g_now_ns - start_ns == DSD_PULSE_SYNC_DRAIN_MAX_NS);
    assert(strstr(dsd_audio_get_error(), "timed out") != NULL);
    assert(stream->handle == NULL && stream->recovery.down == 1);
    dsd_audio_close(stream);
    assert(dsd_audio_drain(next) == -1);
    assert(strstr(dsd_audio_get_error(), "skipped") != NULL);
    assert(next->handle != NULL);
    assert(g_now_ns - start_ns == DSD_PULSE_SYNC_DRAIN_MAX_NS);
    (void)pthread_mutex_lock(&g_stall_mu);
    assert(g_pa_simple_free_calls == frees);
    g_stalled = 0;
    (void)pthread_cond_broadcast(&g_stall_cv);
    while (g_pa_simple_free_calls == frees) {
        (void)pthread_cond_wait(&g_stall_cv, &g_stall_mu);
    }
    assert(g_pa_simple_free_calls == frees + 1);
    assert(g_pa_simple_drain_calls == 1);
    (void)pthread_mutex_unlock(&g_stall_mu);
    /* The thread allows the next drain just after it frees the stream. */
    while (dsd_audio_drain(next) != 0) {
        assert(strstr(dsd_audio_get_error(), "skipped") != NULL);
        (void)sched_yield();
    }
    dsd_audio_close(next);
    g_real_sync = 0;
}

static void
test_pulse_simple_error_paths(void) {
    dsd_audio_params params = pulse_test_valid_params();
    dsd_audio_stream stream;
    int16_t samples[4] = {1, 2, 3, 4};

    reset_pa_simple_fakes();
    g_pa_simple_new_fail = 1;
    g_pa_simple_error = PA_ERR_CONNECTIONREFUSED;
    assert(dsd_audio_open_input(&params) == NULL);
    assert(strcmp(dsd_audio_get_error(), pa_strerror(PA_ERR_CONNECTIONREFUSED)) == 0);

    reset_pa_simple_fakes();
    g_pa_simple_new_fail = 1;
    g_pa_simple_error = PA_ERR_ACCESS;
    assert(dsd_audio_open_output(&params) == NULL);
    assert(strcmp(dsd_audio_get_error(), pa_strerror(PA_ERR_ACCESS)) == 0);

    /* The input's record stream: a failed peek fails the read with the context's error, and so does a stream that
       failed while the read waited for audio. A discard fails the same way, and an input closes its record stream. */
    reset_pa_simple_fakes();
    params.device = "alsa_input.test-source";
    dsd_audio_stream* in = dsd_audio_open_input(&params);
    assert(in != NULL && in->record != NULL && in->handle == NULL);
    assert(strcmp(g_pa_simple_new_dev, "alsa_input.test-source") == 0);
    g_pa_record_peek_fail = 1;
    g_pa_simple_error = PA_ERR_IO;
    assert(dsd_audio_read(in, samples, 4) == -1);
    assert(g_pa_record_peeks == 1);
    assert(strcmp(dsd_audio_get_error(), pa_strerror(PA_ERR_IO)) == 0);
    assert(dsd_audio_discard_input(in, g_now_ns) == -1);
    assert(strcmp(dsd_audio_get_error(), pa_strerror(PA_ERR_IO)) == 0);
    g_pa_record_peek_fail = 0;
    g_pa_capture_on = 1;
    g_pa_capture_stopped = 1;
    g_pa_simple_error = PA_ERR_KILLED;
    assert(dsd_audio_read(in, samples, 4) == -1);
    assert(g_pa_waits == 1 && strcmp(dsd_audio_get_error(), pa_strerror(PA_ERR_KILLED)) == 0);
    assert(g_pa_lock_depth == 0);
    dsd_audio_close(in);
    assert(g_pa_record_frees == 1);
    params.device = NULL;

    /* A hole in the stream is skipped. */
    reset_pa_simple_fakes();
    in = dsd_audio_open_input(&params);
    assert(in != NULL);
    g_pa_capture_on = 1;
    g_pa_capture_held = 10U;
    g_pa_capture_next = 40;
    g_pa_hole_bytes = 6U;
    assert(dsd_audio_read(in, samples, 4) == 4 && samples[0] == 40 && samples[3] == 43);
    dsd_audio_close(in);

    reset_pa_simple_fakes();
    DSD_MEMSET(&stream, 0, sizeof(stream));
    stream.handle = (pa_simple*)0x1;
    stream.is_input = 0;
    stream.use_async = 0;
    stream.channels = 1;
    g_pa_simple_write_fail = 1;
    g_pa_simple_error = PA_ERR_INTERNAL;
    assert(dsd_audio_write(&stream, samples, 4) == -1);
    assert(g_pa_simple_write_calls == 1);
    assert(strcmp(dsd_audio_get_error(), pa_strerror(PA_ERR_INTERNAL)) == 0);
    /* The failed device is closed and owed a reopen (issue #659). */
    assert(stream.handle == NULL);
    assert(stream.recovery.down == 1);

    reset_pa_simple_fakes();
    DSD_MEMSET(&stream, 0, sizeof(stream));
    stream.handle = (pa_simple*)0x1;
    stream.is_input = 0;
    stream.use_async = 0;
    g_pa_simple_drain_fail = 1;
    g_pa_simple_error = PA_ERR_TIMEOUT;
    g_real_sync = 1;
    assert(dsd_audio_drain(&stream) == -1);
    g_real_sync = 0;
    assert(g_pa_simple_drain_calls == 1);
    assert(strcmp(dsd_audio_get_error(), pa_strerror(PA_ERR_TIMEOUT)) == 0);
}

static void
test_pulse_async_error_paths(void) {
    dsd_audio_stream stream;
    int16_t chunk[4] = {0};
    int16_t ring[4] = {10, 11, 12, 13};

    reset_pa_simple_fakes();
    DSD_MEMSET(&stream, 0, sizeof(stream));
    stream.handle = (pa_simple*)0x1;
    stream.is_input = 0;
    stream.use_async = 1;
    stream.channels = 1;
    stream.chunk = chunk;
    stream.chunk_samples = 4;
    assert(dsd_mutex_init(&stream.mu) == 0);
    assert(dsd_cond_init(&stream.cv) == 0);
    g_pa_simple_write_fail = 1;
    g_pa_simple_error = PA_ERR_CONNECTIONTERMINATED;
    assert(pulse_output_write_chunk(&stream) == -1);
    assert(g_pa_simple_write_calls == 1);
    /* A failed device write no longer stops the stream for good (issue #659): the device is closed and owed a reopen. */
    assert(stream.stop == 0);
    assert(stream.handle == NULL);
    assert(stream.recovery.down == 1);
    assert(stream.recovery.failures == 1U);
    assert(strcmp(stream.recovery.error, pa_strerror(PA_ERR_CONNECTIONTERMINATED)) == 0);
    assert(strcmp(dsd_audio_get_error(), pa_strerror(PA_ERR_CONNECTIONTERMINATED)) == 0);

    reset_pa_simple_fakes();
    DSD_MEMSET(&stream, 0, sizeof(stream));
    stream.handle = (pa_simple*)0x1;
    stream.is_input = 0;
    stream.use_async = 1;
    stream.channels = 1;
    stream.drain_requested = 1;
    g_pa_simple_drain_fail = 1;
    g_pa_simple_error = PA_ERR_TIMEOUT;
    assert(pulse_output_handle_drain_locked(&stream) == 0);
    assert(g_pa_simple_drain_calls == 1);
    assert(stream.drain_requested == 0);
    assert(stream.drain_completed == 1);
    assert(stream.drain_failed == 1);
    assert(strcmp(dsd_audio_get_error(), pa_strerror(PA_ERR_TIMEOUT)) == 0);

    reset_pa_simple_fakes();
    DSD_MEMSET(&stream, 0, sizeof(stream));
    stream.handle = (pa_simple*)0x1;
    stream.is_input = 0;
    stream.use_async = 1;
    stream.channels = 1;
    stream.ring = ring;
    stream.ring_samples_capacity = 4;
    stream.ring_samples_count = 2;
    stream.chunk = chunk;
    stream.chunk_samples = 2;
    stream.drain_requested = 1;
    g_pa_simple_write_fail = 1;
    g_pa_simple_error = PA_ERR_IO;
    assert(pulse_output_handle_drain_locked(&stream) == 0);
    assert(g_pa_simple_write_calls == 1);
    /* The drain ends, failed, and the device is down; the stream itself goes on. */
    assert(stream.stop == 0);
    assert(stream.drain_requested == 0);
    assert(stream.drain_completed == 1);
    assert(stream.drain_failed == 1);
    assert(stream.recovery.down == 1);
    assert(stream.ring_samples_count == 0U);
    assert(strcmp(dsd_audio_get_error(), pa_strerror(PA_ERR_IO)) == 0);

    assert(dsd_cond_destroy(&stream.cv) == 0);
    assert(dsd_mutex_destroy(&stream.mu) == 0);
}

/* Issue #659: a device whose write fails is reopened behind the same stream, from the pump, with a growing wait while
   it cannot be; writes fail meanwhile, and a failure counts as recovered only once the reopened device takes a write. */
static void
test_pulse_async_device_recovery(void) {
    dsd_audio_params params = pulse_test_valid_params();
    params.async_output = 0;
    params.device = "alsa_output.test-sink";
    params.app_name = "dsd-neo-test";
    int16_t samples[4] = {1, 2, 3, 4};

    reset_pa_simple_fakes();
    /* Opened blocking, then given the async ring with no pump thread: the test runs the pump's passes itself. */
    dsd_audio_stream* stream = dsd_audio_open_output(&params);
    assert(stream != NULL);
    assert(g_pa_simple_new_calls == 1);
    stream->use_async = 1;
    assert(pulse_output_init_async_sync(stream) == 1);
    assert(pulse_output_prepare_async_buffers(stream) == 1);

    dsd_audio_output_health health;
    assert(dsd_audio_output_health_get(stream, &health) == 0);
    assert(health.failures == 0U && health.recoveries == 0U && health.down == 0);

    /* The pump's write fails: the device closes and the queue is dropped. */
    assert(dsd_audio_write(stream, samples, 4) == 4);
    g_pa_simple_write_fail = 1;
    g_pa_simple_error = PA_ERR_CONNECTIONTERMINATED;
    assert(pulse_output_pump_step(stream) == 0);
    assert(stream->handle == NULL);
    assert(stream->ring_samples_count == 0U);
    assert(dsd_audio_output_health_get(stream, &health) == 0);
    assert(health.failures == 1U && health.recoveries == 0U && health.down == 1);
    assert(strcmp(health.error, pa_strerror(PA_ERR_CONNECTIONTERMINATED)) == 0);

    /* Writes fail while it is down, and queue nothing; a drain fails at once rather than wait on a pump that may be
       busy reopening. */
    assert(dsd_audio_write(stream, samples, 4) == -1);
    assert(stream->ring_samples_count == 0U);
    assert(dsd_audio_drain(stream) == -1);
    assert(stream->drain_requested == 0);

    /* The first reopen is tried at once; the server is still away, so the next waits 250 ms. */
    g_pa_simple_new_fail = 1;
    g_pa_simple_error = PA_ERR_CONNECTIONREFUSED;
    const uint64_t t0 = g_now_ns;
    assert(pulse_output_pump_step(stream) == 0);
    assert(g_pa_simple_new_calls == 2);
    assert(g_now_ns == t0);
    assert(stream->recovery.retry_at_ns == t0 + 250000000ULL);
    assert(pulse_output_pump_step(stream) == 0);
    assert(g_pa_simple_new_calls == 3);
    assert(g_now_ns >= t0 + 250000000ULL);
    /* ...then 500 ms. */
    const uint64_t t1 = g_now_ns;
    assert(stream->recovery.retry_at_ns == t1 + 500000000ULL);
    assert(dsd_audio_output_health_get(stream, &health) == 0);
    assert(health.failures == 1U && health.down == 1);
    assert(strcmp(health.error, pa_strerror(PA_ERR_CONNECTIONREFUSED)) == 0);

    /* The server is back: the reopen uses the stream's own device and name, and writes queue again. */
    g_pa_simple_new_fail = 0;
    g_pa_simple_write_fail = 0;
    assert(pulse_output_pump_step(stream) == 0);
    assert(g_pa_simple_new_calls == 4);
    assert(strcmp(g_pa_simple_new_dev, "alsa_output.test-sink") == 0);
    assert(strcmp(g_pa_simple_new_app, "dsd-neo-test") == 0);
    assert(stream->handle != NULL);
    assert(dsd_audio_output_health_get(stream, &health) == 0);
    assert(health.down == 0);
    /* Reopened is not recovered: only a write the device takes is. */
    assert(health.recoveries == 0U);
    assert(dsd_audio_write(stream, samples, 4) == 4);
    assert(pulse_output_pump_step(stream) == 0);
    assert(dsd_audio_output_health_get(stream, &health) == 0);
    assert(health.failures == 1U && health.recoveries == 1U && health.down == 0);

    /* A device that fails again before it has stayed healthy is not retried at once. */
    g_pa_simple_write_fail = 1;
    assert(dsd_audio_write(stream, samples, 4) == 4);
    assert(pulse_output_pump_step(stream) == 0);
    assert(stream->recovery.down == 1);
    assert(stream->recovery.retry_at_ns > g_now_ns);
    assert(dsd_audio_output_health_get(stream, &health) == 0);
    assert(health.failures == 2U && health.recoveries == 1U);

    /* A drain while the device is down ends at once, failed. */
    stream->drain_requested = 1;
    dsd_mutex_lock(&stream->mu);
    assert(pulse_output_wait_for_reopen_locked(stream) == 0);
    dsd_mutex_unlock(&stream->mu);
    assert(stream->drain_completed == 1 && stream->drain_failed == 1 && stream->drain_requested == 0);

    /* Stop ends the wait for a reopen. */
    stream->recovery.retry_at_ns = g_now_ns + 1000000000ULL;
    stream->stop = 1;
    assert(pulse_output_pump_step(stream) == -1);
    stream->stop = 0;
    dsd_audio_close(stream);
}

/* Issue #659: blocking output reopens the device on the writer's thread, on the next write once that is due. */
static void
test_pulse_sync_device_recovery(void) {
    dsd_audio_params params = pulse_test_valid_params();
    params.async_output = 0;
    int16_t samples[4] = {1, 2, 3, 4};

    reset_pa_simple_fakes();
    dsd_audio_stream* stream = dsd_audio_open_output(&params);
    assert(stream != NULL);
    assert(stream->use_async == 0);

    g_pa_simple_write_fail = 1;
    g_pa_simple_error = PA_ERR_CONNECTIONTERMINATED;
    assert(dsd_audio_write(stream, samples, 4) == -1);
    assert(stream->handle == NULL);
    dsd_audio_output_health health;
    assert(dsd_audio_output_health_get(stream, &health) == 0);
    assert(health.failures == 1U && health.down == 1);
    assert(dsd_audio_drain(stream) == -1);

    /* The first reopen comes with the next write. */
    g_pa_simple_write_fail = 0;
    assert(dsd_audio_write(stream, samples, 4) == 4);
    assert(g_pa_simple_new_calls == 2);
    assert(dsd_audio_output_health_get(stream, &health) == 0);
    assert(health.failures == 1U && health.recoveries == 1U && health.down == 0);

    /* Failing again at once: the reopen waits 250 ms, and writes fail without trying it until then. */
    g_pa_simple_write_fail = 1;
    assert(dsd_audio_write(stream, samples, 4) == -1);
    g_pa_simple_write_fail = 0;
    assert(dsd_audio_write(stream, samples, 4) == -1);
    assert(g_pa_simple_new_calls == 2);
    g_now_ns += 250000000ULL;
    assert(dsd_audio_write(stream, samples, 4) == 4);
    assert(g_pa_simple_new_calls == 3);

    /* After 2 s of writes the device counts as healthy: the next failure is retried at once again. */
    g_now_ns += 2000000000ULL;
    assert(dsd_audio_write(stream, samples, 4) == 4);
    assert(stream->recovery.streak == 0U);
    g_pa_simple_write_fail = 1;
    assert(dsd_audio_write(stream, samples, 4) == -1);
    g_pa_simple_write_fail = 0;
    assert(dsd_audio_write(stream, samples, 4) == 4);
    assert(g_pa_simple_new_calls == 4);
    assert(dsd_audio_output_health_get(stream, &health) == 0);
    assert(health.failures == 3U && health.recoveries == 3U);

    /* An open that blocks longer than the wait (a server that does not answer) is timed from when it gave up: the
       next write does not try again at once. */
    g_pa_simple_write_fail = 1;
    assert(dsd_audio_write(stream, samples, 4) == -1);
    assert(stream->handle == NULL);
    g_pa_simple_write_fail = 0;
    g_now_ns += 5000000000ULL; /* past any wait */
    g_pa_simple_new_fail = 1;
    g_pa_simple_new_delay_ns = 5000000000ULL;
    const int opens_before = g_pa_simple_new_calls;
    assert(dsd_audio_write(stream, samples, 4) == -1);
    assert(g_pa_simple_new_calls == opens_before + 1);
    assert(stream->recovery.retry_at_ns > g_now_ns);
    assert(dsd_audio_write(stream, samples, 4) == -1);
    assert(g_pa_simple_new_calls == opens_before + 1);
    g_pa_simple_new_fail = 0;
    g_pa_simple_new_delay_ns = 0;

    assert(dsd_audio_output_health_get(NULL, &health) == -1);
    dsd_audio_close(stream);
}

static void
test_pulse_enum_callbacks_and_guards(void) {
    dsd_audio_device devices[2];
    enum_context ctx = {devices, 1, 0};
    pa_sink_info sink;
    pa_source_info source;
    pa_operation* op = (pa_operation*)0x1;

    DSD_MEMSET(devices, 0x5A, sizeof(devices));
    pulse_enum_reset_devices(devices, 2);
    assert(devices[0].initialized == 0);
    assert(devices[1].initialized == 0);
    pulse_enum_reset_devices(NULL, 2);

    DSD_MEMSET(&sink, 0, sizeof(sink));
    sink.index = 7;
    sink.name = "sink-name";
    sink.description = NULL;
    pa_sink_enum_cb(NULL, &sink, 0, &ctx);
    assert(ctx.current == 1);
    assert(devices[0].index == 7);
    assert(strcmp(devices[0].name, "sink-name") == 0);
    assert(devices[0].description[0] == '\0');
    assert(devices[0].is_output == 1);
    assert(devices[0].is_input == 0);
    assert(devices[0].initialized == 1);
    pa_sink_enum_cb(NULL, &sink, 0, &ctx);
    assert(ctx.current == 1);
    pa_sink_enum_cb(NULL, &sink, 1, &ctx);
    assert(ctx.current == 1);

    DSD_MEMSET(devices, 0, sizeof(devices));
    ctx.current = 0;
    DSD_MEMSET(&source, 0, sizeof(source));
    source.index = 9;
    source.name = "source-name";
    source.description = "source description";
    pa_source_enum_cb(NULL, &source, 0, &ctx);
    assert(ctx.current == 1);
    assert(devices[0].index == 9);
    assert(strcmp(devices[0].name, "source-name") == 0);
    assert(strcmp(devices[0].description, "source description") == 0);
    assert(devices[0].is_input == 1);
    assert(devices[0].is_output == 0);
    assert(devices[0].initialized == 1);

    /* Issue #947 B1: a name of DSD_AUDIO_DEVICE_NAME_MAX bytes is listed whole; one longer is not cut to fit (it
       would open another device, or none): the device is listed with no name, marked name_too_long. */
    static char long_name[DSD_AUDIO_DEVICE_NAME_MAX + 2];
    DSD_MEMSET(long_name, 'n', DSD_AUDIO_DEVICE_NAME_MAX);
    long_name[DSD_AUDIO_DEVICE_NAME_MAX] = '\0';
    dsd_audio_device more[3];
    DSD_MEMSET(more, 0, sizeof(more));
    ctx.devices = more;
    ctx.max_count = 3;
    ctx.current = 0;
    source.name = long_name;
    pa_source_enum_cb(NULL, &source, 0, &ctx);
    assert(strcmp(more[0].name, long_name) == 0 && more[0].name_too_long == 0);
    long_name[DSD_AUDIO_DEVICE_NAME_MAX] = 'n';
    long_name[DSD_AUDIO_DEVICE_NAME_MAX + 1] = '\0';
    sink.name = long_name;
    pa_source_enum_cb(NULL, &source, 0, &ctx);
    pa_sink_enum_cb(NULL, &sink, 0, &ctx);
    assert(ctx.current == 3);
    assert(more[1].name[0] == '\0' && more[1].name_too_long == 1 && more[1].initialized == 1);
    assert(strcmp(more[1].description, "source description") == 0);
    assert(more[2].name[0] == '\0' && more[2].name_too_long == 1 && more[2].is_output == 1);

    ctx.devices = devices;
    ctx.max_count = 1;
    ctx.current = 1;

    assert(pulse_enum_op_done(NULL) == 1);
    op = (pa_operation*)0x1;
    enum_context no_outputs = {NULL, 1, 0};
    enum_context no_inputs = {NULL, 1, 0};
    assert(pulse_enum_start_query(NULL, &op, 0, &no_outputs, &ctx) == 0);
    assert(op == NULL);
    op = (pa_operation*)0x1;
    assert(pulse_enum_start_query(NULL, &op, 1, &ctx, &no_inputs) == 0);
    assert(op == NULL);
    assert(pulse_enum_start_query(NULL, &op, 2, &ctx, &ctx) == -1);
    assert(op == NULL);
    assert(strcmp(dsd_audio_get_error(), "Internal error: unexpected enumeration state") == 0);
}

/* The context state the enumeration's mainloop brings on its next pass, and the passes run. */
static pa_context_state_t g_enum_state_next;
static int g_enum_passes;

static void
enum_state_arrives(pa_mainloop_api* api, pa_defer_event* e, void* userdata) {
    (void)api;
    (void)e;
    (void)userdata;
    g_enum_passes++;
    g_pa_context_state = g_enum_state_next;
}

/* The enumeration reads the context's state after each pass of a real mainloop (a deferred event, always enabled,
   brings the next state): a context still connecting is waited for, a ready one is listed (here with no lists asked
   for, so no query is made), and a failed or terminated one fails the enumeration with the reason. */
static void
test_pulse_enum_run_loop_follows_the_context_state(void) {
    static const struct {
        pa_context_state_t next;
        int ret;
    } cases[] = {{PA_CONTEXT_READY, 0}, {PA_CONTEXT_FAILED, -1}, {PA_CONTEXT_TERMINATED, -1}};

    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        pa_mainloop* ml = pa_mainloop_new();
        assert(ml != NULL);
        pa_mainloop_api* api = pa_mainloop_get_api(ml);
        pa_defer_event* e = api->defer_new(api, enum_state_arrives, NULL);
        assert(e != NULL);
        g_pa_context_state = PA_CONTEXT_CONNECTING;
        g_enum_state_next = cases[i].next;
        g_enum_passes = 0;
        set_error(NULL);
        enum_context no_outputs = {NULL, 1, 0};
        enum_context no_inputs = {NULL, 1, 0};
        assert(pulse_enum_run_loop(ml, (pa_context*)&g_fake_context, &no_outputs, &no_inputs) == cases[i].ret);
        assert(g_enum_passes >= 1);
        if (cases[i].ret != 0) {
            assert(strcmp(dsd_audio_get_error(), "PulseAudio connection failed") == 0);
        }
        api->defer_free(e);
        pa_mainloop_free(ml);
    }
    g_pa_context_state = PA_CONTEXT_READY;
}

/* A mono 48 kHz input on the fake record stream, its capture on. */
static dsd_audio_stream*
open_capture_input(void) {
    reset_pa_simple_fakes();
    dsd_audio_params params;
    DSD_MEMSET(&params, 0, sizeof(params));
    params.sample_rate = 48000;
    params.channels = 1;
    params.bits_per_sample = 16;
    params.app_name = "dsd-neo-test";
    dsd_audio_stream* in = dsd_audio_open_input(&params);
    assert(in != NULL);
    g_pa_capture_on = 1;
    return in;
}

/* Issue #834: an input discard reads all the client holds, never waiting for more, and keeps the newest of it for the
   reads that follow: what was captured since the mark, the time before the discard included (a mark 1 ms before it:
   48 frames at 48 kHz). What a discard kept and no read took is the oldest of what the next one drops. */
static void
test_pulse_input_discard_keeps_the_newest(void) {
    dsd_audio_stream* in = open_capture_input();
    /* Held: frames 0..299, in fragments of 100. */
    g_pa_capture_held = 300U;
    assert(dsd_audio_discard_input(in, g_now_ns - 1000000U) == 252 && g_pa_waits == 0);
    int16_t frames[50] = {0};
    assert(dsd_audio_read(in, frames, 1) == 1 && frames[0] == 252);
    /* The carry (253..299) goes first; the read then waits for the source, which brings 300.. */
    assert(dsd_audio_read(in, frames, 50) == 50 && g_pa_waits == 1);
    for (int i = 0; i < 50; i++) {
        assert(frames[i] == (int16_t)(253 + i));
    }
    /* Held now: 303..395. A discard of a mark now keeps nothing and takes it all. */
    assert(dsd_audio_discard_input(in, g_now_ns) == 93);
    assert(dsd_audio_read(in, frames, 1) == 1 && frames[0] == 396 && g_pa_waits == 2);
    /* Held: 397..491. A mark 1 ms ago keeps 48: 47 go, and the next frame read is 444. */
    assert(dsd_audio_discard_input(in, g_now_ns - 1000000U) == 47);
    assert(dsd_audio_read(in, frames, 1) == 1 && frames[0] == 444);
    /* The carry (445..491) is the oldest: with 200 more held (492..691), a mark 1 ms ago drops 199 of the 247. */
    g_pa_capture_held += 200U;
    assert(dsd_audio_discard_input(in, g_now_ns - 1000000U) == 199);
    assert(dsd_audio_read(in, frames, 1) == 1 && frames[0] == 644);
    assert(g_pa_lock_depth == 0);
    dsd_audio_close(in);
    reset_pa_simple_fakes();
}

/* Issue #834: an input that holds nothing, its drop run at once (no time since the mark): the discard drops nothing
   and waits for nothing, and the next read waits for the source as every read does. */
static void
test_pulse_input_discard_of_an_empty_input(void) {
    dsd_audio_stream* in = open_capture_input();
    g_pa_capture_next = 101;
    assert(dsd_audio_discard_input(in, g_now_ns) == 0 && g_pa_waits == 0);
    int16_t frame = 0;
    assert(dsd_audio_read(in, &frame, 1) == 1 && frame == 101 && g_pa_waits == 1);
    dsd_audio_close(in);
    reset_pa_simple_fakes();
}

/* Issue #834: the decoder was descheduled after the retune's mark, before the discard began (its first clock read is
   late by 100 ms): frames 0..239 were held at the mark and 240..5039 (100 ms at 48 kHz) captured meanwhile. Exactly
   the old frames go: the next frame read is 240. */
static void
test_pulse_input_discard_keeps_what_came_before_it_began(void) {
    dsd_audio_stream* in = open_capture_input();
    g_pa_capture_held = 240U;
    g_late_clock_ns = 100000000ULL;
    g_late_clock_frames = 4800U;
    const int dropped = dsd_audio_discard_input(in, g_now_ns);
    int16_t frame = -1;
    assert(dsd_audio_read(in, &frame, 1) == 1);
    if (dropped != 240 || frame != 240) {
        DSD_FPRINTF(stderr, "a late discard dropped %d, next %d (expected 240 and 240)\n", dropped, frame);
    }
    assert(dropped == 240 && frame == 240 && g_pa_waits == 0);
    dsd_audio_close(in);
    reset_pa_simple_fakes();
}

/* Issue #834: memory runs out during a discard. Once it read the client (the late discard above: 240 old frames, 4800
   captured since the mark), the newest frames are kept with no allocation after the read: the next frame read is
   240. With no memory for the ring that keeps them, the discard reads nothing, and the next frame read is the oldest
   held. */
static void
test_pulse_input_discard_without_memory_loses_no_new_audio(void) {
    dsd_audio_stream* in = open_capture_input();
    g_pa_capture_held = 240U;
    g_late_clock_ns = 100000000ULL;
    g_late_clock_frames = 4800U;
    g_pa_peek_runs_out_of_memory = 1;
    const int dropped = dsd_audio_discard_input(in, g_now_ns);
    g_pa_peek_runs_out_of_memory = 0;
    g_backend_alloc_fails = 0;
    int16_t frame = -1;
    assert(dsd_audio_read(in, &frame, 1) == 1);
    if (dropped != 240 || frame != 240) {
        DSD_FPRINTF(stderr, "a discard out of memory dropped %d, next %d (expected 240 and 240)\n", dropped, frame);
    }
    assert(dropped == 240 && frame == 240);
    dsd_audio_close(in);
    reset_pa_simple_fakes();

    in = open_capture_input();
    g_pa_capture_held = 300U;
    g_backend_alloc_fails = 1;
    const int none = dsd_audio_discard_input(in, g_now_ns);
    g_backend_alloc_fails = 0;
    frame = -1;
    assert(dsd_audio_read(in, &frame, 1) == 1);
    if (none != -1 || frame != 0) {
        DSD_FPRINTF(stderr, "a discard with no ring returned %d, next %d (expected -1 and 0)\n", none, frame);
    }
    assert(none == -1 && frame == 0);
    dsd_audio_close(in);
    reset_pa_simple_fakes();
}

/* Issue #834: the server's record queue overruns during the discard. The decoder was preempted for 100 ms before the
   discard's third peek, and the server threw its oldest frames away meanwhile: frames 0..299 were held at the mark,
   the first two fragments took 0..199, and what the client holds from there on is 4800 frames numbered from 20000. The
   discard keeps the frames captured since the mark, counted by time: 100 ms, all the overrun left, so only the old
   200 go, and every frame the overrun left is read, in order. */
static void
test_pulse_input_discard_keeps_what_an_overrun_left(void) {
    dsd_audio_stream* in = open_capture_input();
    g_pa_capture_held = 300U;
    g_pa_overrun_at_peek = 3;
    g_pa_overrun_ns = 100000000ULL;
    g_pa_overrun_next = 20000;
    g_pa_overrun_held = 4800U;
    const int dropped = dsd_audio_discard_input(in, g_now_ns);
    int16_t frames[100] = {0};
    assert(dsd_audio_read(in, frames, 100) == 100);
    if (dropped != 200 || frames[0] != 20000) {
        DSD_FPRINTF(stderr, "an overrun's discard dropped %d, then read %d (expected 200 and 20000)\n", dropped,
                    frames[0]);
    }
    assert(dropped == 200 && g_pa_waits == 0);
    for (int i = 0; i < 100; i++) {
        assert(frames[i] == (int16_t)(20000 + i));
    }
    dsd_audio_close(in);
    reset_pa_simple_fakes();
}

/* Issue #834: the source stops delivering during a retune (suspended): the discard reads only what is held, never
   waits for more, and returns. 1000 frames held at a mark 5 ms ago: 760 go, the newest 240 are kept and read first. */
static void
test_pulse_input_discard_never_waits_on_a_stopped_source(void) {
    dsd_audio_stream* in = open_capture_input();
    g_pa_capture_held = 1000U;
    g_pa_capture_stopped = 1;
    const int dropped = dsd_audio_discard_input(in, g_now_ns - 5000000ULL);
    if (g_pa_unbounded_waits != 0 || dropped != 760) {
        DSD_FPRINTF(stderr,
                    "a stopped source's discard made %d reads that wait without end, dropped %d (expected 0, 760)\n",
                    g_pa_unbounded_waits, dropped);
    }
    assert(g_pa_unbounded_waits == 0 && g_pa_waits == 0 && dropped == 760);
    int16_t frame = -1;
    assert(dsd_audio_read(in, &frame, 1) == 1 && frame == 760);
    dsd_audio_close(in);
    reset_pa_simple_fakes();
}

/* What a frame of the keep ring's buffer holds before any read writes it: a value no test frame takes. */
#define KEEP_UNWRITTEN ((int16_t)-32768)

/* A keep ring of @p cap mono frames, every frame of it unwritten, through which frames 1..@p n passed. */
static pulse_keep_ring
keep_ring_after(size_t cap, size_t n) {
    pulse_keep_ring ring = {(int16_t*)malloc(cap * sizeof(int16_t)), cap, 1U, 0U};
    assert(ring.buf != NULL);
    for (size_t i = 0; i < cap; i++) {
        ring.buf[i] = KEEP_UNWRITTEN;
    }
    for (size_t i = 1; i <= n; i++) {
        const int16_t frame = (int16_t)i;
        pulse_keep_push(&ring, &frame, 1U);
    }
    return ring;
}

/* The carry's frames freed, the carry empty (it is the test's own, not one an input stream allocated). */
static void
keep_carry_clear(struct audio_input_carry* carry) {
    free(carry->frames);
    carry->frames = NULL;
    carry->len = 0U;
    carry->pos = 0U;
}

/* Issue #834: the discard's ring is sized for the most it could keep, and usually holds far less. The newest frames go
   to the carry, oldest first, from the frames the discard read only: a ring that never wrapped moves its kept frames
   to the front and touches none past what was read (no frame it never wrote is read or moved), and one whose kept
   frames start at its front is left as it is. */
static void
test_pulse_keep_moves_only_frames_read(void) {
    struct audio_input_carry carry = {NULL, 0U, 0U, 0U, 0U};
    pulse_keep_ring ring = keep_ring_after(64U, 10U);
    pulse_keep_to_carry(&carry, &ring, 4U);
    assert(carry.len == 4U && carry.pos == 0U);
    for (size_t i = 0; i < 4U; i++) {
        assert(carry.frames[i] == (int16_t)(7 + i));
    }
    int untouched = 1;
    for (size_t i = 10U; i < 64U; i++) {
        untouched &= carry.frames[i] == KEEP_UNWRITTEN;
    }
    if (!untouched) {
        DSD_FPRINTF(stderr, "a keep moved frames of the ring it never wrote\n");
    }
    assert(untouched);
    keep_carry_clear(&carry);

    /* Wrapped: 16 frames through 8, the newest 8 kept, starting at the front. */
    ring = keep_ring_after(8U, 16U);
    pulse_keep_to_carry(&carry, &ring, 8U);
    assert(carry.len == 8U);
    for (size_t i = 0; i < 8U; i++) {
        assert(carry.frames[i] == (int16_t)(9 + i));
    }
    keep_carry_clear(&carry);

    /* Wrapped, the kept frames across the end: 13 through 8, the newest 5 (9..13) from frame 0 of the ring on. */
    ring = keep_ring_after(8U, 13U);
    pulse_keep_to_carry(&carry, &ring, 5U);
    assert(carry.len == 5U);
    for (size_t i = 0; i < 5U; i++) {
        assert(carry.frames[i] == (int16_t)(9 + i));
    }
    keep_carry_clear(&carry);

    /* All 3 read, all kept: already in order. */
    ring = keep_ring_after(32U, 3U);
    pulse_keep_to_carry(&carry, &ring, 32U);
    assert(carry.len == 3U && carry.frames[0] == 1 && carry.frames[1] == 2 && carry.frames[2] == 3
           && carry.frames[3] == KEEP_UNWRITTEN);
    keep_carry_clear(&carry);
}

/* The source's suspend, its resume, and a move, as the server reports them on the mainloop thread (its lock held). */
static void
fire_stream_event_to(pa_stream_notify_cb_t cb, int suspended, void* userdata) {
    assert(cb != NULL);
    g_pa_suspended = suspended;
    g_pa_lock_depth++;
    cb((pa_stream*)&g_fake_stream, userdata);
    g_pa_lock_depth--;
}

static void
fire_stream_event(pa_stream_notify_cb_t cb, int suspended) {
    fire_stream_event_to(cb, suspended, g_pa_stream_userdata);
}

static uint64_t
loss_count(const dsd_audio_stream* in) {
    uint64_t n = 99U;
    assert(dsd_audio_input_loss_count(in, &n) == 0);
    return n;
}

/* Issue #947: an input stream counts the audio it lost or skipped, once per event: a hole the reads skip, a suspend of
   its source (not the resume), a move to another source. A reader that keeps the count across its polls sees each.
   An output stream has no count. */
static void
test_pulse_input_counts_its_losses(void) {
    dsd_audio_stream* in = open_capture_input();
    assert(loss_count(in) == 0U);
    int16_t frames[64] = {0};
    g_pa_capture_held = 10U;
    g_pa_hole_bytes = 6U;
    assert(dsd_audio_read_held(in, frames, 64, 0) == 10);
    assert(frames[0] == 0 && loss_count(in) == 1U);
    assert(dsd_audio_read_held(in, frames, 64, 0) == 0 && loss_count(in) == 1U);
    fire_stream_event(g_pa_suspended_cb, 1);
    assert(loss_count(in) == 2U);
    fire_stream_event(g_pa_suspended_cb, 0);
    assert(loss_count(in) == 2U);
    fire_stream_event(g_pa_moved_cb, 0);
    assert(loss_count(in) == 3U);
    dsd_audio_close(in);

    /* Two inputs open: each counts its own losses. One that opens beside another starts at 0, a loss on one leaves
       the other as it was, and the first is not reset. */
    dsd_audio_stream* a = open_capture_input();
    void* const a_events = g_pa_stream_userdata;
    g_pa_hole_bytes = 6U;
    g_pa_capture_held = 4U;
    assert(dsd_audio_read_held(a, frames, 64, 0) == 4 && loss_count(a) == 1U);
    dsd_audio_stream* b = open_capture_input();
    void* const b_events = g_pa_stream_userdata;
    assert(b_events != a_events && loss_count(b) == 0U && loss_count(a) == 1U);
    fire_stream_event_to(g_pa_moved_cb, 0, b_events);
    assert(loss_count(b) == 1U && loss_count(a) == 1U);
    fire_stream_event_to(g_pa_suspended_cb, 1, a_events);
    assert(loss_count(a) == 2U && loss_count(b) == 1U);
    dsd_audio_close(b);
    assert(loss_count(a) == 2U);
    dsd_audio_close(a);

    uint64_t n = 7U;
    dsd_audio_stream out;
    DSD_MEMSET(&out, 0, sizeof(out));
    assert(dsd_audio_input_loss_count(&out, &n) == -1 && n == 0U);
    assert(dsd_audio_input_loss_count(NULL, &n) == -1);
}

/* Issue #947: an input opened for exactly its device is pinned to that source (PA_STREAM_DONT_MOVE), the default one
   included: the server ends it rather than move it. Without exact_device it moves, as every input did. */
static void
test_pulse_exact_device_pins_the_stream(void) {
    reset_pa_simple_fakes();
    dsd_audio_params params;
    DSD_MEMSET(&params, 0, sizeof(params));
    params.sample_rate = 48000;
    params.channels = 2;
    params.bits_per_sample = 16;
    params.device = "Receiver";
    params.exact_device = 1;
    dsd_audio_stream* in = dsd_audio_open_input(&params);
    assert(in != NULL && strcmp(g_pa_simple_new_dev, "Receiver") == 0);
    assert(g_pa_connect_flags == PA_STREAM_DONT_MOVE);
    /* It connects without autospawn: libpulse starts no daemon inside pa_context_connect() and waits for none there,
       where the open's deadline cannot reach. */
    assert(g_pa_context_connect_flags == PA_CONTEXT_NOAUTOSPAWN);
    dsd_audio_close(in);

    /* The pinned default is the server's default source by name, as it is at the open (with no name, stream-restore
       rules could choose another source, which the pin would then hold). */
    params.device = NULL;
    in = dsd_audio_open_input(&params);
    assert(in != NULL && g_pa_server_info_queries == 1);
    assert(strcmp(g_pa_simple_new_dev, "fake.default.source") == 0 && g_pa_connect_flags == PA_STREAM_DONT_MOVE);
    dsd_audio_close(in);
    /* A server that names no default source fails the pinned open rather than leave the choice to it. */
    g_pa_default_source = NULL;
    assert(dsd_audio_open_input(&params) == NULL);
    assert(strcmp(dsd_audio_get_error(), pa_strerror(PA_ERR_NOENTITY)) == 0);
    g_pa_default_source = "fake.default.source";
    /* An ordinary open of the default asks nothing and names no source. */
    params.exact_device = 0;
    g_pa_server_info_queries = 0;
    in = dsd_audio_open_input(&params);
    assert(in != NULL && g_pa_server_info_queries == 0 && g_pa_simple_new_dev[0] == '\0');
    dsd_audio_close(in);
    params.exact_device = 1;

    params.device = "Receiver";
    params.exact_device = 0;
    in = dsd_audio_open_input(&params);
    assert(in != NULL && g_pa_connect_flags == PA_STREAM_ADJUST_LATENCY);
    /* An ordinary open keeps pa_simple_new()'s autospawn. */
    assert(g_pa_context_connect_flags == PA_CONTEXT_NOFLAGS);
    dsd_audio_close(in);
}

/* Issue #947: a pinned stream the server moves anyway (a server can override the pin) records another source from
   then on: the move is counted, and every later read fails, the audio held at the move included, so none returns the
   other source's audio. An unpinned stream that moves keeps reading. */
static void
test_pulse_pinned_stream_fails_when_moved(void) {
    for (int pinned = 0; pinned < 2; pinned++) {
        reset_pa_simple_fakes();
        dsd_audio_params params;
        DSD_MEMSET(&params, 0, sizeof(params));
        params.sample_rate = 48000;
        params.channels = 1;
        params.bits_per_sample = 16;
        params.device = "Receiver";
        params.exact_device = pinned;
        dsd_audio_stream* in = dsd_audio_open_input(&params);
        assert(in != NULL);
        g_pa_capture_on = 1;
        int16_t frames[64] = {0};
        g_pa_capture_held = 10U;
        fire_stream_event(g_pa_moved_cb, 0);
        assert(loss_count(in) == 1U);
        if (!pinned) {
            assert(dsd_audio_read_held(in, frames, 64, 0) == 10);
            assert(dsd_audio_read(in, frames, 8) == 8);
            dsd_audio_close(in);
            continue;
        }
        for (int again = 0; again < 2; again++) {
            assert(dsd_audio_read_held(in, frames, 64, 0) == -1);
            assert(strcmp(dsd_audio_get_error(), pa_strerror(PA_ERR_KILLED)) == 0);
            assert(dsd_audio_read(in, frames, 8) == -1);
            assert(strcmp(dsd_audio_get_error(), pa_strerror(PA_ERR_KILLED)) == 0);
            assert(dsd_audio_discard_input(in, g_now_ns) == -1);
        }
        assert(g_pa_record_peeks == 0 && g_pa_capture_held == 10U && loss_count(in) == 1U);
        dsd_audio_close(in);
    }
}

/* Issue #947: a pinned open of the default source whose server-info query fails reports why: a failed reply gives the
   context's error (PA_ERR_UNKNOWN when it names none), a disconnect that cancels the query gives the connection's, a
   query cancelled with the context up gives the context's (PA_ERR_BADSTATE when it names none), never
   PA_ERR_NOENTITY, which is kept for an answer that names no source. The open releases what it acquired. */
static void
test_pulse_default_source_query_errors(void) {
    static const struct {
        int mode;
        int error;
        int expect;
    } cases[] = {
        {SERVER_INFO_FAILS, PA_ERR_ACCESS, PA_ERR_ACCESS},
        {SERVER_INFO_FAILS, 0, PA_ERR_UNKNOWN},
        {SERVER_INFO_DISCONNECTS, PA_ERR_CONNECTIONTERMINATED, PA_ERR_CONNECTIONTERMINATED},
        {SERVER_INFO_CANCELLED, PA_ERR_KILLED, PA_ERR_KILLED},
        {SERVER_INFO_CANCELLED, 0, PA_ERR_BADSTATE},
    };

    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        reset_pa_simple_fakes();
        g_pa_server_info_mode = cases[i].mode;
        g_pa_server_info_error = cases[i].error;
        dsd_audio_params params;
        DSD_MEMSET(&params, 0, sizeof(params));
        params.sample_rate = 48000;
        params.channels = 1;
        params.bits_per_sample = 16;
        params.exact_device = 1;
        assert(dsd_audio_open_input(&params) == NULL);
        assert(strcmp(dsd_audio_get_error(), pa_strerror(cases[i].expect)) == 0);
        assert(g_pa_server_info_queries == 1 && g_pa_operations_live == 0 && g_pa_streams_made == 0);
        assert(g_pa_mainloops_live == 0 && g_pa_contexts_live == 0 && g_pa_lock_depth == 0);
    }
}

/* Issue #947: the loss count is read under the mainloop lock, which the mainloop thread holds while it delivers a
   stream event: a count read while a move is being delivered sees it, and the lock is released after. The count is
   read before the unlock: a second move, delivered as soon as the lock is released, is not in that read, and is in
   the next. */
static void
test_pulse_loss_count_reads_under_the_lock(void) {
    dsd_audio_stream* in = open_capture_input();
    assert(loss_count(in) == 0U);
    g_pa_event_cb = g_pa_moved_cb;
    g_pa_event_userdata = g_pa_stream_userdata;
    g_pa_unlock_event_cb = g_pa_moved_cb;
    g_pa_unlock_event_userdata = g_pa_stream_userdata;
    const int calls = g_pa_lock_calls;
    assert(loss_count(in) == 1U);
    assert(g_pa_lock_calls == calls + 1 && g_pa_lock_depth == 0 && g_pa_event_cb == NULL);
    assert(g_pa_unlock_event_cb == NULL);
    assert(loss_count(in) == 2U);
    dsd_audio_close(in);
}

/* Issue #947: an open waits for the server only until its deadline, a pinned (exact_device) open and an ordinary one
   alike. A context, a default-source query (pinned opens of the default only) or a stream that never gets ready (a
   stalled server) fails the open with a timeout instead of holding the caller; the deadline's callback wakes the
   waiting open (the fake wait checks it signals); a deadline that fired wins over what got ready on the same wakeup,
   the context included, so nothing more is asked of the server once it passed (no default-source query, no stream);
   the deadline's timer is freed on every path, and a server that answers never sees it fire. An unanswered query is
   cancelled before it is released, and no stream is made. A query the server answers wakes the open by its reply's
   own signal (the fake wait checks it), before the stream is waited for. */
static void
test_pulse_input_open_is_bounded(void) {
    dsd_audio_params params;
    DSD_MEMSET(&params, 0, sizeof(params));
    params.sample_rate = 48000;
    params.channels = 1;
    params.bits_per_sample = 16;
    for (int exact = 0; exact < 2; exact++) {
        params.exact_device = exact;
        for (int run = 0; run < 7; run++) {
            const int stalled = run < 4 ? run : run - 3;
            if (!exact && stalled == 3) {
                continue; /* an ordinary open of the default asks the server nothing */
            }
            reset_pa_simple_fakes();
            g_pa_ready_at_deadline = run >= 4;
            if (stalled == 1) {
                g_pa_context_state = PA_CONTEXT_CONNECTING;
            } else if (stalled == 2) {
                g_pa_stream_state = PA_STREAM_CREATING;
            } else if (stalled == 3) {
                g_pa_server_info_mode = SERVER_INFO_STALLS;
            }
            dsd_audio_stream* in = dsd_audio_open_input(&params);
            assert(g_pa_deadlines_armed == 1 && g_pa_deadlines_freed == 1 && g_pa_lock_depth == 0);
            assert(g_pa_context_connect_flags == (exact ? PA_CONTEXT_NOAUTOSPAWN : PA_CONTEXT_NOFLAGS));
            /* A failed open released everything it acquired, the mainloop stopped first (the fakes check the order). */
            assert(in != NULL || (g_pa_mainloops_live == 0 && g_pa_contexts_live == 0 && g_pa_streams_live == 0));
            if (stalled == 0) {
                assert(in != NULL && g_pa_deadlines_fired == 0 && g_pa_mainloop_running);
                assert(g_pa_server_info_queries == exact && g_pa_waits == exact);
                dsd_audio_close(in);
                assert(g_pa_mainloops_live == 0 && g_pa_contexts_live == 0 && g_pa_streams_live == 0);
                continue;
            }
            /* The stalled stream's pinned open waited for the default-source answer first. */
            assert(in == NULL && g_pa_deadlines_fired == 1 && g_pa_waits == (stalled == 2 && exact ? 2 : 1));
            assert(strcmp(dsd_audio_get_error(), pa_strerror(PA_ERR_TIMEOUT)) == 0);
            assert(g_pa_record_frees == 1 && g_pa_context_disconnects == 1 && g_pa_operations_live == 0);
            if (stalled == 1) {
                assert(g_pa_server_info_queries == 0 && g_pa_streams_made == 0);
            }
            if (stalled == 3) {
                /* Unanswered, the query is cancelled; answered on the deadline's wakeup, it is done and needs none. */
                assert(g_pa_operations_cancelled == (g_pa_ready_at_deadline ? 0 : 1) && g_pa_streams_made == 0);
            }
        }
    }
}

static dsd_audio_params
pinned_params(const char* device, int exact) {
    dsd_audio_params params;
    DSD_MEMSET(&params, 0, sizeof(params));
    params.sample_rate = 48000;
    params.channels = 1;
    params.bits_per_sample = 16;
    params.device = device;
    params.exact_device = exact;
    return params;
}

/* Issue #947: PA_STREAM_DONT_MOVE holds a stream on the source the server attached it to, not the one it was asked
   for: a session policy can route it to another as it connects, and no move is reported then. A pinned open whose
   ready stream records another source fails (PA_ERR_KILLED, as a pinned stream moved later does) rather than read
   it, the named source and the default one alike; one whose stream cannot name its source fails with the context's
   error (PA_ERR_NOTSUPPORTED when it reports none). The failed open releases what it acquired. An unpinned open goes
   where the server routes it, as every input did, and asks nothing. */
static void
test_pulse_pinned_open_checks_its_source(void) {
    static const struct {
        const char* device;
        const char* attached;
        int unnamed;
        int error;
        int expect;
    } cases[] = {
        {"Receiver", "Receiver.filtered", 0, 0, PA_ERR_KILLED},
        {NULL, "other.source", 0, 0, PA_ERR_KILLED},
        {"Receiver", NULL, 1, PA_ERR_NOTSUPPORTED, PA_ERR_NOTSUPPORTED},
        {"Receiver", NULL, 1, PA_ERR_CONNECTIONTERMINATED, PA_ERR_CONNECTIONTERMINATED},
        {"Receiver", NULL, 1, 0, PA_ERR_NOTSUPPORTED},
    };

    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        reset_pa_simple_fakes();
        g_pa_attached_source = cases[i].attached;
        g_pa_attached_unnamed = cases[i].unnamed;
        g_pa_attached_error = cases[i].error;
        const dsd_audio_params params = pinned_params(cases[i].device, 1);
        assert(dsd_audio_open_input(&params) == NULL && g_pa_device_name_queries == 1);
        assert(strcmp(dsd_audio_get_error(), pa_strerror(cases[i].expect)) == 0);
        assert(g_pa_mainloops_live == 0 && g_pa_contexts_live == 0 && g_pa_streams_live == 0);
        assert(g_pa_deadlines_freed == 1 && g_pa_lock_depth == 0);
    }

    /* On the source asked for (by name, or the default named by the server), the pinned open succeeds. */
    for (int named = 0; named < 2; named++) {
        reset_pa_simple_fakes();
        const dsd_audio_params params = pinned_params(named ? "Receiver" : NULL, 1);
        dsd_audio_stream* in = dsd_audio_open_input(&params);
        assert(in != NULL && g_pa_device_name_queries == 1);
        dsd_audio_close(in);
    }

    reset_pa_simple_fakes();
    g_pa_attached_source = "Receiver.filtered";
    const dsd_audio_params params = pinned_params("Receiver", 0);
    dsd_audio_stream* in = dsd_audio_open_input(&params);
    assert(in != NULL && g_pa_device_name_queries == 0);
    dsd_audio_close(in);
}

/* Issue #947: an input discard keeps audio it read for the reads that follow. A pinned stream the server then moves
   records another source, and the reads fail at once, before they return any of the kept audio: a reader that takes
   the error as the sign to reopen does so at the move. An unpinned stream that moves still returns what was kept. */
static void
test_pulse_pinned_move_fails_reads_of_kept_audio(void) {
    for (int pinned = 0; pinned < 2; pinned++) {
        reset_pa_simple_fakes();
        const dsd_audio_params params = pinned_params("Receiver", pinned);
        dsd_audio_stream* in = dsd_audio_open_input(&params);
        assert(in != NULL);
        g_pa_capture_on = 1;
        /* Held: frames 0..299; a mark 1 ms ago keeps the newest 48 (252..299). */
        g_pa_capture_held = 300U;
        assert(dsd_audio_discard_input(in, g_now_ns - 1000000U) == 252);
        fire_stream_event(g_pa_moved_cb, 0);
        int16_t frames[16] = {0};
        if (!pinned) {
            assert(dsd_audio_read_held(in, frames, 16, 0) == 16 && frames[0] == 252);
            assert(dsd_audio_read(in, frames, 16) == 16 && frames[0] == 268);
            dsd_audio_close(in);
            continue;
        }
        for (int again = 0; again < 2; again++) {
            frames[0] = -1;
            assert(dsd_audio_read_held(in, frames, 16, 0) == -1 && frames[0] == -1);
            assert(strcmp(dsd_audio_get_error(), pa_strerror(PA_ERR_KILLED)) == 0);
            assert(dsd_audio_read(in, frames, 16) == -1 && frames[0] == -1);
            assert(strcmp(dsd_audio_get_error(), pa_strerror(PA_ERR_KILLED)) == 0);
        }
        assert(g_pa_lock_depth == 0);
        dsd_audio_close(in);
    }
}

/* Issue #947: a read already waiting on a pinned stream that holds no audio, when the server moves the stream: the
   move's callback wakes it (the fake wait checks it signals), and the read fails (PA_ERR_KILLED) without waiting for
   audio from the other source. An unpinned stream's read keeps waiting, and returns the audio that comes. */
static void
test_pulse_move_wakes_a_waiting_read(void) {
    for (int pinned = 0; pinned < 2; pinned++) {
        reset_pa_simple_fakes();
        const dsd_audio_params params = pinned_params("Receiver", pinned);
        dsd_audio_stream* in = dsd_audio_open_input(&params);
        assert(in != NULL);
        g_pa_capture_on = 1;
        g_pa_move_at_wait = 1;
        int16_t frames[8] = {0};
        if (pinned) {
            assert(dsd_audio_read(in, frames, 8) == -1 && g_pa_waits == 1);
            assert(strcmp(dsd_audio_get_error(), pa_strerror(PA_ERR_KILLED)) == 0);
        } else {
            assert(dsd_audio_read(in, frames, 8) == 8 && g_pa_waits == 2 && frames[0] == 0);
        }
        assert(g_pa_move_at_wait == 0 && loss_count(in) == 1U && g_pa_lock_depth == 0);
        dsd_audio_close(in);
    }
}

/* Issue #947: an open whose context and stream are still connecting when it starts waits for them, and each wakes it
   by its state callback's own signal (the fake wait checks it), well before the deadline: the open succeeds with the
   deadline never fired, pinned or not, named or the default (a pinned open of the default asks the server between the
   two). */
static void
test_pulse_open_waits_for_readiness(void) {
    for (int exact = 0; exact < 2; exact++) {
        for (int named = 0; named < 2; named++) {
            reset_pa_simple_fakes();
            g_pa_ready_on_wait = 1;
            g_pa_context_state = PA_CONTEXT_CONNECTING;
            g_pa_stream_state = PA_STREAM_CREATING;
            const dsd_audio_params params = pinned_params(named ? "Receiver" : NULL, exact);
            dsd_audio_stream* in = dsd_audio_open_input(&params);
            assert(in != NULL && g_pa_deadlines_armed == 1 && g_pa_deadlines_fired == 0 && g_pa_deadlines_freed == 1);
            assert(g_pa_context_state == PA_CONTEXT_READY && g_pa_stream_state == PA_STREAM_READY);
            const int queried = exact && !named;
            assert(g_pa_server_info_queries == queried && g_pa_waits == 2 + queried && g_pa_lock_depth == 0);
            dsd_audio_close(in);
            assert(g_pa_mainloops_live == 0 && g_pa_contexts_live == 0 && g_pa_streams_live == 0);
        }
    }
}

/* Issue #947: the server can move a pinned stream while the open waits for it to be ready, away and back included:
   the stream then records the source asked for, but the move is latched and every read would fail. The open fails
   at once (PA_ERR_KILLED) and releases what it acquired, rather than return a stream no read can use. An unpinned
   stream moved while it opens counts the move and opens. */
static void
test_pulse_pinned_open_moved_while_waiting(void) {
    for (int pinned = 0; pinned < 2; pinned++) {
        for (int named = 0; named < 2; named++) {
            reset_pa_simple_fakes();
            g_pa_ready_on_wait = 1;
            g_pa_move_at_open = 1;
            g_pa_stream_state = PA_STREAM_CREATING;
            const dsd_audio_params params = pinned_params(named ? "Receiver" : NULL, pinned);
            dsd_audio_stream* in = dsd_audio_open_input(&params);
            assert(g_pa_move_at_open == 0 && g_pa_deadlines_fired == 0 && g_pa_deadlines_freed == 1);
            assert(g_pa_lock_depth == 0);
            if (!pinned) {
                assert(in != NULL && loss_count(in) == 1U);
                dsd_audio_close(in);
                continue;
            }
            assert(in == NULL && strcmp(dsd_audio_get_error(), pa_strerror(PA_ERR_KILLED)) == 0);
            assert(g_pa_mainloops_live == 0 && g_pa_contexts_live == 0 && g_pa_streams_live == 0);
        }
    }
}

/* Issue #947: a step of the bounded open that fails at once, with no wait. A deadline timer that cannot be made fails
   the open (PA_ERR_INTERNAL; libpulse gives no error for it) before anything waits or a stream is made, rather than
   open with no bound. A pinned open of the default whose server-info query cannot be sent fails with the context's
   error, and makes no stream. Either open releases the mainloop and the context, and the timer when one was made. */
static void
test_pulse_open_setup_failures(void) {
    for (int exact = 0; exact < 2; exact++) {
        reset_pa_simple_fakes();
        g_pa_deadline_unavailable = 1;
        const dsd_audio_params params = pinned_params(NULL, exact);
        assert(dsd_audio_open_input(&params) == NULL);
        assert(strcmp(dsd_audio_get_error(), pa_strerror(PA_ERR_INTERNAL)) == 0);
        assert(g_pa_deadlines_armed == 0 && g_pa_deadlines_freed == 0 && g_pa_waits == 0);
        assert(g_pa_server_info_queries == 0 && g_pa_streams_made == 0 && g_pa_lock_depth == 0);
        assert(g_pa_mainloops_live == 0 && g_pa_contexts_live == 0 && g_pa_streams_live == 0);
    }

    reset_pa_simple_fakes();
    g_pa_server_info_unavailable = 1;
    g_pa_server_info_error = PA_ERR_CONNECTIONTERMINATED;
    const dsd_audio_params params = pinned_params(NULL, 1);
    assert(dsd_audio_open_input(&params) == NULL);
    assert(strcmp(dsd_audio_get_error(), pa_strerror(PA_ERR_CONNECTIONTERMINATED)) == 0);
    assert(g_pa_server_info_queries == 1 && g_pa_operations_live == 0 && g_pa_streams_made == 0);
    assert(g_pa_deadlines_armed == 1 && g_pa_deadlines_freed == 1 && g_pa_lock_depth == 0);
    assert(g_pa_mainloops_live == 0 && g_pa_contexts_live == 0 && g_pa_streams_live == 0);
}

/* Issue #947: once the server moved a pinned stream, every read fails, one of no frames included, whether or not an
   input discard kept audio for the reads (a read of no frames would otherwise succeed only when nothing was kept).
   Before a move, and on an unpinned stream after one, a read of no frames returns 0. */
static void
test_pulse_pinned_move_fails_reads_of_no_frames(void) {
    for (int pinned = 0; pinned < 2; pinned++) {
        for (int kept = 0; kept < 2; kept++) {
            reset_pa_simple_fakes();
            const dsd_audio_params params = pinned_params("Receiver", pinned);
            dsd_audio_stream* in = dsd_audio_open_input(&params);
            assert(in != NULL);
            g_pa_capture_on = 1;
            if (kept) {
                /* Held: frames 0..299; a mark 1 ms ago keeps the newest 48 for the reads. */
                g_pa_capture_held = 300U;
                assert(dsd_audio_discard_input(in, g_now_ns - 1000000U) == 252);
            }
            int16_t frames[4] = {-1, -1, -1, -1};
            assert(dsd_audio_read(in, frames, 0) == 0 && dsd_audio_read_held(in, frames, 0, 0) == 0);
            fire_stream_event(g_pa_moved_cb, 0);
            const int expect = pinned ? -1 : 0;
            for (int again = 0; again < 2; again++) {
                assert(dsd_audio_read(in, frames, 0) == expect);
                assert(!pinned || strcmp(dsd_audio_get_error(), pa_strerror(PA_ERR_KILLED)) == 0);
                assert(dsd_audio_read_held(in, frames, 0, 0) == expect);
                assert(!pinned || strcmp(dsd_audio_get_error(), pa_strerror(PA_ERR_KILLED)) == 0);
            }
            assert(frames[0] == -1 && g_pa_lock_depth == 0);
            dsd_audio_close(in);
        }
    }
}

int
main(void) {
    g_main_thread = pthread_self();
    test_pulse_keep_moves_only_frames_read();
    test_pulse_size_helpers();
    test_pulse_ring_wrap_read_and_drop();
    test_pulse_output_attr_and_async_buffers();
    test_pulse_async_write_policy();
    test_pulse_sync_output_open_uses_blocking_write();
    test_pulse_output_start_at_once_reaches_the_device();
    test_pulse_sync_drain_gives_up_on_a_stalled_device();
    test_pulse_simple_error_paths();
    test_pulse_async_error_paths();
    test_pulse_async_device_recovery();
    test_pulse_sync_device_recovery();
    test_pulse_enum_callbacks_and_guards();
    test_pulse_enum_run_loop_follows_the_context_state();
    test_pulse_input_discard_of_an_empty_input();
    test_pulse_input_discard_keeps_the_newest();
    test_pulse_input_discard_keeps_what_came_before_it_began();
    test_pulse_input_discard_keeps_what_an_overrun_left();
    test_pulse_input_discard_without_memory_loses_no_new_audio();
    test_pulse_input_discard_never_waits_on_a_stopped_source();
    test_pulse_input_counts_its_losses();
    test_pulse_exact_device_pins_the_stream();
    test_pulse_input_open_is_bounded();
    test_pulse_pinned_stream_fails_when_moved();
    test_pulse_default_source_query_errors();
    test_pulse_loss_count_reads_under_the_lock();
    test_pulse_pinned_open_checks_its_source();
    test_pulse_pinned_move_fails_reads_of_kept_audio();
    test_pulse_move_wakes_a_waiting_read();
    test_pulse_open_waits_for_readiness();
    test_pulse_pinned_open_moved_while_waiting();
    test_pulse_open_setup_failures();
    test_pulse_pinned_move_fails_reads_of_no_frames();
    return 0;
}

// NOLINTEND(bugprone-suspicious-include)
