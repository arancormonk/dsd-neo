// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief A receiver's IF output on a sound card input (issue #947): the reader thread (rtl_if_audio.h).
 *
 * The reader thread owns the audio handle, the converter, the level scratch and the ingest's block: no lock guards
 * them. The lock here guards only the start-up handshake and the stop latch's wait, so a stop wakes a poll or a backoff
 * wait at once.
 */

#include "rtl_if_audio.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <dsd-neo/core/input_level.h>
#include <dsd-neo/core/real_if_settings.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/dsp/real_if.h>
#include <dsd-neo/io/iq_net.h>
#include <dsd-neo/io/iq_net_spec.h>
#include <dsd-neo/io/rtl_stream_c.h>
#include <dsd-neo/platform/audio.h>
#include <dsd-neo/platform/threading.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/exitflag.h>
#include <dsd-neo/runtime/fp_mode.h>
#include <dsd-neo/runtime/input_failure.h>
#include <dsd-neo/runtime/log.h>
#include <mutex>
#include <new>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "rtl_net_iq.h"
#include "rtl_stream_shared.hpp"
#include "rtl_thread.h"

struct input_ring_state;

namespace {

/* No samples for this long on an open device reads as no input (the I/Q stream's stall threshold). */
const uint64_t kIfAudioQuietMs = DSD_IQ_NET_STALL_MS;

const rtl_if_audio_ops kPlatformOps = {dsd_audio_open_input,   dsd_audio_read_held,   dsd_audio_input_loss_count,
                                       dsd_audio_close,        dsd_audio_get_error,   dsd_audio_init,
                                       dsd_thread_audio_enter, dsd_thread_audio_leave};

#ifdef DSD_NEO_ENABLE_INTERNAL_TEST_HOOKS
std::atomic<const rtl_if_audio_ops*> g_test_ops{nullptr};
std::atomic<rtl_if_audio_backoff_fn> g_test_backoff{nullptr};
std::atomic<void*> g_test_backoff_ctx{nullptr};
#endif

/* The running input's state for frontends (rtl_stream_if_audio_state()): one input runs at a time, and a restart
   stops the old reader, which publishes STOPPED as it ends, before the next opens. */
std::atomic<uint64_t> g_published{RTL_IF_AUDIO_STATE_STOPPED};

} // namespace

struct rtl_if_audio {
    rtl_if_audio_ops ops{};
    dsd_if_audio_spec spec{};
    dsd_real_if_settings if_settings{};
    dsd_real_if* conv = nullptr;
    rtl_iq_ingest ingest;
    /* The reader thread's: the device, its channels, the loss count it last accepted, the blocks written when the
       input last went down (it is available again once one more reaches the ring), and the reopen attempts of the
       outage in progress (cleared by the first audio accepted, not by an open). */
    dsd_audio_stream* stream = nullptr;
    int channels = 0;
    uint64_t loss_seen = 0U;
    uint64_t blocks_when_down = 0U;
    uint64_t spec_key = 0U; /* if_audio_spec_key() of the input, set before the reader starts */
    unsigned outage_attempts = 0U;
#ifdef DSD_NEO_ENABLE_INTERNAL_TEST_HOOKS
    /* rtl_if_audio_test_set_backoff()'s, as the reader was created. */
    rtl_if_audio_backoff_fn backoff = nullptr;
    void* backoff_ctx = nullptr;
#endif
    /* Audio taken since the last boundary (or the open): a stall after it is a gap, one before it is not. */
    bool audio_since_boundary = false;
    /* The channels the one-channel notice was last said for (0: none since the outage began, or since the start). */
    int channels_said = 0;
    int16_t* pcm = nullptr;       /* one read, interleaved */
    float* lanes = nullptr;       /* the read as two float lanes per frame */
    float* baseband = nullptr;    /* the converter's output */
    float* level_lanes = nullptr; /* lanes collected until they span a block */
    float* level_scratch = nullptr;
    size_t level_fill = 0U;
    rtl_net_iq_boundary_fn on_boundary = nullptr;
    void* boundary_ctx = nullptr;
    /* The handshake and the stop latch. */
    std::mutex lock;
    std::condition_variable wake;
    bool stop = false;
    std::atomic<int> stop_latched{0}; /* stop, for rtl_if_audio_get_state() */
    bool go = false;
    bool startup_done = false;
    bool startup_ok = false;
    bool startup_cancelled = false;
    bool thread_started = false;
    bool started = false;
    dsd_thread_t thread{};
    std::atomic<int> available{0};
    std::atomic<int> channels_open{0};
    std::atomic<uint64_t> opens{0U};
    std::atomic<uint64_t> open_failures{0U};
    std::atomic<uint64_t> mono_opens{0U};
    std::atomic<uint64_t> read_failures{0U};
    std::atomic<uint64_t> losses{0U};
    std::atomic<uint64_t> reads_dropped{0U};
    std::atomic<uint64_t> boundaries{0U};
    std::atomic<uint64_t> frames_read{0U};
    std::atomic<uint64_t> converter_resets{0U};
    std::atomic<uint64_t> mono_notices{0U};
    std::atomic<uint64_t> level_publishes{0U};
    std::atomic<double> level_rms_dbfs{0.0};
    std::atomic<double> level_peak_dbfs{0.0};
    std::atomic<double> level_clip_pct{0.0};
};

