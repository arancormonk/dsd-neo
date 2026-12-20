// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/runtime/frame_sync_hooks.h>
#include <dsd-neo/runtime/signal_search_hooks.h>
#include <dsd-neo/runtime/trunk_scan_hooks.h>
#include <stddef.h>
#include "dstar_confirm.h"
#include "dstar_sd_state.h"

#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <stdint.h>

#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/state_fwd.h"

void
dstar_confirm_reset(dsd_state* state) {
    if (!state) {
        return;
    }
    state->dstar_confirmed = 0;
    state->dstar_confirm_weak_streak = 0;
    state->dstar_confirm_frame_evidence = 0;
    /* Nor does a missed resynchronization word of it count against the next (issue #1124). */
    state->dstar_resync_missed = 0;
    state->dstar_tx_weak_words = 0;
    /* What slow data was assembling belongs to the transmission being forgotten. */
    dstar_tx_begin(state);
}

void
dstar_tx_begin(dsd_state* state) {
    if (!state) {
        return;
    }
    state->dstar_tx_seq++;
    state->dstar_tx_call_epoch = 0U;
    DSD_MEMSET(&state->dstar_tx_call_origin, 0, sizeof(state->dstar_tx_call_origin));
    /* The weak streak may run on across the boundary (issue #890); the words it held are not this transmission's
       (dstar_confirm_holds_for_tx()). */
    state->dstar_tx_weak_words = 0;
    dstar_sd_state_clear(state);
}

void
dstar_tx_unname(dsd_state* state) {
    if (!state) {
        return;
    }
    state->dstar_tx_call_epoch = 0U;
    DSD_MEMSET(&state->dstar_tx_call_origin, 0, sizeof(state->dstar_tx_call_origin));
    /* What was assembled under the naming resets at its next use (its binding names a call no longer named); what was
       assembled under none (anonymous) is no part of it and goes on. */
}

void
dstar_confirm_begin_frame(dsd_state* state) {
    if (!state) {
        return;
    }
    state->dstar_confirm_frame_evidence = 0;
}

void
dstar_confirm_note_evidence(const dsd_opts* opts, dsd_state* state, dstar_evidence evidence) {
    if (!state) {
        return;
    }
    if (evidence == DSTAR_EVIDENCE_STRONG) {
        state->dstar_confirm_frame_evidence = (uint8_t)DSTAR_EVIDENCE_STRONG;
        state->dstar_confirm_weak_streak = 0;
        state->dstar_tx_weak_words = 0;
        state->dstar_confirmed = 1;
        state->dstar_confirmed_tx_seq = state->dstar_tx_seq;
        dsd_signal_search_note_evidence(state, "D-STAR", 0, 0, NULL);
        dsd_signal_search_note_call(state, 0U);
        dsd_frame_sync_hook_content_evidence(opts, state, DSD_CONTENT_EVIDENCE_PROVEN, 0U);
        return;
    }
    if (evidence != DSTAR_EVIDENCE_WEAK || state->dstar_confirm_frame_evidence != 0) {
        /* One superframe is one frame's worth of evidence however often it is reported. */
        return;
    }
    state->dstar_confirm_frame_evidence = (uint8_t)DSTAR_EVIDENCE_WEAK;
    if (state->dstar_confirm_weak_streak < 0xFFU) {
        state->dstar_confirm_weak_streak++;
    }
    if (state->dstar_tx_weak_words < 0xFFU) {
        state->dstar_tx_weak_words++;
    }
    if (state->dstar_confirm_weak_streak >= DSTAR_CONFIRM_WEAK_OBSERVES) {
        state->dstar_confirmed = 1;
        /* The transmission's own once that many of the streak's words are its own. */
        if (state->dstar_tx_weak_words >= DSTAR_CONFIRM_WEAK_OBSERVES) {
            state->dstar_confirmed_tx_seq = state->dstar_tx_seq;
        }
        /* A Signal search still names the detection D-STAR from the streak: identifying a protocol on a frequency is
           not a scan hold, and the search's own evidence rules decide what it keeps. */
        dsd_signal_search_note_evidence(state, "D-STAR", 0, 0, NULL);
        dsd_signal_search_note_call(state, 0U);
        /* Two resync words confirm the audio (each exact, or within the hunt's tolerance at its expected place), but
           no CRC checked any content (issue #890): to a scan this is a verdict still open, never content or
           activity. */
        dsd_frame_sync_hook_content_evidence(opts, state, DSD_CONTENT_EVIDENCE_SYNC_ONLY,
                                             DSTAR_CONFIRM_PARTIAL_HOLD_MS);
    }
}

void
dstar_confirm_end_frame(const dsd_opts* opts, dsd_state* state) {
    if (!state) {
        return;
    }
    if (state->dstar_confirm_frame_evidence == 0) {
        state->dstar_confirm_weak_streak = 0;
        state->dstar_tx_weak_words = 0;
        return;
    }
    /* Only the superframe's own sync behind it, its streak still short: the quiet check waits for the next one. */
    if (state->dstar_confirm_frame_evidence == (uint8_t)DSTAR_EVIDENCE_WEAK
        && state->dstar_confirm_weak_streak < DSTAR_CONFIRM_WEAK_OBSERVES) {
        dsd_frame_sync_hook_content_evidence(opts, state, DSD_CONTENT_EVIDENCE_PARTIAL, DSTAR_CONFIRM_PARTIAL_HOLD_MS);
    }
}

int
dstar_confirm_is_confirmed(const dsd_state* state) {
    return state && state->dstar_confirmed != 0;
}

int
dstar_confirm_holds_for_tx(const dsd_state* state) {
    return dstar_confirm_is_confirmed(state) && state->dstar_confirmed_tx_seq == state->dstar_tx_seq;
}

void
dstar_report_scan_activity(const dsd_opts* opts, const dsd_state* state, int data_known, int data) {
    if (!state) {
        return;
    }
    dsd_trunk_scan_activity_identity identity;
    DSD_MEMSET(&identity, 0, sizeof(identity));
    identity.known = DSD_SCAN_ACTIVITY_KNOWN_ENCRYPTED;
    if (data_known) {
        identity.known |= DSD_SCAN_ACTIVITY_KNOWN_DATA;
        identity.data_call = (uint8_t)(data != 0);
    }
    const int protocol = DSD_SYNC_IS_DSTAR(state->synctype) ? state->synctype : DSD_SYNC_DSTAR_VOICE_POS;
    dsd_trunk_scan_hook_digital_conventional_activity(opts, state, protocol, -1, &identity);
}
