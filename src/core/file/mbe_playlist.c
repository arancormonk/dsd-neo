// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* What a playlist (-r) does between its frames (issue #1093): it publishes the live status, takes the frontends'
   commands and keeps the pace of a sound device. Both readers call it, the raw one (dsd_mbe.c) and the SDRTrunk one
   (dsd_file.c). */

#include <dsd-neo/core/audio_sink.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/vocoder.h>
#include <dsd-neo/platform/audio.h>
#include <dsd-neo/platform/timing.h>
#include <dsd-neo/runtime/control_pump.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/exitflag.h>
#include <dsd-neo/runtime/telemetry.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/state_fwd.h"
#include "mbe_file_internal.h"
#include "mbe_playlist_test_support.h"

/* The frontends' refresh, as the live decoder's (dsd_frame_sync.c). */
#define DSD_MBE_PUBLISH_INTERVAL_MS 50U
/* One voice frame. */
#define DSD_MBE_FRAME_NS            20000000U

static dsd_mbe_playlist_test_clock s_playlist_test_clock;

void
dsd_mbe_playlist_test_set_clock(dsd_mbe_playlist_test_clock clock) {
    s_playlist_test_clock = clock;
}

static uint64_t
playlist_now_ns(void) {
    return s_playlist_test_clock.now_ns != NULL ? s_playlist_test_clock.now_ns() : dsd_realtime_mono_ns();
}

static void
playlist_sleep_ns(uint64_t ns) {
    if (s_playlist_test_clock.sleep_ns != NULL) {
        s_playlist_test_clock.sleep_ns(ns);
        return;
    }
    dsd_sleep_ns(ns);
}

/* What the sound device has been given so far, by every session of this process. */
static uint64_t
playlist_device_frames(void) {
    return s_playlist_test_clock.device_frames != NULL ? s_playlist_test_clock.device_frames()
                                                       : dsd_audio_sink_device_frames(DSD_AUDIO_SINK_DIGITAL);
}

void
dsd_mbe_playlist_start(dsd_mbe_playlist* list, dsd_mbe_play_ready_fn ready, void* context) {
    *list = (dsd_mbe_playlist){.ready = ready, .context = context, .device_frames = playlist_device_frames()};
}

int
dsd_mbe_playlist_ready(dsd_mbe_playlist* list, dsd_opts* opts, dsd_state* state) {
    if (list == NULL || list->ready == NULL) {
        return 1;
    }
    if (list->ready(opts, state, list->context) != DSD_MBE_PLAY_PROCEED) {
        return 0;
    }
    list->ready = NULL;
    return 1;
}

int
dsd_mbe_playlist_publish_due(const dsd_mbe_playlist* list, uint64_t now_ms) {
    return list->published == 0U || now_ms - list->published_ms >= DSD_MBE_PUBLISH_INTERVAL_MS;
}

/* Whether the run keeps real time. To a sound device it does, its stream open or not (an unmute can fail to open it),
   where the build has a backend that plays. -o null takes frames as fast as they decode, and so do a pipe and a socket
   while they are written: whoever reads them sets the pace. Muted, nothing is written to them, and the rest of the list
   would be over before it could be unmuted. */
static int
playlist_paced(const dsd_opts* opts) {
    switch (opts->audio_out_type) {
        case 0: return strcmp(dsd_audio_backend_name(), "null") != 0;
        case 9: return 0;
        default: return opts->audio_out == 0;
    }
}

/* One frame played. One that wrote nothing (muted, encrypted with no key, withheld) lasts its own length here; one the
   device took is paced by the device's blocking writes, which let the frames after a silent stretch refill its buffer. So
   the list runs ahead of what is heard by what the device buffers and no more. Nothing is carried from frame to frame: a
   device that takes frames and drops them (Android's while it reopens) lets the list skip ahead for that long. */
static void
playlist_pace(dsd_mbe_playlist* list, const dsd_opts* opts) {
    if (!playlist_paced(opts)) {
        return;
    }
    const uint64_t device_frames = playlist_device_frames();
    const int heard = device_frames != list->device_frames;
    list->device_frames = device_frames;
    if (!heard && dsd_exitflag_load() != 1) {
        playlist_sleep_ns(DSD_MBE_FRAME_NS);
    }
}

static void
playlist_publish(dsd_mbe_playlist* list, const dsd_opts* opts, const dsd_state* state, uint64_t now_ms) {
    list->published = 1U;
    list->published_ms = now_ms;
    dsd_telemetry_publish_both_and_redraw(opts, state);
}

void
dsd_mbe_playlist_begin_file(dsd_mbe_playlist* list) {
    if (list != NULL) {
        list->published = 0U;
    }
}

/* What follows one frame's time, @p played or lost: the commands, the status when it is due, and the pace. */
static void
playlist_frame(dsd_mbe_playlist* list, dsd_opts* opts, dsd_state* state, int played) {
    if (list == NULL) {
        return;
    }
    /* The receive policy's verdict first, with a frontend or without: a command's handler publishes too, a frontend can
       attach in the pump, and a call the policy withholds is never published unjudged. */
    dsd_call_state_refresh_receive(opts, state, 0U);
    if (opts->playfiles == 1) {
        dsd_runtime_pump_controls(opts, state);
    }
    if (dsd_telemetry_is_active() && (played || list->published != 0U)) {
        const uint64_t now_ms = playlist_now_ns() / 1000000U;
        if (dsd_mbe_playlist_publish_due(list, now_ms)) {
            playlist_publish(list, opts, state, now_ms);
        }
    }
    playlist_pace(list, opts);
}

void
dsd_mbe_playlist_frame_played(dsd_mbe_playlist* list, dsd_opts* opts, dsd_state* state) {
    playlist_frame(list, opts, state, 1);
}

void
dsd_mbe_playlist_frame_lost(dsd_mbe_playlist* list, dsd_opts* opts, dsd_state* state) {
    playlist_frame(list, opts, state, 0);
}

void
dsd_mbe_playlist_end_file(dsd_mbe_playlist* list, const dsd_opts* opts, dsd_state* state) {
    if (list == NULL || !dsd_telemetry_is_active()) {
        return;
    }
    dsd_call_state_refresh_receive(opts, state, 0U);
    playlist_publish(list, opts, state, playlist_now_ns() / 1000000U);
}