/* The open a published state belongs to: the input's canonical spec and the IF settings it converts with (the whole
   of what a frontend shows beside the state), hashed to 48 bits (FNV-1a), never 0. 0 for none. */
static uint64_t
if_audio_spec_key(const dsd_if_audio_spec* spec, const dsd_real_if_settings* settings) {
    char text[DSD_IF_AUDIO_SPEC_TEXT_MAX + 48];
    if (!spec || !settings || dsd_if_audio_spec_format(spec, text, DSD_IF_AUDIO_SPEC_TEXT_MAX) < 0) {
        return 0U;
    }
    const size_t len = strlen(text);
    DSD_SNPRINTF(text + len, sizeof text - len, "|%u|%u|%u", (unsigned)settings->if_hz, (unsigned)settings->inverted,
                 (unsigned)settings->lane);
    uint64_t hash = 14695981039346656037ULL;
    for (const char* p = text; *p != '\0'; p++) {
        hash ^= (unsigned char)*p;
        hash *= 1099511628211ULL;
    }
    hash &= 0xFFFFFFFFFFFFULL;
    return hash != 0U ? hash : 1U;
}

/* The state, its channels and the input it belongs to (@p key, if_audio_spec_key()) in one value, so a reader never
   takes a combination the reader never published, nor one input's state for another's. */
static void
if_audio_publish(uint64_t key, rtl_if_audio_input_state state, int channels) {
    g_published.store((uint64_t)state | ((uint64_t)(channels & 0xff) << 8) | (key << 16), std::memory_order_release);
}

extern "C" rtl_if_audio_input_state
rtl_stream_if_audio_state(int* out_channels) {
    const uint64_t published = g_published.load(std::memory_order_acquire);
    if (out_channels) {
        *out_channels = (int)((published >> 8) & 0xffU);
    }
    return (rtl_if_audio_input_state)(published & 0xffU);
}

extern "C" rtl_if_audio_input_state
rtl_stream_if_audio_state_of(const char* spec, const dsd_real_if_settings* settings, int* out_channels) {
    if (out_channels) {
        *out_channels = 0;
    }
    dsd_if_audio_spec parsed;
    if (!spec || !settings || dsd_if_audio_spec_parse(spec, &parsed, NULL, 0U) != 0) {
        return RTL_IF_AUDIO_STATE_STOPPED;
    }
    const uint64_t published = g_published.load(std::memory_order_acquire);
    if ((published >> 16) != if_audio_spec_key(&parsed, settings)) {
        return RTL_IF_AUDIO_STATE_STOPPED;
    }
    if (out_channels) {
        *out_channels = (int)((published >> 8) & 0xffU);
    }
    return (rtl_if_audio_input_state)(published & 0xffU);
}

#ifdef DSD_NEO_ENABLE_INTERNAL_TEST_HOOKS
void
rtl_if_audio_test_set_ops(const rtl_if_audio_ops* ops) {
    g_test_ops.store(ops, std::memory_order_release);
}

void
rtl_if_audio_test_set_backoff(rtl_if_audio_backoff_fn fn, void* ctx) {
    g_test_backoff_ctx.store(ctx, std::memory_order_relaxed);
    g_test_backoff.store(fn, std::memory_order_release);
}
#endif

/* Whether the reader is to end: its stop, or the process exiting, which latches the stop. */
static bool
if_audio_stopping(rtl_if_audio* a) {
    std::lock_guard<std::mutex> guard(a->lock);
    if (!a->stop && dsd_exitflag_load()) {
        a->stop = true;
        a->stop_latched.store(1, std::memory_order_release);
    }
    return a->stop;
}

