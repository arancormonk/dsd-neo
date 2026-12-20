// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2025 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <dsd-neo/core/state.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/engine/protocol_dispatch.h>
#include <dsd-neo/protocol/dstar/dstar.h>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "protocol_dispatch_impl.h"

int
dsd_dispatch_matches_dstar(int synctype) {
    return DSD_SYNC_IS_DSTAR(synctype);
}

dsd_frame_verdict
dsd_dispatch_handle_dstar(dsd_opts* opts, dsd_state* state) {
    /* FDMA voice is slot 0. The shared vocoder, record and audio paths read
     * currentslot, which a DMR, P25 Phase 2 or X2-TDMA decode may have left at 1. */
    state->currentslot = 0;

    if (state->synctype == DSD_SYNC_DSTAR_VOICE_POS || state->synctype == DSD_SYNC_DSTAR_VOICE_NEG) {
        DSD_SNPRINTF(state->fsubtype, sizeof(state->fsubtype), " VOICE        ");
        /* 1992 symbols, the largest block any handler consumes, on the profile where D-STAR
         * is the only candidate. processDSTAR() reports whether this transmission has proved
         * itself: a CRC-16/X.25 on the RF header or the slow-data header rebroadcast, or a
         * second superframe behind its own sync word (exact, or within 3 bits at its expected
         * place). Until one of those lands the
         * symbols bought nothing, and the SPS hunt is told so (#421). */
        return processDSTAR(opts, state) != 0 ? DSD_FRAME_VERDICT_PRODUCTIVE : DSD_FRAME_VERDICT_UNPRODUCTIVE;
    }

    DSD_SNPRINTF(state->fsubtype, sizeof(state->fsubtype), " DATA         ");
    /* The header CRC-16/X.25 runs before the voice behind it is read. A header that fails condemns the read unless a
     * CRC in the superframe's own slow data (a header rebroadcast, a D-PRS record) proves it; the resynchronization
     * word alone never does. */
    return processDSTAR_HD(opts, state) != 0 ? DSD_FRAME_VERDICT_PRODUCTIVE : DSD_FRAME_VERDICT_UNPRODUCTIVE;
}
