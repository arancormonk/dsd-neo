// SPDX-License-Identifier: GPL-3.0-or-later
/* Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com> */

#ifndef DSD_NEO_SRC_PROTOCOL_P25_PHASE1_P25P1_SIDEXT_H_
#define DSD_NEO_SRC_PROTOCOL_P25_PHASE1_P25P1_SIDEXT_H_

#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/protocol/p25/p25.h>
#include <stdint.h>
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "p25p1_terminator_end.h"

/* Where the voice-user link control that requires a Source ID Extension and the extension answering it stand (issue
 * #1062): one LDU1 carries the request, the LDU2 after it, the next LDU1 the extension. Each unit's place is the symbol
 * clock its sync and NID were read at (dsd_p25p1_unit_place), so the next LDU2 stands one LDU on, the next LDU1 two, by
 * the symbol grid's slips at most (P25P1_TERMINATOR_SLIP_DIBITS). A lost LDU, a header or a terminator between them
 * moves a unit by far more. */

/* Whether @p place was read on the stream @p origin was, @p units LDUs after it. */
static inline int
p25p1_sidext_place_follows(const dsd_p25p1_unit_place* origin, const dsd_p25p1_unit_place* place, uint32_t units) {
    if (place->clock_epoch != origin->clock_epoch || place->carrier_seq != origin->carrier_seq
        || place->rx_gen != origin->rx_gen) {
        return 0;
    }
    const uint64_t want = origin->clock + ((uint64_t)units * (uint64_t)P25P1_LDU_DIBITS);
    return place->clock + P25P1_TERMINATOR_SLIP_DIBITS >= want && place->clock <= want + P25P1_TERMINATOR_SLIP_DIBITS;
}

/* Whether the stream a unit entered at @p entry was read on still holds now: no clock epoch, carrier or reception
 * change, and no input interruption, since its entry. */
static inline int
p25p1_sidext_stream_holds(const dsd_state* state, const dsd_p25p1_unit_place* entry) {
    const dsd_p25p1_unit_place now = dsd_state_p25p1_unit_place_now(state);
    return state->input_interrupted == 0 && now.clock_epoch == entry->clock_epoch
           && now.carrier_seq == entry->carrier_seq && now.rx_gen == entry->rx_gen;
}

/* An LDU2 entered at @p entry and read whole on its stream: the request waits on only when this is the LDU2 just after
 * the requesting LDU1. Any other LDU2 drops it. */
static inline void
p25p1_sidext_note_ldu2(dsd_state* state, const dsd_p25p1_unit_place* entry) {
    dsd_p25p1_sidext_request* req = &state->p25_p1_sidext;
    if (req->call_epoch == 0U) {
        return;
    }
    if (req->ldu2_seen != 0U || !p25p1_sidext_place_follows(&req->place, entry, 1U)
        || !p25p1_sidext_stream_holds(state, entry)) {
        dsd_state_p25p1_sidext_clear(state);
        return;
    }
    req->ldu2_seen = 1U;
}

/* Drops the low-speed data Soft ID alias being assembled (issue #1062): its characters may be another radio's. */
static inline void
p25p1_forget_soft_id_alias(dsd_state* state) {
    state->dmr_alias_format[0] = 0;
    state->dmr_alias_block_len[0] = 0;
    state->data_block_counter[0] = 0;
    DSD_MEMSET(state->dmr_alias_block_segment[0], 0, sizeof(state->dmr_alias_block_segment[0]));
}

/* Whether slot 0's open P25 Phase 1 call is on a transmission whose talker is in doubt
   (dsd_state::p25_p1_doubt_transmission): nothing is assembled from parts on it. */
static inline int
p25p1_open_call_in_doubt(const dsd_state* state) {
    dsd_call_snapshot call;
    return state->p25_p1_doubt_transmission != 0U && dsd_call_state_get(state, 0U, &call) > 0
           && call.phase == DSD_CALL_PHASE_ACTIVE && DSD_SYNC_IS_P25P1(call.protocol)
           && dsd_call_snapshot_transmission(&call) == state->p25_p1_doubt_transmission;
}

#endif