/* Wait @p ms of real time, or less when a stop comes. Returns true when the reader is to end. */
static bool
if_audio_wait(rtl_if_audio* a, unsigned ms) {
    std::unique_lock<std::mutex> guard(a->lock);
    if (!a->stop) {
        (void)a->wake.wait_for(guard, std::chrono::milliseconds(ms), [a] { return a->stop; });
    }
    if (!a->stop && dsd_exitflag_load()) {
        a->stop = true;
        a->stop_latched.store(1, std::memory_order_release);
    }
    return a->stop;
}

/* The input is down (closed, or stalled): no stream until a block of what comes next reaches the ring. */
static void
if_audio_mark_down(rtl_if_audio* a) {
    a->blocks_when_down = a->ingest.blocks_written.load(std::memory_order_relaxed);
    a->available.store(0, std::memory_order_release);
}

/* Close the device. The input reads as down before the host call: a backend's stop or close may block, and the
   decoder takes its no-stream path meanwhile. */
static void
if_audio_close(rtl_if_audio* a) {
    if_audio_mark_down(a);
    if (a->stream) {
        a->ops.close(a->stream);
        a->stream = nullptr;
    }
    a->channels = 0;
    a->channels_open.store(0, std::memory_order_relaxed);
}

/* Log that the device did not open, with the backend's reason when it gives one. */
static void
if_audio_log_open_failure(const rtl_if_audio* a) {
    const char* why = a->ops.get_error ? a->ops.get_error() : NULL;
    const int said = why && why[0];
    LOG_ERROR("IF audio: cannot open %s%s at 48 kHz%s%s.\n", a->spec.device[0] ? "the input device " : "",
              a->spec.device[0] ? a->spec.device : "the default input device", said ? ": " : "", said ? why : "");
}

/* The device opened at 48 kHz 16-bit, stereo and then once mono, exactly the device named (or the default as it is
   now); NULL when neither opens. @p out_channels gets the channels it opened with. A stop that landed during the
   stereo open is not kept waiting by a mono one. */
static dsd_audio_stream*
if_audio_open_stream(rtl_if_audio* a, int* out_channels) {
    dsd_audio_params params = {};
    params.sample_rate = (int)RTL_IF_AUDIO_RATE_HZ;
    params.channels = 2;
    params.bits_per_sample = 16;
    params.device = a->spec.device[0] != '\0' ? a->spec.device : nullptr;
    params.app_name = "dsd-neo";
    params.exact_device = 1;
    *out_channels = 2;
    dsd_audio_stream* stream = a->ops.open_input(&params);
    if (!stream && !if_audio_stopping(a)) {
        params.channels = 1;
        *out_channels = 1;
        stream = a->ops.open_input(&params);
    }
    return stream;
}

/* Open the device (if_audio_open_stream()) and check that it reports its losses: 0, or -1. A stream's count starts at
   0 at its open, so the reader accepts 0: a count already moved by the first poll (a suspend just after the capture
   started) is a loss like any other, and the device reopens. @p quiet: log no failure (a retry the reader logged
   once). */
static int
if_audio_open(rtl_if_audio* a, int quiet) {
    int channels = 0;
    dsd_audio_stream* stream = if_audio_open_stream(a, &channels);
    if (!stream) {
        a->open_failures.fetch_add(1U, std::memory_order_relaxed);
        /* An open a stop cut short is no device failure to report. */
        if (!quiet && !if_audio_stopping(a)) {
            if_audio_log_open_failure(a);
        }
        return -1;
    }
    uint64_t count = 0U;
    if (a->ops.loss_count(stream, &count) != 0) {
        /* A backend that cannot report a loss cannot run this input: a gap would splice unseen. */
        a->ops.close(stream);
        a->open_failures.fetch_add(1U, std::memory_order_relaxed);
        if (!quiet) {
            LOG_ERROR("IF audio: the audio backend does not report lost input; it cannot run this input.\n");
        }
        return -1;
    }
    a->stream = stream;
    a->channels = channels;
    a->loss_seen = 0U;
    a->channels_open.store(channels, std::memory_order_relaxed);
    a->opens.fetch_add(1U, std::memory_order_relaxed);
    if (channels == 1) {
        a->mono_opens.fetch_add(1U, std::memory_order_relaxed);
    }
    return 0;
}

/* Say once that the device runs with one channel: at the start, and on the first audio after each outage, never for
   each tentative handle a reopen tries. */
static void
if_audio_say_channels(rtl_if_audio* a) {
    if (a->channels_said == a->channels) {
        return;
    }
    a->channels_said = a->channels;
    if (a->channels == 1) {
        a->mono_notices.fetch_add(1U, std::memory_order_relaxed);
        LOG_WARN("IF audio: the device opened with one channel only; left and right cannot be told apart, so every "
                 "--if-channel setting reads that channel.\n");
    }
}

