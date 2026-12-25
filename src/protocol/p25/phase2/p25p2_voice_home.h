// SPDX-License-Identifier: GPL-3.0-or-later
/* Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com> */

#ifndef DSD_NEO_SRC_PROTOCOL_P25_PHASE2_P25P2_VOICE_HOME_H_
#define DSD_NEO_SRC_PROTOCOL_P25_PHASE2_P25P2_VOICE_HOME_H_

#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/events.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/p25_live_position.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/core/synctype_ids.h>
#include <stddef.h>
#include <stdint.h>

/* Another radio now talks on slot @p slot's open P25 call: the alias the earlier radio's call showed is not this
 * radio's, so the call's row and the live display drop it. */
static inline void
p25p2_drop_voice_alias(const dsd_opts* opts, dsd_state* state, int slot) {
    state->generic_talker_alias[slot][0] = '\0';
    dsd_p25_l3h_alias_forget_talker(state, (uint8_t)slot);
    dsd_call_snapshot call;
    if (dsd_call_state_get(state, (uint8_t)slot, &call) > 0) {
        (void)dsd_event_withdraw_alias(opts, state, (uint8_t)slot, DSD_SYNC_P25P2_POS, call.epoch);
    }
}

/* Whether a slot's live position is still the talker's after a checked voice user named the home its call @p call now
 * holds (@p before: the call just before it; @p replaced: it held another home). It is when the home is named with the
 * working address the call names, the one the position was sent under, unless that address had another home: the same
 * number, another radio. A home named with no address, or with another, is not shown to be that radio's. */
static inline int
p25p2_home_keeps_live_position(const dsd_call_snapshot* before, const dsd_call_snapshot* call, int replaced) {
    const uint64_t address = call->ota_source_id;
    if (address == 0U || (uint64_t)call->source_home.source != address) {
        return 0;
    }
    return !replaced || (uint64_t)before->source_home.source != address;
}

/* Records a checked voice user's identity on slot @p slot's open P25 call (display and alias matching only): an
 * extended voice user's home identity @p home (dsd_call_state_note_source_home(); @p home->source is the working
 * address it carried, 0 for none), or, with @p home NULL or naming no radio, the working address @p source alone
 * (dsd_call_state_note_source_address()). When the home it records replaces another radio's on the same call (two
 * roaming radios with no working address and no end decoded between them), or the working address it names is not the
 * one the call's home was named with (a radio named by its home alone, then another by its working address), the alias
 * the earlier radio's call showed goes (p25p2_drop_voice_alias()). A home that is not shown to be the radio's the live
 * position came from takes the position away too (p25p2_home_keeps_live_position()); a working address needs no such
 * step, since the position shows only beside its own (dsd_live_position_text()). */
static inline void
p25p2_note_voice_home(const dsd_opts* opts, dsd_state* state, int slot, uint32_t source,
                      const dsd_call_source_home* home) {
    if (!state || slot < 0 || slot > 1) {
        return;
    }
    int replaced = 0;
    if (home != NULL && home->valid != 0U) {
        dsd_call_snapshot before;
        dsd_call_snapshot call;
        if (dsd_call_state_get(state, (uint8_t)slot, &before) <= 0
            || dsd_call_state_note_source_home(state, (uint8_t)slot, DSD_SYNC_P25P2_POS, home, &replaced) <= 0) {
            return;
        }
        if (dsd_call_state_get(state, (uint8_t)slot, &call) <= 0
            || !p25p2_home_keeps_live_position(&before, &call, replaced)) {
            dsd_p25_live_position_clear(&state->p25_live_position[slot]);
        }
    } else if (source == 0U
               || dsd_call_state_note_source_address(state, (uint8_t)slot, DSD_SYNC_P25P2_POS, source, &replaced)
                      <= 0) {
        return;
    }
    if (replaced) {
        p25p2_drop_voice_alias(opts, state, slot);
    }
}

#endif
