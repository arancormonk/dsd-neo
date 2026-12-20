// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* Issue #1027: the symbol timing setters and the rescale, and the symbol rate the timing records. */

#include <dsd-neo/core/state.h>
#include <stdio.h>
#include <stdlib.h>

#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"

static int
expect_timing(const dsd_state* state, int sps, int center, int symbol_rate_hz, const char* what) {
    if (state->samplesPerSymbol != sps || state->symbolCenter != center
        || state->symbol_timing_symbol_rate_hz != symbol_rate_hz) {
        DSD_FPRINTF(stderr, "%s: got %d/%d at %d symbols/s, want %d/%d at %d symbols/s\n", what,
                    state->samplesPerSymbol, state->symbolCenter, state->symbol_timing_symbol_rate_hz, sps, center,
                    symbol_rate_hz);
        return 1;
    }
    return 0;
}

static void
seed_timing(dsd_state* state, int sps, int center, int symbol_rate_hz) {
    state->samplesPerSymbol = sps;
    state->symbolCenter = center;
    state->symbol_timing_symbol_rate_hz = symbol_rate_hz;
    state->symbol_timing_rate_hz = 48000;
    state->jitter = 3;
}

static int
test_timing_setter_stores_what_it_is_given(dsd_state* state) {
    int rc = 0;
    seed_timing(state, 20, 9, 2400);
    dsd_state_set_symbol_timing(state, 8, 3, 6000);
    rc |= expect_timing(state, 8, 3, 6000, "timing setter");
    if (state->symbol_timing_rate_hz != 48000 || state->jitter != 3) {
        DSD_FPRINTF(stderr, "timing setter touched the sample rate (%d) or the jitter (%d)\n",
                    state->symbol_timing_rate_hz, state->jitter);
        rc |= 1;
    }
    dsd_state_set_symbol_timing(state, 10, 4, 0);
    rc |= expect_timing(state, 10, 4, 0, "timing setter with an unknown symbol rate");
    return rc;
}

static int
test_span_setter_leaves_the_record(dsd_state* state) {
    int rc = 0;
    seed_timing(state, 10, 4, 4800);
    dsd_state_set_symbol_span(state, 1, 0);
    rc |= expect_timing(state, 1, 0, 4800, "span setter");
    dsd_state_set_symbol_span(state, 6, 2);
    rc |= expect_timing(state, 6, 2, 4800, "span setter, second span");
    return rc;
}

static int
test_center_setter_leaves_the_record(dsd_state* state) {
    seed_timing(state, 10, 4, 4800);
    dsd_state_set_symbol_center(state, 5);
    return expect_timing(state, 10, 5, 4800, "centre setter");
}

static int
test_rescale_keeps_the_record(dsd_state* state) {
    int rc = 0;

    /* (a) A recorded pair. */
    seed_timing(state, 10, 4, 4800);
    dsd_state_rescale_symbol_timing(state, 48000, 48000);
    rc |= expect_timing(state, 10, 4, 4800, "recorded pair, equal rate");
    seed_timing(state, 10, 4, 4800);
    dsd_state_rescale_symbol_timing(state, 48000, 24000);
    rc |= expect_timing(state, 5, 2, 4800, "recorded pair, changed rate");

    /* (b) A valid pair with no record. */
    seed_timing(state, 8, 3, 0);
    dsd_state_rescale_symbol_timing(state, 48000, 48000);
    rc |= expect_timing(state, 8, 3, 0, "unrecorded pair, equal rate");
    seed_timing(state, 8, 3, 0);
    dsd_state_rescale_symbol_timing(state, 48000, 96000);
    rc |= expect_timing(state, 16, 6, 0, "unrecorded pair, changed rate");

    /* (c) A 0/0 pair with no record: the rescale's fallback span. */
    seed_timing(state, 0, 0, 0);
    dsd_state_rescale_symbol_timing(state, 48000, 48000);
    rc |= expect_timing(state, 0, 0, 0, "0/0 pair, equal rate");
    seed_timing(state, 0, 0, 0);
    dsd_state_rescale_symbol_timing(state, 48000, 24000);
    rc |= expect_timing(state, 5, 1, 0, "0/0 pair, changed rate");
    return rc;
}

int
main(void) {
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    if (!state) {
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }
    int rc = 0;
    rc |= test_timing_setter_stores_what_it_is_given(state) << 1;
    rc |= test_span_setter_leaves_the_record(state) << 2;
    rc |= test_center_setter_leaves_the_record(state) << 3;
    rc |= test_rescale_keeps_the_record(state) << 4;
    free(state);
    return rc;
}