/* The lanes of @p frames frames of one read: int16 / 32768, a one-channel read repeated in both lanes. */
static void
if_audio_lanes(rtl_if_audio* a, size_t frames) {
    if (a->channels == 2) {
        for (size_t i = 0U; i < frames * 2U; i++) {
            a->lanes[i] = (float)a->pcm[i] * (1.0f / 32768.0f);
        }
        return;
    }
    for (size_t i = 0U; i < frames; i++) {
        const float v = (float)a->pcm[i] * (1.0f / 32768.0f);
        a->lanes[i * 2U] = v;
        a->lanes[i * 2U + 1U] = v;
    }
}

/* Publish the level of the lanes read, each snapshot over at least one block's worth of frames, as the I/Q stream
   publishes its own: a short read waits for the reads after it, so a few samples near the rail cannot read as
   clipping. */
static void
if_audio_publish_level(rtl_if_audio* a, const float* lanes, size_t frames) {
    const size_t span = a->ingest.chunk_pairs;
    while (frames > 0U) {
        const size_t take = frames < span - a->level_fill ? frames : span - a->level_fill;
        DSD_MEMCPY(a->level_lanes + a->level_fill * 2U, lanes, take * 2U * sizeof(float));
        a->level_fill += take;
        lanes += take * 2U;
        frames -= take;
        if (a->level_fill == span) {
            dsd_input_level_snapshot snapshot;
            if (rtl_real_if_level(a->level_lanes, span, a->channels == 2, (int)a->if_settings.lane, a->level_scratch,
                                  &snapshot)
                == 0) {
                rtl_stream_input_level_publish(&snapshot);
                a->level_rms_dbfs.store(snapshot.rms_dbfs, std::memory_order_relaxed);
                a->level_peak_dbfs.store(snapshot.peak_dbfs, std::memory_order_relaxed);
                a->level_clip_pct.store(snapshot.clip_pct, std::memory_order_relaxed);
                a->level_publishes.fetch_add(1U, std::memory_order_release);
            }
            a->level_fill = 0U;
        }
    }
}

/* What follows does not follow what came before (a reopened device): the partial block, the converter, the level
   being collected and the resampler start over, and the stream's boundary runs before the first new sample. */
static void
if_audio_boundary(rtl_if_audio* a) {
    rtl_iq_ingest_restart(&a->ingest);
    dsd_real_if_reset(a->conv, 0U);
    a->converter_resets.fetch_add(1U, std::memory_order_relaxed);
    a->level_fill = 0U;
    a->audio_since_boundary = false;
    if (a->on_boundary) {
        a->on_boundary(RTL_STREAM_GAP_REASON_NET_RECONNECT, a->boundary_ctx);
    }
    a->boundaries.fetch_add(1U, std::memory_order_release);
}

static void
if_audio_take(rtl_if_audio* a, size_t frames) {
    if_audio_lanes(a, frames);
    if_audio_publish_level(a, a->lanes, frames);
    (void)dsd_real_if_process(a->conv, a->lanes, frames, a->baseband);
    rtl_iq_ingest_push(&a->ingest, a->baseband, frames);
    a->audio_since_boundary = true;
    a->frames_read.fetch_add((uint64_t)frames, std::memory_order_release);
    if (a->ingest.blocks_written.load(std::memory_order_relaxed) > a->blocks_when_down) {
        a->available.store(1, std::memory_order_release);
    }
}

/* The wait before reopen attempt @p attempt (> 0) of the outage: the I/Q stream's backoff
   (dsd_iq_net_backoff_wait_ms()), or what a test's hook takes instead. */
static unsigned
if_audio_backoff_ms(const rtl_if_audio* a, unsigned attempt) {
    const unsigned wait_ms = dsd_iq_net_backoff_wait_ms(attempt);
#ifdef DSD_NEO_ENABLE_INTERNAL_TEST_HOOKS
    if (a->backoff != nullptr) {
        return a->backoff(wait_ms, a->backoff_ctx);
    }
#else
    (void)a;
#endif
    return wait_ms;
}

/* Reopen after a failure or a loss: at once, then after the I/Q stream's backoff per attempt of the outage, an open
   whose device failed before it delivered audio counted too (a device that opens and fails its first read is not
   reopened at once each time). The count stops at the backoff's cap (dsd_iq_net_backoff_next_attempt()), so however
   long the outage runs it never wraps back to a reopen at once. Returns true when the reader is to end (the device is
   then closed). */
