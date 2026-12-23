// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* The slot of a repeater's burst by the bursts just before it. A burst names its slot in its CACH's TACT, whose
   Hamming(7,4) is a perfect code: two bit errors decode into a wrong codeword without a word, and in 9 of the 21 such
   patterns the slot bit is wrong. The two channels' bursts alternate every 144 symbols (TS 102 361-1 clause 4.2 and table
   9.24), so an unbroken run of bursts that alternated says whose the next one is. The hunt's data bursts, which are the
   idles and headers before a call, make the run (dmr_data_sync()); the voice bootstrap reads it (dmrBSBootstrap()).
   Both stand 90 dibits into their burst when they take its position. */
#ifndef DSD_NEO_PROTOCOL_DMR_SLOT_RUN_H
#define DSD_NEO_PROTOCOL_DMR_SLOT_RUN_H

#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/state.h>
#include <stdint.h>

#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/state_fwd.h"

/* One burst of the two-slot line, and the grid's slips either way, as a slot's next burst allows (dmr_block.c). */
#define DMR_SLOT_RUN_BURST_SYMBOLS 144U
#define DMR_SLOT_RUN_TOLERANCE     12U
/* The bursts a run needs before it speaks. */
#define DMR_SLOT_RUN_MIN           2U

/* Where a burst stands and what it was received under, taken before any of its live half is read. */
typedef struct {
    uint64_t clock;
    uint32_t epoch;
    uint32_t carrier;
    uint32_t tune;
    uint8_t inverted;
} dmr_slot_run_place;

static inline dmr_slot_run_place
dmr_slot_run_here(const dsd_opts* opts, const dsd_state* state) {
    const dmr_slot_run_place here = {state->symbol_clock, state->symbol_clock_epoch, state->carrier_seq,
                                     state->rx_tune_seq, (uint8_t)(opts->inverted_dmr != 0)};
    return here;
}

/* Whether the TACT decoded to @p tact needed a correction from the CACH bits @p cach it was read as (its first seven). Two
   bit errors always look like one and are "corrected" into a wrong codeword; a codeword read whole is believed. */
static inline int
dmr_tact_was_corrected(const uint8_t* tact, const uint8_t* cach) {
    for (int i = 0; i < 7; i++) {
        if (tact[i] != cach[i]) {
            return 1;
        }
    }
    return 0;
}

static inline void
dmr_slot_run_clear(dsd_state* state) {
    state->dmr_slot_run_len = 0U;
}

/* 1 when the burst at @p at is the very next one after the run's last, of the same reception and polarity. */
static inline int
dmr_slot_run_reaches(const dsd_state* state, const dmr_slot_run_place* at) {
    if (state->dmr_slot_run_len == 0U || state->dmr_slot_run_epoch != at->epoch
        || state->dmr_slot_run_carrier != at->carrier || state->dmr_slot_run_tune != at->tune
        || state->dmr_slot_run_inverted != at->inverted || at->clock < state->dmr_slot_run_clock) {
        return 0;
    }
    const uint64_t since = at->clock - state->dmr_slot_run_clock;
    return since >= (uint64_t)(DMR_SLOT_RUN_BURST_SYMBOLS - DMR_SLOT_RUN_TOLERANCE)
           && since <= (uint64_t)(DMR_SLOT_RUN_BURST_SYMBOLS + DMR_SLOT_RUN_TOLERANCE);
}

/* A whole burst the colour-code gate took, on the slot its TACT names: it goes on the run when it is the next burst, on
   the other slot and under the same colour code, and begins a new one otherwise. */
static inline void
dmr_slot_run_note(dsd_state* state, const dmr_slot_run_place* at, uint8_t slot, uint8_t color_code) {
    const int joins = dmr_slot_run_reaches(state, at) && slot != state->dmr_slot_run_slot
                      && color_code == state->dmr_slot_run_color_code;
    if (!joins) {
        state->dmr_slot_run_len = 1U;
    } else if (state->dmr_slot_run_len < UINT8_MAX) {
        state->dmr_slot_run_len++;
    }
    state->dmr_slot_run_slot = slot;
    state->dmr_slot_run_color_code = color_code;
    state->dmr_slot_run_clock = at->clock;
    state->dmr_slot_run_epoch = at->epoch;
    state->dmr_slot_run_carrier = at->carrier;
    state->dmr_slot_run_tune = at->tune;
    state->dmr_slot_run_inverted = at->inverted;
}

/* The slot of the burst at @p at by the run before it, or @p tact_slot without one. */
static inline uint8_t
dmr_slot_run_next(const dsd_state* state, const dmr_slot_run_place* at, uint8_t tact_slot) {
    if (state->dmr_slot_run_len < DMR_SLOT_RUN_MIN || !dmr_slot_run_reaches(state, at)) {
        return tact_slot;
    }
    return (uint8_t)((state->dmr_slot_run_slot ^ 1U) & 1U);
}

#endif
