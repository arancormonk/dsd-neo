// SPDX-License-Identifier: ISC
/*
 * Copyright (C) 2025 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/dibit.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/protocol/p25/p25.h>
#include <dsd-neo/protocol/p25/p25_crypto.h>
#include <dsd-neo/protocol/p25/p25_status_symbol.h>
#include <dsd-neo/protocol/p25/p25_trunk_sm.h>
#include <dsd-neo/protocol/p25/p25p1_hdu.h>
#include <dsd-neo/runtime/colors.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <stdint.h>
#include <stdio.h>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "p25p1_current_call.h"
#include "p25p1_terminator_end.h"

void
processTDU(dsd_opts* opts, dsd_state* state) {
    state->p25_p1_duid_tdu++;

    // Start status-symbol collection unless the dispatcher already did so for this data unit.
    p25_status_accum_ensure_started(state);

    //push current slot to 0, just in case swapping p2 to p1
    //or stale slot value from p2 and then decoding a pdu
    state->currentslot = 0;
    /* Where this TDU stands, its sync and NID behind it, on the stream they were read on, and the call open before its
       end: a TDULC that follows it back to back is the same end's (p25p1_terminator_note_end_at()). */
    const p25p1_terminator_place place = p25p1_terminator_place_now(state);
    dsd_call_snapshot open_call;
    const uint64_t open_epoch = p25p1_current_call(state, &open_call) ? open_call.epoch : 0U;

    int status_count;

    // we skip the status dibits that occur every 36 symbols
    // the first IMBE frame starts 14 symbols before next status
    // so we start counter at 36-14-1 = 21
    status_count = 21;

    // Next 14 dibits should be zeros
    read_zeros(opts, state, 28, &status_count);

    // Next we should find an status dibit
    if (status_count != 35) {
        /* One diagnostic with its colour, so a line left open gets its newline before the colour. */
        DSD_DIAG_FPRINTF(stderr, "%s*** SYNC ERROR\n", KRED);
        DSD_FPRINTF(stderr, "%s", KNRM);
    }

    // trailing status symbol
    {
        dsd_dibit_soft_t status_soft;
        int ss = getDibitSoft(opts, state, &status_soft);
        p25_status_accum_add(state, ss);
    }

    //reset some strings -- since its a tdu, blank out any call strings, only want during actual call

    // Mark the Phase 1 transmission boundary and reset encryption indicators
    // so the next LDU on this retained carrier starts muted.
    state->p25_p1_last_tdu_m = dsd_decode_now_mono_s();
    // Reset encryption indicators at TDU boundary so the next LDU starts muted
    // until we positively identify clear payload (prevents brief encrypted bursts).
    state->payload_miP = 0;
    state->payload_algid = 0; // unknown → treated as encrypted by IMBE path
    state->payload_keyid = 0;

    // Classify accumulated status symbols and set advisory AFC gate flag.
    p25_status_accum_classify(state);

    // SM event: TDU (P1 terminator)
    p25_sm_emit_tdu(opts, state);
    (void)p25p1_terminator_note_end_at(state, open_epoch, &place, P25P1_TDU_DIBITS);
    p25_crypto_reset_slot(state, 0);

    // Clear call flags for single-carrier channel
    state->dmr_so = 0;
}
