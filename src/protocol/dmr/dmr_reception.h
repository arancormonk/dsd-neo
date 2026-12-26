// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* What the DMR voice readers (dmr_bs.c, dmr_ms.c) share about a reception that ends under them (issue #1176). */
#ifndef DSD_NEO_PROTOCOL_DMR_RECEPTION_H
#define DSD_NEO_PROTOCOL_DMR_RECEPTION_H

#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_fwd.h>
#include <stdint.h>

/* Whether the engine settles what the reception read since @p carrier_seq leaves behind: at a carrier boundary
   (dsd_engine_carrier_boundary()), and at a gap in the radio stream, over which it keeps the carrier's codes on purpose.
   Both begin a new symbol epoch too. Any other input interruption (a command, a Signal search's yield) settles nothing. */
static inline int
dmr_reception_is_the_engines(const dsd_state* state, uint32_t carrier_seq) {
    return state->carrier_seq != carrier_seq
           || (state->input_interrupted != 0 && state->input_interrupt_reason == DSD_INTERRUPT_STREAM_GAP);
}

#endif