static bool
if_audio_reopen(rtl_if_audio* a) {
    for (;;) {
        const unsigned attempt = a->outage_attempts;
        if (attempt > 0U) {
            if (if_audio_wait(a, if_audio_backoff_ms(a, attempt))) {
                return true;
            }
        } else if (if_audio_stopping(a)) {
            return true;
        }
        /* Quiet: the reader logged the loss once, and logs again when audio comes back. */
        const int rc = if_audio_open(a, 1);
        a->outage_attempts = dsd_iq_net_backoff_next_attempt(a->outage_attempts);
        if (if_audio_stopping(a)) {
            /* A stop that landed during the open: what opened is closed before the thread ends. */
            if_audio_close(a);
            return true;
        }
        if (rc == 0) {
            return false;
        }
    }
}

/* A read that failed (@p got negative) or saw the loss count move: count it, log the first of a run, drop the read and
   the device with what it still holds, and reopen. Returns true when the reader is to end. */
static bool
if_audio_go_down(rtl_if_audio* a, int got, bool* down_logged) {
    if (got < 0) {
        a->read_failures.fetch_add(1U, std::memory_order_relaxed);
    } else {
        a->losses.fetch_add(1U, std::memory_order_relaxed);
        if (got > 0) {
            a->reads_dropped.fetch_add(1U, std::memory_order_relaxed);
        }
    }
    if (!*down_logged) {
        LOG_WARN("IF audio: %s; reopening the device.\n", got < 0 ? "the input failed" : "the input lost audio");
        *down_logged = true;
    }
    /* The outage is published before the device closes, whose host call may block: the stream reads as down, the
       frontends say it reopens, and the level it showed goes. */
    if_audio_mark_down(a);
    if_audio_publish(a->spec_key, RTL_IF_AUDIO_STATE_REOPENING, 0);
    rtl_stream_input_level_reset();
    a->channels_said = 0;
    /* The read's frames may hold the gap anywhere: they go, and the device with what it still holds. */
    if_audio_close(a);
    return if_audio_reopen(a);
}

/* A poll that read nothing: no input once nothing came for kIfAudioQuietMs, then a wait. A stall after audio is a gap
   in what the decoder reads: *@p owe_boundary latches one boundary, which drops the partial block, the converter's
   state and the level window before the first new frame is taken. A device that has sent nothing since the last
   boundary (an initially silent one) makes no gap. True when the reader is to end. */
static bool
if_audio_idle(rtl_if_audio* a, uint64_t last_audio_ms, bool* owe_boundary) {
    if (dsd_realtime_mono_ms() - last_audio_ms >= kIfAudioQuietMs) {
        if_audio_publish(a->spec_key, RTL_IF_AUDIO_STATE_NO_INPUT, a->channels);
        if_audio_mark_down(a);
        if (a->audio_since_boundary) {
            *owe_boundary = true;
        }
    }
    return if_audio_wait(a, RTL_IF_AUDIO_POLL_MS);
}

/* The read loop, once the reader may write. A read and the loss count after it decide what the read's frames are. */
static void
if_audio_run(rtl_if_audio* a) {
    bool owe_boundary = false;
    bool down_logged = false;
    uint64_t last_audio_ms = dsd_realtime_mono_ms();
    if_audio_publish(a->spec_key, RTL_IF_AUDIO_STATE_NO_INPUT, a->channels);
    while (!if_audio_stopping(a)) {
        const int got = a->ops.read_held(a->stream, a->pcm, RTL_IF_AUDIO_READ_FRAMES, 0);
        uint64_t count = 0U;
        const bool lost = got >= 0 && (a->ops.loss_count(a->stream, &count) != 0 || count != a->loss_seen);
        if (if_audio_stopping(a)) {
            /* A stop that landed during the poll: what it read goes, and no boundary runs. */
            return;
        }
        if (got < 0 || lost) {
            if (if_audio_go_down(a, got, &down_logged)) {
                return;
            }
            owe_boundary = true;
            last_audio_ms = dsd_realtime_mono_ms();
            if_audio_publish(a->spec_key, RTL_IF_AUDIO_STATE_NO_INPUT, a->channels);
            continue;
        }
        if (got == 0) {
            if (if_audio_idle(a, last_audio_ms, &owe_boundary)) {
                return;
            }
            continue;
        }
        /* Audio that comes the stall time or more after the last audio is past a gap as well, though no empty poll saw
           the deadline pass (a read the host held until it came): checked on the same clock as the empty polls. */
        if (a->audio_since_boundary && dsd_realtime_mono_ms() - last_audio_ms >= kIfAudioQuietMs) {
            if_audio_mark_down(a);
            owe_boundary = true;
        }
        if (owe_boundary) {
            if_audio_boundary(a);
            owe_boundary = false;
        }
        if (down_logged) {
            LOG_INFO("IF audio: input again.\n");
            down_logged = false;
        }
        if_audio_say_channels(a);
        a->outage_attempts = 0U;
        if_audio_take(a, (size_t)got);
        last_audio_ms = dsd_realtime_mono_ms();
        if_audio_publish(a->spec_key, RTL_IF_AUDIO_STATE_RECEIVING, a->channels);
    }
}

