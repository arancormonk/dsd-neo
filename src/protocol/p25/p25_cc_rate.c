// SPDX-License-Identifier: GPL-3.0-or-later
/* Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com> */

/*
 * P25 control-channel rate failure rows and the per-tune rate pick.
 *
 * A control channel tuned at the wrong symbol rate decodes nothing, and with the modulation locked (-mq) frame sync
 * never tries the other rate, so the stored type (dsd_state::p25_cc_is_tdma) alone could strand the receiver. Every
 * rate-bearing control-channel tune that times out without a decoded block marks its rate failed at its frequency, and
 * every control-channel tune picks its rate for its destination from the stored type and those marks. The rows live in
 * the P25 control-channel selection object (DSD_STATE_EXT_PROTO_P25_CC_SELECTION) and never write the stored type.
 */

#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/protocol/p25/p25_trunk_sm.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/trunk_cc_candidates.h>
#include <dsd-neo/runtime/trunk_tuning_hooks.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/state_fwd.h"
#include "p25_cc_selection.h"
#include "p25_trunk_sm_internal.h"

/* The fewest failing frequencies kept before the oldest row goes. A channel map longer than this keeps one row per
   row of the map and then some (p25_cc_rate_rows_cap()), so a circular walk always finds its own failures again. */
#define P25_CC_RATE_ROWS_MIN_CAP 4096U

/* How many failing frequencies are kept: never fewer than a whole walk can tune (every row of the channel map, every
   current-site candidate and the known control channel), so no failure is dropped before the walk revisits it. */
static size_t
p25_cc_rate_rows_cap(const dsd_state* state) {
    const size_t walk =
        (state->lcn_freq_count > 0 ? (size_t)state->lcn_freq_count : 0U) + (size_t)DSD_TRUNK_CC_CANDIDATES_MAX + 1U;
    return walk > P25_CC_RATE_ROWS_MIN_CAP ? walk : P25_CC_RATE_ROWS_MIN_CAP;
}

static void
p25_cc_selection_free(void* ptr) {
    p25_cc_selection* selection = (p25_cc_selection*)ptr;
    if (!selection) {
        return;
    }
    free(selection->rate_rows);
    free(selection);
}

p25_cc_selection*
p25_cc_selection_prepare(dsd_state* state) {
    p25_cc_selection* selection = dsd_state_ext_get(state, DSD_STATE_EXT_PROTO_P25_CC_SELECTION);
    if (!selection) {
        selection = calloc(1, sizeof(*selection));
        if (selection
            && dsd_state_ext_set(state, DSD_STATE_EXT_PROTO_P25_CC_SELECTION, selection, p25_cc_selection_free) != 0) {
            free(selection);
            return NULL;
        }
    }
    return selection;
}

/* Whether an explicit override of the control channel's demodulator or timing is in force: the -m3 lock's manual
   Phase 2 C4FM timing, the -m2 lock's pinned 6000 sym/s profile, or the runtime CQPSK override (DSD_NEO_CQPSK). */
static int
p25_cc_rate_override_in_force(const dsd_opts* opts) {
    if (opts && opts->mod_cli_lock && (opts->mod_p25p2_c4fm == 1 || opts->mod_p25p2_profile_lock == 1)) {
        return 1;
    }
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    return cfg && cfg->cqpsk_is_set;
}

/* ----------------------------------------------------------------------------
 * Control-channel rate failure rows and the per-tune rate pick
 * ---------------------------------------------------------------------------- */

static uint8_t
p25_cc_rate_phase_bit(int phase) {
    if (phase == DSD_P25_CC_PHASE_FDMA) {
        return 0x01U;
    }
    if (phase == DSD_P25_CC_PHASE_TDMA) {
        return 0x02U;
    }
    return 0U;
}

static const char*
p25_cc_rate_phase_name(int phase) {
    return phase == DSD_P25_CC_PHASE_TDMA ? "tdma" : (phase == DSD_P25_CC_PHASE_FDMA ? "fdma" : "none");
}

