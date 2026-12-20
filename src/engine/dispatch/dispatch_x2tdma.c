// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2025 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/events.h>
#include <dsd-neo/core/file_io.h>
#include <dsd-neo/core/frame.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/engine/protocol_dispatch.h>
#include <dsd-neo/protocol/x2tdma/x2tdma.h>
#include <stdint.h>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "protocol_dispatch_impl.h"

int
dsd_dispatch_matches_x2tdma(int synctype) {
    return DSD_SYNC_IS_X2TDMA(synctype);
}

/*
 * Always productive. Neither processX2TDMAvoice() nor processX2TDMAdata() reports a
 * decode verdict (#391); processX2TDMAdata() reports only whether it named a timeslot.
 */
dsd_frame_verdict
dsd_dispatch_handle_x2tdma(dsd_opts* opts, dsd_state* state) {
    state->nac = 0;
    if (opts->errorbars == 1) {
        printFrameInfo(opts, state);
    }

    if (state->synctype == DSD_SYNC_X2TDMA_VOICE_NEG || state->synctype == DSD_SYNC_X2TDMA_VOICE_POS) {
        DSD_SNPRINTF(state->fsubtype, sizeof(state->fsubtype), " VOICE        ");
        processX2TDMAvoice(opts, state);
        return DSD_FRAME_VERDICT_PRODUCTIVE;
    }

    dsd_mbe_out_close_protocol(opts, state, DSD_MBE_OUT_SLOT1, DSD_SYNC_X2TDMA_DATA_POS);
    state->err_str[0] = 0;
    /* A data burst ends the voice call on its timeslot, which only its CACH names: a burst whose read-back was not the
       stream's named none, and the slot left current from before is not its. */
    if (processX2TDMAdata(opts, state) == 0) {
        return DSD_FRAME_VERDICT_PRODUCTIVE;
    }
    const uint8_t slot = (uint8_t)(state->currentslot == 1 ? 1 : 0);
    dsd_call_snapshot call;
    if (dsd_call_state_get(state, slot, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE
        && DSD_SYNC_IS_X2TDMA(call.protocol) && dsd_call_state_end(state, slot, 0.0) > 0) {
        dsd_event_sync_slot(opts, state, slot);
    }
    return DSD_FRAME_VERDICT_PRODUCTIVE;
}