/* The first open, between two checks of the stop latch: none starts once the process is exiting, and one a stop came
   during is closed and not reported as started, nor, when it did not open, as a device failure. 0 when the device
   opened; -1 when it did not; 1 when a stop came. */
static int
if_audio_first_open(rtl_if_audio* a) {
    if (if_audio_stopping(a)) {
        return 1;
    }
    if (if_audio_open(a, 0) != 0) {
        /* A stop during the stereo open skips the mono one (if_audio_open_stream()): a cancellation, not a device that
           does not open. */
        return if_audio_stopping(a) ? 1 : -1;
    }
    if (if_audio_stopping(a)) {
        if_audio_close(a);
        return 1;
    }
    if_audio_say_channels(a);
    return 0;
}

static DSD_THREAD_RETURN_TYPE DSD_RTL_THREAD_CALL
if_audio_thread_main(void* arg) {
    rtl_if_audio* a = static_cast<rtl_if_audio*>(arg);
    dsd_runtime_fp_mode_apply_thread("if_audio");
    /* The thread opens, reads and closes the device itself: on Windows that needs a COM apartment of its own for the
       whole time (PortAudio's WASAPI activates the device on the opening thread and enters none for a blocking stream;
       it reports CO_E_NOTINITIALIZED otherwise). */
    const int entered = a->ops.thread_enter != nullptr ? a->ops.thread_enter() : 0;
    if (entered < 0) {
        LOG_WARN("IF audio: the reader could not prepare its thread for audio; opening the device anyway.\n");
    }
    const int rc = if_audio_first_open(a);
    bool run = false;
    {
        std::unique_lock<std::mutex> guard(a->lock);
        a->startup_done = true;
        a->startup_ok = rc == 0;
        a->startup_cancelled = rc > 0;
        a->wake.notify_all();
        if (rc == 0) {
            a->wake.wait(guard, [a] { return a->go || a->stop; });
            run = !a->stop;
        }
    }
    if (run) {
        if_audio_run(a);
    }
    if_audio_close(a);
    if (a->ops.thread_leave != nullptr) {
        a->ops.thread_leave(entered);
    }
    if_audio_publish(a->spec_key, RTL_IF_AUDIO_STATE_STOPPED, 0);
    DSD_THREAD_RETURN;
}

static void
if_audio_free(rtl_if_audio* a) {
    if (!a) {
        return;
    }
    rtl_iq_ingest_free(&a->ingest);
    dsd_real_if_destroy(a->conv);
    free(a->pcm);
    free(a->lanes);
    free(a->baseband);
    free(a->level_lanes);
    free(a->level_scratch);
    delete a;
}

static int
if_audio_alloc(rtl_if_audio* a, const rtl_if_audio_config* cfg, input_ring_state* ring) {
    rtl_iq_ingest_config icfg = {};
    icfg.ring = ring;
    icfg.source_rate_hz = RTL_IF_AUDIO_RATE_HZ;
    icfg.dsp_input_rate_hz = cfg->dsp_input_rate_hz;
    icfg.final_dsp_rate_hz = cfg->final_dsp_rate_hz;
    icfg.who = "IF audio";
    icfg.source_noun = "input";
    if (rtl_iq_ingest_init(&a->ingest, &icfg) != 0) {
        return -1;
    }
    const size_t span = a->ingest.chunk_pairs;
    a->pcm = static_cast<int16_t*>(calloc((size_t)RTL_IF_AUDIO_READ_FRAMES * 2U, sizeof(int16_t)));
    a->lanes = static_cast<float*>(calloc((size_t)RTL_IF_AUDIO_READ_FRAMES * 2U, sizeof(float)));
    a->baseband = static_cast<float*>(calloc((size_t)RTL_IF_AUDIO_READ_FRAMES * 2U, sizeof(float)));
    a->level_lanes = static_cast<float*>(calloc(span * 2U, sizeof(float)));
    a->level_scratch = static_cast<float*>(calloc(span, sizeof(float)));
    return (a->pcm && a->lanes && a->baseband && a->level_lanes && a->level_scratch) ? 0 : -1;
}

