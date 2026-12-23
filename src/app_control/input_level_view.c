// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <dsd-neo/app_control/input_level_view.h>
#include <dsd-neo/app_control/input_view.h>

#include <dsd-neo/core/input_level.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_fwd.h>
#include <math.h>
#include <stddef.h>
#include <stdint.h>

int
dsd_app_input_level_from_raw(const dsd_opts* opts, const dsd_input_level_snapshot* raw, uint64_t now_ms,
                             dsd_input_level_snapshot* out) {
    if (!out) {
        return -1;
    }
    DSD_MEMSET(out, 0, sizeof(*out));
    if (!raw || !dsd_app_input_is_radio(opts)) {
        return -1;
    }
    if (dsd_input_level_is_stale(raw, now_ms)) {
        return 0;
    }
    dsd_input_level_snapshot level = *raw;
    dsd_input_level_classify(&level, opts->input_warn_db);
    *out = level;
    return 1;
}

dsd_app_input_level_presence
dsd_app_input_level_present(const dsd_opts* opts, const dsd_state* state, const dsd_input_level_snapshot* raw,
                            uint64_t now_ms, dsd_input_level_snapshot* out) {
    if (!out) {
        return DSD_APP_INPUT_LEVEL_NONE;
    }
    DSD_MEMSET(out, 0, sizeof(*out));
    if (dsd_app_input_plays_files(opts)) {
        /* No input is read: a level the state still holds is an earlier session's. */
        return DSD_APP_INPUT_LEVEL_NONE;
    }
    if (dsd_app_input_is_radio(opts)) {
        return dsd_app_input_level_from_raw(opts, raw, now_ms, out) == 1 ? DSD_APP_INPUT_LEVEL_READING
                                                                         : DSD_APP_INPUT_LEVEL_NO_INPUT;
    }
    /* Any other input: the decoder's last measurement, as the terminal's row shows it, when it is this input's (options
       and state are published apart, so a switch can pair the new input's options with the old input's level). */
    if (opts && state && state->input_level.source != DSD_INPUT_LEVEL_SOURCE_UNKNOWN
        && state->input_level.sample_count != 0U && state->input_level.input_generation == opts->pcm_input_generation) {
        *out = state->input_level;
        return DSD_APP_INPUT_LEVEL_READING;
    }
    return DSD_APP_INPUT_LEVEL_NONE;
}

int
dsd_app_input_level_radio_warns(const dsd_input_level_snapshot* level) {
    return dsd_input_level_warns(level);
}

void
dsd_app_input_level_recent_reset(dsd_app_input_level_recent* recent) {
    if (recent) {
        DSD_MEMSET(recent, 0, sizeof(*recent));
    }
}

/* Readings closer than this are the same block's (dB and percent, far below any precision shown). */
static const double INPUT_LEVEL_SAME_EPSILON = 1e-9;

int
dsd_app_input_level_recent_is_new(const dsd_app_input_level_recent* recent, const dsd_input_level_snapshot* level) {
    if (!recent || !level) {
        return 0;
    }
    if (!recent->have_measurement || level->updated_ms > recent->last.updated_ms) {
        return 1;
    }
    if (level->updated_ms < recent->last.updated_ms) {
        return 0;
    }
    /* The same millisecond: new only when the measurement differs (one block read again gives the same values). The
       status is not compared: it is derived from the readings and the user's threshold, not measured. The digital AGC
       flag is: the same numbers under the other value are another block (issue #963). */
    const dsd_input_level_snapshot* last = &recent->last;
    return level->sample_count != last->sample_count || level->digital_agc != last->digital_agc
           || fabs(level->rms_dbfs - last->rms_dbfs) > INPUT_LEVEL_SAME_EPSILON
           || fabs(level->peak_dbfs - last->peak_dbfs) > INPUT_LEVEL_SAME_EPSILON
           || fabs(level->clip_pct - last->clip_pct) > INPUT_LEVEL_SAME_EPSILON;
}

static int
input_level_identity_same(const dsd_app_input_level_identity* a, const dsd_app_input_level_identity* b) {
    return a->run == b->run && a->stream_session == b->stream_session && a->radio == b->radio;
}

int
dsd_app_input_level_recent_observe(dsd_app_input_level_recent* recent, const dsd_app_input_level_identity* identity,
                                   dsd_app_input_level_presence presence, const dsd_input_level_snapshot* level) {
    if (!recent || !identity) {
        return -1;
    }
    if (!recent->have_identity || !input_level_identity_same(&recent->identity, identity)) {
        dsd_app_input_level_recent_reset(recent);
        recent->identity = *identity;
        recent->have_identity = 1U;
        return 1;
    }
    if (presence != DSD_APP_INPUT_LEVEL_READING || !level || level->sample_count == 0U) {
        return 0;
    }
    /* Each measurement once: the same block read again is not new. */
    if (!dsd_app_input_level_recent_is_new(recent, level)) {
        return 0;
    }
    recent->have_measurement = 1U;
    recent->last = *level;
    /* The warning is the receiver's: an audio input's reading is never held, whatever its status. Only a HOT or CLIP
       reading that warns is held: one the digital AGC set neither raises nor renews a warning (issue #963). */
    if (!identity->radio || !dsd_input_level_warns(level)) {
        return 0;
    }
    dsd_app_input_level_slot* slot = level->status == DSD_INPUT_LEVEL_CLIPPING ? &recent->clipping : &recent->hot;
    slot->level = *level;
    slot->held = 1U;
    return 0;
}

/* Real time since @p measured_ms at @p now_ms; a stamp after @p now_ms (a reader whose clock read came first) is 0. */
static uint64_t
input_level_age_ms(uint64_t measured_ms, uint64_t now_ms) {
    return now_ms > measured_ms ? now_ms - measured_ms : 0U;
}

static int
input_level_slot_recent(const dsd_app_input_level_slot* slot, uint64_t now_ms) {
    return slot->held && input_level_age_ms(slot->level.updated_ms, now_ms) <= DSD_APP_INPUT_LEVEL_RECENT_MS;
}

int
dsd_app_input_level_recent_get(const dsd_app_input_level_recent* recent, uint64_t now_ms,
                               dsd_app_input_level_warning* out) {
    if (!out) {
        return -1;
    }
    DSD_MEMSET(out, 0, sizeof(*out));
    if (!recent) {
        return -1;
    }
    const dsd_app_input_level_slot* slot = NULL;
    if (input_level_slot_recent(&recent->clipping, now_ms)) {
        slot = &recent->clipping;
    } else if (input_level_slot_recent(&recent->hot, now_ms)) {
        slot = &recent->hot;
    }
    if (!slot) {
        return 0;
    }
    out->level = slot->level;
    out->replay = slot->level.replay;
    out->current = input_level_age_ms(slot->level.updated_ms, now_ms) <= DSD_INPUT_LEVEL_STALE_MS ? 1U : 0U;
    out->expires_ms = slot->level.updated_ms + DSD_APP_INPUT_LEVEL_RECENT_MS;
    out->advice = dsd_input_level_advice(&out->level, out->replay);
    (void)dsd_input_level_format_advisory_for(&out->level, out->replay, out->advisory, sizeof out->advisory);
    return 1;
}
