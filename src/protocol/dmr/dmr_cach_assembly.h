// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* The short LC assembler's shared pieces (dmr_cach(), dsd_state::dmr_cach_counter): clearing it, and handing a burst's
   CACH to it only when the burst's own dispatch left the receiver where it was (the reader then calls dmr_cach()).
   Inline, so the fixtures that compile a burst reader or the colour-code gate without dmr_flco.c need nothing more. */
#ifndef DSD_NEO_PROTOCOL_DMR_CACH_ASSEMBLY_H
#define DSD_NEO_PROTOCOL_DMR_CACH_ASSEMBLY_H

#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_fwd.h>
#include <stdint.h>

/* Drops the fragments of the short LC being assembled: the next one starts only at a first fragment. */
static inline void
dmr_cach_assembler_reset(dsd_state* state) {
    state->dmr_cach_counter = 0;
    DSD_MEMSET(state->dmr_cach_fragment, 1, sizeof(state->dmr_cach_fragment));
}

/* Where the receiver stood when a burst's dispatch began: the carrier (carrier_seq) and the reception a trunking
   retune moves (rx_tune_seq). A stream timeline move (symbol_clock_epoch: a flush, a replay's wrap, a scan step) is the
   assembler's own to handle: it drops the first CACH handed to it after one (dmr_cach()). */
typedef struct {
    uint32_t carrier_seq;
    uint32_t tune_seq;
} dmr_cach_receiver;

static inline dmr_cach_receiver
dmr_cach_receiver_now(const dsd_state* state) {
    const dmr_cach_receiver now = {state->carrier_seq, state->rx_tune_seq};
    return now;
}

/* Whether a burst's CACH may go to dmr_cach() after the burst's dispatch, which began at @p before. The burst readers
   dispatch a burst (its CSBK, data or embedded LC) before its CACH; a dispatch that moved the receiver (a grant, a
   return to the control channel, a rest channel hop) or that an input interruption cut leaves a CACH of the carrier
   left, which neither completes nor starts a short LC: 0, and the fragments gathered before it are dropped. */
static inline int
dmr_cach_dispatch_kept_receiver(dsd_state* state, const dmr_cach_receiver* before) {
    const dmr_cach_receiver now = dmr_cach_receiver_now(state);
    if (now.carrier_seq != before->carrier_seq || now.tune_seq != before->tune_seq || state->input_interrupted != 0) {
        dmr_cach_assembler_reset(state);
        return 0;
    }
    return 1;
}

#endif