/* The converter for @p cfg's IF at the sound card's 48 kHz; false, said and reported, when that IF cannot be converted. */
static bool
if_audio_make_converter(rtl_if_audio* a, const rtl_if_audio_config* cfg) {
    dsd_real_if_params params = {};
    params.sample_rate_hz = RTL_IF_AUDIO_RATE_HZ;
    params.if_hz = cfg->if_settings.if_hz;
    params.inverted = cfg->if_settings.inverted ? 1 : 0;
    params.lane = (dsd_real_if_lane)cfg->if_settings.lane;
    dsd_real_if_status status = DSD_REAL_IF_OK;
    a->conv = dsd_real_if_create(&params, &status);
    if (!a->conv) {
        LOG_ERROR("IF audio: an IF of %u Hz at 48 kHz cannot be converted: %s.\n", (unsigned)params.if_hz,
                  dsd_real_if_status_text(status));
        /* A stop or exit by now cancels the create: its failure is not reported over an earlier one. */
        if (!if_audio_stopping(a)) {
            dsd_input_failure_report_open(DSD_INPUT_FAILURE_CONFIGURATION, 0);
        }
        return false;
    }
    return true;
}

/* Start the audio backend on this thread, then the reader thread, and wait for its first open. The backend starts
   here, on the thread that creates the reader, never lazily on the reader at its first open: the session's audio
   cleanup runs on that thread, and PortAudio's start and end belong to one thread. True when the device opened; false,
   said, with the thread joined, otherwise (a failure reported unless a stop cancelled the open: one before the backend
   starts, while it starts, or during the first open). */
static bool
if_audio_launch(rtl_if_audio* a) {
    if (if_audio_stopping(a)) {
        LOG_INFO("IF audio: stopped before the input started.\n");
        return false;
    }
    if (a->ops.init != nullptr && a->ops.init() != 0) {
        if (if_audio_stopping(a)) {
            LOG_INFO("IF audio: stopped before the input started.\n");
            return false;
        }
        LOG_ERROR("IF audio: the audio backend did not start: %s.\n",
                  a->ops.get_error != nullptr && a->ops.get_error() != nullptr ? a->ops.get_error() : "unknown error");
        dsd_input_failure_report_open(DSD_INPUT_FAILURE_DEVICE, 0);
        return false;
    }
    if_audio_publish(a->spec_key, RTL_IF_AUDIO_STATE_OPENING, 0);
    if (dsd_thread_create(&a->thread, if_audio_thread_main, a) != 0) {
        LOG_ERROR("IF audio: cannot start its reader.\n");
        if_audio_publish(a->spec_key, RTL_IF_AUDIO_STATE_STOPPED, 0);
        return false;
    }
    a->thread_started = true;
    bool ok = false;
    bool cancelled = false;
    {
        std::unique_lock<std::mutex> guard(a->lock);
        a->wake.wait(guard, [a] { return a->startup_done; });
        ok = a->startup_ok;
        cancelled = a->startup_cancelled;
    }
    if (ok) {
        return true;
    }
    /* The thread ends after a failed or stopped first open: join it, and report a device failure (a stop is the process
       exiting, not the device). */
    (void)dsd_thread_join(a->thread);
    a->thread_started = false;
    if (cancelled) {
        LOG_INFO("IF audio: stopped before the input started.\n");
    } else {
        dsd_input_failure_report_open(DSD_INPUT_FAILURE_DEVICE, 0);
    }
    return false;
}

