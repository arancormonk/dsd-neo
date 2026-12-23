// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* What a playlist (-r) does between its frames (issue #1093): it publishes the live status, takes the frontends'
   commands and keeps the pace of a sound device. Both readers call it, the raw one (dsd_mbe.c) and the SDRTrunk one
   (dsd_file.c). */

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
/* One voice frame's place on the pacer's clock. A frame is 20 ms; the 0.02 % taken off keeps the pacer from holding
   back a sound device whose clock runs a little fast, which would drain its buffer over a long list. */
#define DSD_MBE_PACE_FRAME_NS       19996000U
/* The longest one sleep lasts: Stop is looked at after each. */
#define DSD_MBE_PACE_SLEEP_NS       20000000U
/* How far the playlist may run ahead of real time: more than a sound device buffers, so its own blocking write paces
   what is heard. */
#define DSD_MBE_PACE_LEAD_NS        200000000U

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

void
dsd_mbe_playlist_pace_add(dsd_mbe_playlist* list, uint64_t now_ns) {
    if (list->paced == 0U || now_ns >= list->pace_due_ns) {
        /* The first frame, or the playlist fell behind (a blocked write, a slow file read): the clock starts here. */
        list->paced = 1U;
        list->pace_due_ns = now_ns;
    }
    list->pace_due_ns += DSD_MBE_PACE_FRAME_NS;
}

uint64_t
dsd_mbe_playlist_pace_wait_ns(const dsd_mbe_playlist* list, uint64_t now_ns) {
    const uint64_t lead_ns = list->pace_due_ns > now_ns ? list->pace_due_ns - now_ns : 0U;
    return lead_ns > DSD_MBE_PACE_LEAD_NS ? lead_ns - DSD_MBE_PACE_LEAD_NS : 0U;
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

/* One frame played: waits while the playlist is further ahead of real time than its lead. What is heard is paced by the
   device's own writes; this holds back a frame that wrote nothing (muted, encrypted with no key, withheld). */
static void
playlist_pace(dsd_mbe_playlist* list, const dsd_opts* opts) {
    if (!playlist_paced(opts)) {
        list->paced = 0U;
        return;
    }
    const uint64_t now_ns = playlist_now_ns();
    dsd_mbe_playlist_pace_add(list, now_ns);
    uint64_t wait_ns = dsd_mbe_playlist_pace_wait_ns(list, now_ns);
    while (wait_ns > 0U && dsd_exitflag_load() != 1) {
        playlist_sleep_ns(wait_ns < DSD_MBE_PACE_SLEEP_NS ? wait_ns : DSD_MBE_PACE_SLEEP_NS);
        wait_ns = dsd_mbe_playlist_pace_wait_ns(list, playlist_now_ns());
    }
}

static void
playlist_publish(dsd_mbe_playlist* list, const dsd_opts* opts, const dsd_state* state, uint64_t now_ms) {
    list->published = 1U;
    list->published_ms = now_ms;
    dsd_telemetry_publish_both_and_redraw(opts, state);
}

/* The call the frame just played belongs to. */
static void
playlist_note_played_call(dsd_mbe_playlist* list, const dsd_state* state) {
    dsd_call_snapshot call;
    const int known = dsd_call_state_get(state, 0U, &call) > 0;
    list->played_epoch = known ? call.epoch : 0U;
    list->played_target = known ? call.ota_target_id : 0U;
    list->played_source = known ? call.ota_source_id : 0U;
}

/* Whether slot 0's open call is not the last one a frame of the file played for: a record after it, of which nothing
   plays, opened another or gave it other parties. What the played call's own record adds after its last frame, a party
   it had not named included, leaves it the same call. */
static int
playlist_names_unplayed_call(const dsd_mbe_playlist* list, const dsd_state* state) {
    dsd_call_snapshot call;
    if (dsd_call_state_get(state, 0U, &call) <= 0 || call.phase != DSD_CALL_PHASE_ACTIVE) {
        return 0;
    }
    return call.epoch != list->played_epoch || (list->played_target != 0U && call.ota_target_id != list->played_target)
           || (list->played_source != 0U && call.ota_source_id != list->played_source);
}

void
dsd_mbe_playlist_begin_file(dsd_mbe_playlist* list) {
    if (list != NULL) {
        list->published = 0U;
    }
}

void
dsd_mbe_playlist_frame_played(dsd_mbe_playlist* list, dsd_opts* opts, dsd_state* state) {
    if (list == NULL) {
        return;
    }
    /* The receive policy's verdict first, with a frontend or without: a command's handler publishes too, a frontend can
       attach in the pump, and a call the policy withholds is never published unjudged. */
    dsd_call_state_refresh_receive(opts, state, 0U);
    if (opts->playfiles == 1) {
        dsd_runtime_pump_controls(opts, state);
    }
    if (dsd_telemetry_is_active()) {
        playlist_note_played_call(list, state);
        const uint64_t now_ms = playlist_now_ns() / 1000000U;
        if (dsd_mbe_playlist_publish_due(list, now_ms)) {
            playlist_publish(list, opts, state, now_ms);
        }
    }
    playlist_pace(list, opts);
}

void
dsd_mbe_playlist_end_file(dsd_mbe_playlist* list, const dsd_opts* opts, dsd_state* state) {
    if (list == NULL || !dsd_telemetry_is_active()) {
        return;
    }
    dsd_call_state_refresh_receive(opts, state, 0U);
    if (playlist_names_unplayed_call(list, state)) {
        return;
    }
    playlist_publish(list, opts, state, playlist_now_ns() / 1000000U);
}
