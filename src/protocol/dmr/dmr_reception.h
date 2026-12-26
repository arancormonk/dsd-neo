// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* What the DMR voice readers (dmr_bs.c, dmr_ms.c) share about a reception that ends under them (issue #1176). */
#ifndef DSD_NEO_PROTOCOL_DMR_RECEPTION_H
#define DSD_NEO_PROTOCOL_DMR_RECEPTION_H

#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/opts_fwd.h>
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

/* What a reader began its reception under: the carrier count, the stream's timeline (dsd_state::symbol_clock_epoch) and the
   RTL tuner's frequency, 0 on any other input. */
typedef struct {
    uint32_t carrier_seq;
    uint32_t epoch;
    uint32_t receiver_hz;
} dmr_reception;

static inline uint32_t
dmr_reception_receiver_hz(const dsd_opts* opts) {
    return opts->audio_in_type == AUDIO_IN_RTL && !dsd_opts_input_is_iq_replay(opts) ? opts->rtlsdr_center_freq : 0U;
}

static inline dmr_reception
dmr_reception_now(const dsd_opts* opts, const dsd_state* state) {
    const dmr_reception now = {state->carrier_seq, state->symbol_clock_epoch, dmr_reception_receiver_hz(opts)};
    return now;
}

/* Whether the receiver is where it was at @p at, though the timeline broke: an RTL stream flushes its output for a grant on the
   carrier it is on and for a PPM correction too, and the carrier's calls go on over those. Any other input breaks it only by
   leaving the carrier or starting a replay over, and a replay starts over at the frequency it was on. */
static inline int
dmr_reception_receiver_stayed(const dsd_opts* opts, const dmr_reception* at) {
    return at->receiver_hz != 0U && dmr_reception_receiver_hz(opts) == at->receiver_hz;
}

#endif
