// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2025 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <dsd-neo/core/state.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/engine/protocol_dispatch.h>
#include <dsd-neo/protocol/ysf/ysf.h>

#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/state_fwd.h"
#include "protocol_dispatch_impl.h"

int
dsd_dispatch_matches_ysf(int synctype) {
    return DSD_SYNC_IS_YSF(synctype);
}

dsd_frame_verdict
dsd_dispatch_handle_ysf(dsd_opts* opts, dsd_state* state) {
    /* FDMA voice is slot 0. The shared vocoder, record and audio paths read
     * currentslot, which a DMR, P25 Phase 2 or X2-TDMA decode may have left at 1. */
    state->currentslot = 0;
    /* processYSF() answers for the frame: productive when its FICH decoded -- Golay corrected
     * and the CRC-16 over the corrected bits held -- or when the FICH failed and the payload
     * was laid out on dt/fi a confirmed frame directly before it supplied, from which
     * ysf_handle_vd_type2() still synthesizes and plays voice. A failure that lays nothing
     * out (before the transmission confirmed, or off its frame chain: issue #1056) validated
     * nothing. */
    return processYSF(opts, state) != 0 ? DSD_FRAME_VERDICT_PRODUCTIVE : DSD_FRAME_VERDICT_UNPRODUCTIVE;
}