struct rtl_if_audio*
rtl_if_audio_create(const rtl_if_audio_config* cfg, input_ring_state* ring) {
    if (!cfg || !ring || cfg->dsp_input_rate_hz == 0U) {
        return nullptr;
    }
    rtl_if_audio* a = new (std::nothrow) rtl_if_audio();
    if (!a) {
        return nullptr;
    }
    a->ops = kPlatformOps;
#ifdef DSD_NEO_ENABLE_INTERNAL_TEST_HOOKS
    if (const rtl_if_audio_ops* ops = g_test_ops.load(std::memory_order_acquire)) {
        a->ops = *ops;
    }
    a->backoff = g_test_backoff.load(std::memory_order_acquire);
    a->backoff_ctx = g_test_backoff_ctx.load(std::memory_order_relaxed);
#endif
    a->spec = cfg->spec;
    a->spec_key = if_audio_spec_key(&cfg->spec, &cfg->if_settings);
    a->if_settings = cfg->if_settings;
    a->on_boundary = cfg->on_boundary;
    a->boundary_ctx = cfg->boundary_ctx;
    /* A stop or exit before anything is set up cancels the create (issue #1027): nothing opens, nothing is reported. */
    if (if_audio_stopping(a)) {
        LOG_INFO("IF audio: stopped before the input started.\n");
        if_audio_free(a);
        return nullptr;
    }
    if (!if_audio_make_converter(a, cfg)) {
        if_audio_free(a);
        return nullptr;
    }
    if (if_audio_alloc(a, cfg, ring) != 0) {
        LOG_ERROR("IF audio: cannot set up its input buffers.\n");
        if_audio_free(a);
        return nullptr;
    }
    if (!if_audio_launch(a)) {
        if_audio_free(a);
        return nullptr;
    }
    /* Opened: an earlier open's failure is not this session's, as an RTL-SDR's or Airspy's open takes it back
       (issue #1027); a failure that is not an open's stays. */
    dsd_input_failure_open_succeeded();
    LOG_INFO("IF audio: reading %s at 48 kHz, %d channel%s.\n",
             a->spec.device[0] ? a->spec.device : "the default input device", a->channels_open.load(),
             a->channels_open.load() == 1 ? "" : "s");
    return a;
}

int
rtl_if_audio_start(rtl_if_audio* a) {
    if (!a || !a->thread_started) {
        return -1;
    }
    std::lock_guard<std::mutex> guard(a->lock);
    if (a->started || a->stop) {
        return -1;
    }
    a->started = true;
    a->go = true;
    a->wake.notify_all();
    return 0;
}

void
rtl_if_audio_stop(rtl_if_audio* a) {
    if (!a) {
        return;
    }
    {
        std::lock_guard<std::mutex> guard(a->lock);
        a->stop = true;
        a->stop_latched.store(1, std::memory_order_release);
        a->wake.notify_all();
    }
    if (a->thread_started) {
        (void)dsd_thread_join(a->thread);
        a->thread_started = false;
    }
}

void
rtl_if_audio_destroy(rtl_if_audio* a) {
    if (!a) {
        return;
    }
    rtl_if_audio_stop(a);
    if_audio_free(a);
}

int
rtl_if_audio_available(const rtl_if_audio* a) {
    return a ? a->available.load(std::memory_order_acquire) : 0;
}

const dsd_if_audio_spec*
rtl_if_audio_spec(const rtl_if_audio* a) {
    return a ? &a->spec : nullptr;
}

uint32_t
rtl_if_audio_block_samples(const rtl_if_audio* a) {
    return a ? a->ingest.chunk_pairs : 0U;
}

int
rtl_if_audio_resample_info(const rtl_if_audio* a, int* out_l, int* out_m, double* out_ppm) {
    return a ? rtl_iq_ingest_resample_info(&a->ingest, out_l, out_m, out_ppm) : 0;
}

void
rtl_if_audio_get_state(const rtl_if_audio* a, rtl_if_audio_state* out) {
    if (!out) {
        return;
    }
    *out = rtl_if_audio_state{};
    if (!a) {
        return;
    }
    out->frames_read = a->frames_read.load(std::memory_order_acquire);
    out->boundaries = a->boundaries.load(std::memory_order_acquire);
    out->opens = a->opens.load(std::memory_order_relaxed);
    out->open_failures = a->open_failures.load(std::memory_order_relaxed);
    out->mono_opens = a->mono_opens.load(std::memory_order_relaxed);
    out->read_failures = a->read_failures.load(std::memory_order_relaxed);
    out->losses = a->losses.load(std::memory_order_relaxed);
    out->reads_dropped = a->reads_dropped.load(std::memory_order_relaxed);
    out->blocks_written = a->ingest.blocks_written.load(std::memory_order_relaxed);
    out->blocks_dropped = a->ingest.blocks_dropped.load(std::memory_order_relaxed);
    out->converter_resets = a->converter_resets.load(std::memory_order_relaxed);
    out->mono_notices = a->mono_notices.load(std::memory_order_relaxed);
    out->level_publishes = a->level_publishes.load(std::memory_order_acquire);
    out->level_rms_dbfs = a->level_rms_dbfs.load(std::memory_order_relaxed);
    out->level_peak_dbfs = a->level_peak_dbfs.load(std::memory_order_relaxed);
    out->level_clip_pct = a->level_clip_pct.load(std::memory_order_relaxed);
    out->channels = a->channels_open.load(std::memory_order_relaxed);
    out->stop_latched = a->stop_latched.load(std::memory_order_acquire);
}