static p25_cc_rate_row*
p25_cc_rate_find(const p25_cc_selection* selection, long freq_hz) {
    if (!selection || !selection->rate_rows) {
        return NULL;
    }
    for (size_t i = 0; i < selection->rate_row_count; i++) {
        if (selection->rate_rows[i].freq_hz == freq_hz) {
            return &selection->rate_rows[i];
        }
    }
    return NULL;
}

static void
p25_cc_rate_remove(p25_cc_selection* selection, p25_cc_rate_row* row) {
    const size_t index = (size_t)(row - selection->rate_rows);
    const size_t after = selection->rate_row_count - index - 1U;
    if (after > 0U) {
        DSD_MEMMOVE(row, row + 1, after * sizeof(*row));
    }
    selection->rate_row_count--;
}

/* The row of @p freq_hz, added when missing: grown on demand, the oldest dropped once @p cap are held. NULL only when
   memory runs out, which then records nothing (a missed failure only delays the alternate rate). */
static p25_cc_rate_row*
p25_cc_rate_find_or_add(p25_cc_selection* selection, long freq_hz, size_t cap_rows) {
    p25_cc_rate_row* row = p25_cc_rate_find(selection, freq_hz);
    if (row) {
        return row;
    }
    /* Room for one more: the oldest rows past the cap go at once (a map shrunk from a long one may leave many), the
       retained newer rows moved down in one move. */
    if (selection->rate_row_count > 0U && selection->rate_row_count >= cap_rows) {
        const size_t keep = cap_rows > 0U ? cap_rows - 1U : 0U;
        const size_t excess = selection->rate_row_count - keep;
        if (keep > 0U) {
            DSD_MEMMOVE(selection->rate_rows, selection->rate_rows + excess, keep * sizeof(*selection->rate_rows));
        }
        selection->rate_row_count = keep;
    }
    if (selection->rate_row_count >= selection->rate_row_cap) {
        size_t cap = selection->rate_row_cap ? selection->rate_row_cap : 8U;
        while (cap <= selection->rate_row_count) {
            cap *= 2U;
        }
        p25_cc_rate_row* grown = realloc(selection->rate_rows, cap * sizeof(*grown));
        if (!grown) {
            return NULL;
        }
        selection->rate_rows = grown;
        selection->rate_row_cap = cap;
    }
    row = &selection->rate_rows[selection->rate_row_count++];
    row->freq_hz = freq_hz;
    row->failed = 0U;
    return row;
}

/* The row of @p freq_hz to change, or NULL when there is none. */
static p25_cc_rate_row*
p25_cc_rate_row_to_change(dsd_state* state, long freq_hz, p25_cc_selection** out_selection) {
    *out_selection = NULL;
    const p25_cc_selection* held = dsd_state_ext_get_const(state, DSD_STATE_EXT_PROTO_P25_CC_SELECTION);
    if (!p25_cc_rate_find(held, freq_hz)) {
        return NULL;
    }
    p25_cc_selection* selection = p25_cc_selection_prepare(state); /* the object held: nothing is allocated */
    *out_selection = selection;
    return selection ? p25_cc_rate_find(selection, freq_hz) : NULL;
}

int
p25_cc_rate_failed_phases(const dsd_state* state, long freq_hz) {
    if (!state || freq_hz <= 0) {
        return 0;
    }
    const p25_cc_selection* selection = dsd_state_ext_get_const(state, DSD_STATE_EXT_PROTO_P25_CC_SELECTION);
    const p25_cc_rate_row* row = p25_cc_rate_find(selection, freq_hz);
    return row ? (int)row->failed : 0;
}

uint64_t
p25_cc_rate_failure_generation(const dsd_state* state) {
    const p25_cc_selection* selection =
        state ? dsd_state_ext_get_const(state, DSD_STATE_EXT_PROTO_P25_CC_SELECTION) : NULL;
    return selection ? selection->rate_failure_generation : 0U;
}

size_t
p25_cc_rate_row_count(const dsd_state* state) {
    const p25_cc_selection* selection =
        state ? dsd_state_ext_get_const(state, DSD_STATE_EXT_PROTO_P25_CC_SELECTION) : NULL;
    return selection ? selection->rate_row_count : 0U;
}

