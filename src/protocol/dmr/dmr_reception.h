// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* What the DMR voice readers (dmr_bs.c, dmr_ms.c) share about a reception that ends under them (issue #1176). */
#ifndef DSD_NEO_PROTOCOL_DMR_RECEPTION_H
#define DSD_NEO_PROTOCOL_DMR_RECEPTION_H

#include <dsd-neo/core/events.h>
#include <dsd-neo/core/file_io.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/protocol/dmr/dmr_trunk_sm.h>
#include <dsd-neo/runtime/rtl_stream_metrics_hooks.h>
#include <stdint.h>

/* Whether the engine settles what the reception read since @p carrier_seq leaves behind: at a carrier boundary
   (dsd_engine_carrier_boundary()), and at a gap in the radio stream, over which it keeps the carrier's codes on purpose.
   Both begin a new symbol epoch too. Any other input interruption (a command, a Signal search's yield) settles nothing. */
static inline int
dmr_reception_is_the_engines(const dsd_state* state, uint32_t carrier_seq) {
    return state->carrier_seq != carrier_seq
           || (state->input_interrupted != 0 && state->input_interrupt_reason == DSD_INTERRUPT_STREAM_GAP);
}

/* What a reader began its reception under: the carrier count, the stream's timeline (dsd_state::symbol_clock_epoch), the moves of
   an external rig (dsd_state::rig_move_seq), the trunk machine's follows (dmr_sm_follow_count()) and the frequency the RTL tuner is on, 0 where there is none or it does not say what
   is received (an I/Q replay, which starts over at the frequency it was on). */
typedef struct {
    uint32_t carrier_seq;
    uint32_t epoch;
    uint32_t rig_moves;
    uint32_t follows;
    uint32_t receiver_hz;
} dmr_reception;

/* The frequency applied, never the one last asked for (dsd_opts::rtlsdr_center_freq): a tune may not have landed, and one from
   the UDP control port is not in the options. */
static inline uint32_t
dmr_reception_receiver_hz(const dsd_opts* opts) {
    uint32_t hz = 0U;
    if (opts->audio_in_type != AUDIO_IN_RTL || dsd_opts_input_is_iq_replay(opts)
        || dsd_rtl_stream_metrics_hook_applied_center_freq(&hz) != 0) {
        return 0U;
    }
    return hz;
}

static inline dmr_reception
dmr_reception_now(const dsd_opts* opts, const dsd_state* state) {
    const dmr_reception now = {state->carrier_seq, state->symbol_clock_epoch, state->rig_move_seq,
                               dmr_sm_follow_count(), dmr_reception_receiver_hz(opts)};
    return now;
}

/* Whether the receiver is where it was at @p at, though the timeline broke: an RTL stream flushes its output for a grant on the
   carrier it is on and for a PPM correction too, and the carrier's calls go on over those. Any other input breaks it only by
   leaving the carrier or starting a replay over. Not told: a tune whose frequency was applied just before @p at, its flush still
   to come once the output drained (some 50 ms). */
static inline int
dmr_reception_receiver_stayed(const dsd_opts* opts, const dsd_state* state, const dmr_reception* at) {
    return at->receiver_hz != 0U && state->rig_move_seq == at->rig_moves
           && dmr_reception_receiver_hz(opts) == at->receiver_hz;
}

/* The calls of the reception begun at @p at are over (dmr_sm_note_reception_end()), and nothing they left open takes the next one's
   voice, whichever reader finds it: the voice of the lane both slots share is held as the slots' own is, and the MBE captures and
   the audio no call owns are closed. With no break in the timeline since @p at, TACTs alone say that another system took the
   frequency over: a follow still in flight says nothing of its calls, and with no colour code proven the TACTs may be a false
   sync's, which end no call of another protocol. */
static inline void
dmr_reception_end_calls(dsd_opts* opts, dsd_state* state, const dmr_reception* at) {
    const int broken = state->symbol_clock_epoch != at->epoch;
    dmr_sm_note_reception_end(opts, state, broken && dmr_sm_follow_count() != at->follows,
                              broken || state->dmr_confidence_locked != 0U);
    state->dmr_lane_voice_held = 1U;
    dsd_mbe_out_close_protocol(opts, state, DSD_MBE_OUT_BOTH, DSD_SYNC_DMR_BS_DATA_POS);
    dsd_event_flush_orphan_recordings(opts, state);
}

#endif