void
p25_cc_rate_note_failure(const dsd_opts* opts, dsd_state* state, long freq_hz, int phase, const char* origin) {
    const uint8_t bit = p25_cc_rate_phase_bit(phase);
    if (!state || freq_hz <= 0 || bit == 0U) {
        return;
    }
    p25_cc_selection* selection = p25_cc_selection_prepare(state);
    p25_cc_rate_row* row = selection ? p25_cc_rate_find_or_add(selection, freq_hz, p25_cc_rate_rows_cap(state)) : NULL;
    if (!row) {
        return;
    }
    row->failed = (uint8_t)(row->failed | bit);
    selection->rate_failure_generation++;
    p25_sm_diag_event(opts, state, "cc_rate_fail", "freq=%ld phase=%s origin=%s failed=0x%X", freq_hz,
                      p25_cc_rate_phase_name(phase), origin ? origin : "unknown", (unsigned)row->failed);
}

void
p25_cc_rate_note_success(dsd_state* state, long freq_hz, int phase) {
    const uint8_t bit = p25_cc_rate_phase_bit(phase);
    if (!state || freq_hz <= 0 || bit == 0U) {
        return;
    }
    p25_cc_selection* selection = NULL;
    p25_cc_rate_row* row = p25_cc_rate_row_to_change(state, freq_hz, &selection);
    if (!row) {
        return;
    }
    row->failed = (uint8_t)(row->failed & (uint8_t)~bit);
    if (row->failed == 0U) {
        p25_cc_rate_remove(selection, row);
    }
}

/* The stored type's phase, kept to the phases the session decodes: -f1 is FDMA alone and -f2 TDMA alone, whatever the
   stored type says; a session with neither (another protocol's frame set) keeps the stored type. @p out_both is 1 when
   both phases are decoded, so the other rate may be tried. */
static int
p25_cc_rate_base(const dsd_opts* opts, const dsd_state* state, int* out_both) {
    int fdma_on = opts ? opts->frame_p25p1 == 1 : 1;
    int tdma_on = opts ? opts->frame_p25p2 == 1 : 1;
    if (!fdma_on && !tdma_on) {
        fdma_on = tdma_on = 1;
    }
    *out_both = fdma_on && tdma_on;
    if (state->p25_cc_is_tdma == 1) {
        return tdma_on ? DSD_P25_CC_PHASE_TDMA : DSD_P25_CC_PHASE_FDMA;
    }
    return fdma_on ? DSD_P25_CC_PHASE_FDMA : DSD_P25_CC_PHASE_TDMA;
}

int
p25_cc_rate_pick(const dsd_opts* opts, dsd_state* state, long freq_hz) {
    if (!state) {
        return DSD_P25_CC_PHASE_FDMA;
    }
    /* Fail closed under an explicit override of the demodulator or its timing (-m3's manual Phase 2 C4FM timing, the
       RTL CQPSK override DSD_NEO_CQPSK): no rate is named, so the tune, its timing and its demodulator take the stored
       type exactly as before, and nothing is bound or charged. There is no alternate-rate trial then. */
    if (p25_cc_rate_override_in_force(opts)) {
        return DSD_P25_CC_PHASE_NONE;
    }
    int both = 0;
    const int base = p25_cc_rate_base(opts, state, &both);
    if (!both || freq_hz <= 0) {
        return base;
    }
    p25_cc_selection* selection = NULL;
    p25_cc_rate_row* row = p25_cc_rate_row_to_change(state, freq_hz, &selection);
    if (!row || (row->failed & p25_cc_rate_phase_bit(base)) == 0U) {
        return base;
    }
    const int other = base == DSD_P25_CC_PHASE_TDMA ? DSD_P25_CC_PHASE_FDMA : DSD_P25_CC_PHASE_TDMA;
    if ((row->failed & p25_cc_rate_phase_bit(other)) != 0U) {
        /* Both rates failed here: the channel was down rather than at the wrong rate. Start over from the stored
           type, so the next failure alternates again. */
        p25_cc_rate_remove(selection, row);
        return base;
    }
    p25_sm_diag_event(opts, state, "cc_rate_pick", "freq=%ld phase=%s base=%s", freq_hz, p25_cc_rate_phase_name(other),
                      p25_cc_rate_phase_name(base));
    return other;
}
