// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * The symbol grid's sync anchor (src/dsp/symbol_anchor.c, issue #729): where a known sync word sits against the grid
 * that decided it, and the move the grid takes from that.
 */

#include <assert.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/sync_patterns.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/dsp/sps_filters.h>
#include <dsd-neo/dsp/symbol_anchor.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "symbol_anchor_internal.h"

#define TEST_PI   3.14159265358979323846
#define SPS       10
#define SYNC_LEN  24
#define N_SYMBOLS 40
#define MAX_SPS   15 /* the widest span a generated sync word below runs at (72 kHz's 4800 sym/s) */

static const char* k_sync = "131111333113313313113313"; /* DMR BS voice sync */

/* Marks a state as the radio's stream (dsd_state::rtl_ctx), whose symbol rate times the move cap; never read through.
   The state's profile is the 4800 sym/s one it is calloc'd with. */
static int g_fake_rtl;
#define FAKE_RTL_CTX ((struct RtlSdrContext*)&g_fake_rtl)

static double
rc_pulse(double t) {
    const double a = 0.2;
    if (fabs(t) < 1e-9) {
        return 1.0;
    }
    const double s = sin(TEST_PI * t) / (TEST_PI * t);
    const double den = 1.0 - (2.0 * a * t) * (2.0 * a * t);
    if (fabs(den) < 1e-9) {
        return (TEST_PI / 4.0) * s;
    }
    return s * cos(TEST_PI * a * t) / den;
}

static double
level_for(char c) {
    switch (c) {
        case '0': return 1.0;
        case '1': return 3.0;
        case '2': return -1.0;
        default: return -3.0;
    }
}

static uint64_t g_rng = 0x9E3779B97F4A7C15ULL;

static double
noise(void) {
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 7;
    g_rng ^= g_rng << 17;
    return ((double)(g_rng >> 11) / 9007199254740992.0) - 0.5;
}

/* N_SYMBOLS symbols of raised-cosine 4FSK at @p sps samples a symbol whose true centres sit @p offset samples after
   k * sps + sps / 2 (exactly the index centres[k] at an even span, half a sample before it at an odd one), @p word
   (@p len symbols) starting at symbol 8, random symbols elsewhere. */
static void
make_word_signal_at(int sps, const char* word, int len, double offset, double polarity, double noise_amp,
                    float* samples, int* centres, char* dibits) {
    assert(sps >= 2 && sps <= MAX_SPS);
    for (int k = 0; k < N_SYMBOLS; k++) {
        dibits[k] = (k >= 8 && k < 8 + len) ? word[k - 8] : (char)('0' + (int)((noise() + 0.5) * 3.999));
    }
    for (int n = 0; n < N_SYMBOLS * sps; n++) {
        double v = 0.0;
        for (int k = 0; k < N_SYMBOLS; k++) {
            const double centre = (double)(k * sps) + (0.5 * (double)sps) + offset;
            v += level_for(dibits[k]) * rc_pulse(((double)n - centre) / sps);
        }
        samples[n] = (float)(polarity * v + noise_amp * noise());
    }
    for (int k = 0; k < N_SYMBOLS; k++) {
        centres[k] = k * sps + sps / 2;
    }
}

static void
make_word_signal(const char* word, int len, double offset, double polarity, double noise_amp, float* samples,
                 int* centres, char* dibits) {
    make_word_signal_at(SPS, word, len, offset, polarity, noise_amp, samples, centres, dibits);
}

/* The DMR BS voice sync at symbol 8. */
static void
make_signal(double offset, double polarity, double noise_amp, float* samples, int* centres, char* dibits) {
    make_word_signal(k_sync, SYNC_LEN, offset, polarity, noise_amp, samples, centres, dibits);
}

static void
test_measures_whole_and_fractional_offsets(void) {
    static float samples[N_SYMBOLS * SPS];
    int centres[N_SYMBOLS];
    char dibits[N_SYMBOLS];
    const double offsets[] = {-3.0, -2.0, -1.0, -0.4, 0.0, 0.4, 1.0, 2.0, 3.0, 1.5};
    for (size_t c = 0; c < sizeof(offsets) / sizeof(offsets[0]); c++) {
        make_signal(offsets[c], 1.0, 0.0, samples, centres, dibits);
        double measured = 99.0;
        assert(dsd_symbol_anchor_measure_offset(samples, N_SYMBOLS * SPS, &centres[8], &dibits[8], SYNC_LEN, SPS,
                                                &measured)
               == 1);
        assert(fabs(measured - offsets[c]) < 0.5);
    }
}

static void
test_inverted_signal_measures_the_same(void) {
    static float samples[N_SYMBOLS * SPS];
    int centres[N_SYMBOLS];
    char dibits[N_SYMBOLS];
    make_signal(2.0, -1.0, 0.0, samples, centres, dibits);
    double measured = 0.0;
    assert(dsd_symbol_anchor_measure_offset(samples, N_SYMBOLS * SPS, &centres[8], &dibits[8], SYNC_LEN, SPS, &measured)
           == 1);
    assert(fabs(measured - 2.0) < 0.5);
}

static void
test_noise_does_not_move_a_centred_grid(void) {
    static float samples[N_SYMBOLS * SPS];
    int centres[N_SYMBOLS];
    char dibits[N_SYMBOLS];
    for (int trial = 0; trial < 20; trial++) {
        make_signal(0.0, 1.0, 1.0, samples, centres, dibits); /* noise up to +/-0.5, against +/-3 symbols */
        double measured = 99.0;
        assert(dsd_symbol_anchor_measure_offset(samples, N_SYMBOLS * SPS, &centres[8], &dibits[8], SYNC_LEN, SPS,
                                                &measured)
               == 1);
        assert(fabs(measured) <= 0.5);
    }
}

static void
test_declines(void) {
    static float samples[N_SYMBOLS * SPS];
    int centres[N_SYMBOLS];
    char dibits[N_SYMBOLS];
    make_signal(0.0, 1.0, 0.0, samples, centres, dibits);
    double measured = 0.0;
    /* one sample per symbol: no sub-symbol structure */
    assert(dsd_symbol_anchor_measure_offset(samples, N_SYMBOLS * SPS, &centres[8], &dibits[8], SYNC_LEN, 1, &measured)
           == 0);
    /* centres too near the end for the shifts to read */
    assert(dsd_symbol_anchor_measure_offset(samples, centres[8 + SYNC_LEN - 1] + 2, &centres[8], &dibits[8], SYNC_LEN,
                                            SPS, &measured)
           == 0);
    /* a flat trace */
    static float flat[N_SYMBOLS * SPS];
    DSD_MEMSET(flat, 0, sizeof(flat));
    assert(dsd_symbol_anchor_measure_offset(flat, N_SYMBOLS * SPS, &centres[8], &dibits[8], SYNC_LEN, SPS, &measured)
           == 0);
    /* not a dibit */
    char bad[SYNC_LEN];
    DSD_MEMCPY(bad, &dibits[8], SYNC_LEN);
    bad[3] = 'x';
    assert(dsd_symbol_anchor_measure_offset(samples, N_SYMBOLS * SPS, &centres[8], bad, SYNC_LEN, SPS, &measured) == 0);
}

/* Through the grid's side: push the samples symbol by symbol, name the sync word, and read the move, the symbols
   @p offset samples after the grid's centres at @p sps samples a symbol. */
static int
run_ring_at(int sps, double offset, int radio) {
    static float samples[N_SYMBOLS * MAX_SPS];
    int centres[N_SYMBOLS];
    char dibits[N_SYMBOLS];
    /* The grid's centre is sample sps / 2 of its span here, which make_word_signal_at() puts the symbols half a
       sample after at an odd span. */
    make_word_signal_at(sps, k_sync, SYNC_LEN, offset - (0.5 * (double)(sps % 2)), 1.0, 0.0, samples, centres, dibits);
    dsd_state* state = calloc(1, sizeof(*state));
    assert(state != NULL);
    state->rtl_ctx = radio ? FAKE_RTL_CTX : NULL;
    dsd_symbol_arm_sync_anchor(state);                    /* allocates and starts the recording */
    dsd_symbol_note_sync_anchor(state, k_sync, SYNC_LEN); /* nothing recorded yet, so not measured */
    dsd_symbol_anchor* anchor = DSD_STATE_EXT_GET_AS(dsd_symbol_anchor, state, DSD_STATE_EXT_DSP_SYMBOL_ANCHOR);
    assert(anchor != NULL);
    assert(dsd_symbol_anchor_take_slip(anchor, state) == 0);
    int slip = 0;
    for (int k = 0; k < N_SYMBOLS; k++) {
        for (int i = 0; i < sps; i++) {
            dsd_symbol_anchor_push_sample(anchor, samples[k * sps + i], i == sps / 2);
        }
        dsd_symbol_anchor_end_symbol(anchor, sps);
        if (k == 8 + SYNC_LEN - 1) {
            dsd_symbol_note_sync_anchor(state, k_sync, SYNC_LEN);
        }
        if (k == 8 + SYNC_LEN) {
            slip = dsd_symbol_anchor_take_slip(anchor, state);
        }
    }
    dsd_state_ext_free_all(state);
    free(state);
    return slip;
}

static int
run_ring(double offset) {
    return run_ring_at(SPS, offset, 1);
}

static void
test_ring_queues_the_move_toward_the_symbols(void) {
    assert(run_ring(0.0) == 0);
    assert(run_ring(0.3) == 0);
    assert(run_ring(1.0) == 1);   /* symbols later than the grid: take a sample more */
    assert(run_ring(-1.0) == -1); /* earlier: one fewer */
    assert(run_ring(2.0) == 2);   /* at most two at once */
    assert(run_ring(-3.0) == -2);
}

static void
test_reset_drops_the_pending_move(void) {
    static float samples[N_SYMBOLS * SPS];
    int centres[N_SYMBOLS];
    char dibits[N_SYMBOLS];
    make_signal(1.0, 1.0, 0.0, samples, centres, dibits);
    dsd_state* state = calloc(1, sizeof(*state));
    assert(state != NULL);
    dsd_symbol_arm_sync_anchor(state);
    dsd_symbol_anchor* anchor = DSD_STATE_EXT_GET_AS(dsd_symbol_anchor, state, DSD_STATE_EXT_DSP_SYMBOL_ANCHOR);
    for (int k = 0; k <= 8 + SYNC_LEN; k++) {
        for (int i = 0; i < SPS; i++) {
            dsd_symbol_anchor_push_sample(anchor, samples[k * SPS + i], i == SPS / 2);
        }
        dsd_symbol_anchor_end_symbol(anchor, SPS);
        if (k == 8 + SYNC_LEN - 1) {
            dsd_symbol_note_sync_anchor(state, k_sync, SYNC_LEN);
        }
    }
    dsd_symbol_anchor_reset(state); /* the stream the samples came from ended */
    assert(dsd_symbol_anchor_take_slip(anchor, state) == 0);
    dsd_state_ext_free_all(state);
    free(state);
}

/* At a matched filter's switch-on right behind the sync word (M17's LSF, issue #834): measured with no look-ahead
   symbol, after a recording a preamble kept alive past the 64 symbols an armed anchor waits. */
static int
run_switch_at(int sps, double offset, int lead_symbols, int radio) {
    static float samples[N_SYMBOLS * MAX_SPS];
    int centres[N_SYMBOLS];
    char dibits[N_SYMBOLS];
    /* The grid's centre is sample (sps - 1) / 2 of its span (dsd_opts_symbol_center()), which leaves the half symbol
       the measurement reads past the last centre inside the sync word's own span: one sample before
       make_word_signal_at()'s at an even span, half a sample before at an odd one. */
    const int centre = (sps - 1) / 2;
    make_word_signal_at(sps, k_sync, SYNC_LEN, offset - ((0.5 * (double)sps) - (double)centre), 1.0, 0.0, samples,
                        centres, dibits);
    dsd_state* state = calloc(1, sizeof(*state));
    assert(state != NULL);
    state->rtl_ctx = radio ? FAKE_RTL_CTX : NULL;
    dsd_symbol_hold_sync_anchor(state);
    dsd_symbol_anchor* anchor = DSD_STATE_EXT_GET_AS(dsd_symbol_anchor, state, DSD_STATE_EXT_DSP_SYMBOL_ANCHOR);
    assert(anchor != NULL);
    for (int k = 0; k < lead_symbols; k++) { /* the run, held a symbol at a time */
        for (int i = 0; i < sps; i++) {
            dsd_symbol_anchor_push_sample(anchor, 0.0f, i == (sps - 1) / 2);
        }
        dsd_symbol_anchor_end_symbol(anchor, sps);
        dsd_symbol_hold_sync_anchor(state);
    }
    for (int k = 0; k < 8 + SYNC_LEN; k++) {
        for (int i = 0; i < sps; i++) {
            dsd_symbol_anchor_push_sample(anchor, samples[k * sps + i], i == (sps - 1) / 2);
        }
        dsd_symbol_anchor_end_symbol(anchor, sps);
    }
    dsd_symbol_note_sync_anchor(state, k_sync, SYNC_LEN);
    const int move = dsd_symbol_anchor_take_switch_offset(state);
    assert(dsd_symbol_anchor_take_switch_offset(state) == 0); /* taken once */
    assert(dsd_symbol_anchor_take_slip(anchor, state) == 0);  /* nothing queued for the grid behind it */
    dsd_state_ext_free_all(state);
    free(state);
    return move;
}

static int
run_switch(double offset, int lead_symbols) {
    return run_switch_at(SPS, offset, lead_symbols, 1);
}

static void
test_switch_measures_without_a_look_ahead_symbol(void) {
    assert(run_switch(0.0, 0) == 0);
    assert(run_switch(0.3, 0) == 0);
    assert(run_switch(1.0, 0) == 1);
    assert(run_switch(-1.0, 0) == -1);
    assert(run_switch(2.0, 0) == 2);
    assert(run_switch(-2.0, 0) == -2);
    /* A preamble longer than an armed anchor waits: held, the recording is still there for the sync word. */
    assert(run_switch(2.0, 100) == 2);
    assert(run_switch(-1.0, 100) == -1);
}

/* A move is capped at two samples at 48 kHz, whatever the symbol rate, and at the same time on a faster radio stream:
   three samples at 15 a symbol of 4800 sym/s (M17 at 72 kHz), where a cap fixed at two left the LSFs the switch-on
   measured four or five samples off still two or three off, and those failed their CRC. 10 samples a symbol (48 kHz)
   keeps two, and so does a span off the radio, whose rate the decoder does not time from. */
static void
test_move_cap_follows_the_rate(void) {
    for (int sign = -1; sign <= 1; sign += 2) {
        assert(run_switch_at(15, 2.0 * sign, 0, 1) == 2 * sign);
        assert(run_switch_at(15, 3.0 * sign, 0, 1) == 3 * sign);
        assert(run_switch_at(15, 4.0 * sign, 0, 1) == 3 * sign);
        assert(run_switch_at(15, 5.0 * sign, 0, 1) == 3 * sign);
        assert(run_switch_at(15, 4.0 * sign, 100, 1) == 3 * sign);
        assert(run_ring_at(15, 3.0 * sign, 1) == 3 * sign);
        assert(run_ring_at(15, 5.0 * sign, 1) == 3 * sign);
        assert(run_switch(3.0 * sign, 0) == 2 * sign);
        assert(run_ring(3.0 * sign) == 2 * sign);
        assert(run_switch_at(15, 4.0 * sign, 0, 0) == 2 * sign);
        assert(run_ring_at(15, 3.0 * sign, 0) == 2 * sign);
    }
    assert(run_switch_at(15, 0.0, 0, 1) == 0);
}

static void
test_switch_without_a_named_word_moves_nothing(void) {
    dsd_state* state = calloc(1, sizeof(*state));
    assert(state != NULL);
    assert(dsd_symbol_anchor_take_switch_offset(state) == 0); /* no anchor at all */
    dsd_symbol_arm_sync_anchor(state);
    assert(dsd_symbol_anchor_take_switch_offset(state) == 0); /* recording, no word named */
    dsd_state_ext_free_all(state);
    free(state);
}

/* The whole samples the grid moves for a measured offset, as symbol_anchor.c moves it: to the nearest, at most two,
   none within half a sample. */
static int
slip_for(double offset) {
    const double capped = fmax(-2.0, fmin(2.0, offset));
    return fabs(capped) <= 0.5 ? 0 : (int)lround(capped);
}

/* NXDN's FSW and YSF's frame sync carry inner symbols, named from their second symbol as nxdn_frame.c and ysf.c name
   them (issue #834). YSF's 19 symbols move the grid onto its symbols as an outer word does. The FSW's 9, whose
   crossings are few and whose neighbours reach further into them, leave a grid on its symbols where it is and move one
   off them the right way, to within a sample: held by the hunt-read recording, that sample is measured again on the
   next frame's word. */
static void
test_words_with_inner_symbols_measure(void) {
    static const struct {
        const char* dibits;
        int slack;
    } k_words[] = {
        {"031331121", 1},           /* NXDN FSW from symbol 2 */
        {"1101301302112031031", 0}, /* YSF frame sync from symbol 2 */
    };

    static float samples[N_SYMBOLS * SPS];
    int centres[N_SYMBOLS];
    char dibits[N_SYMBOLS];
    const int offsets[] = {-2, -1, 0, 1, 2};
    for (size_t w = 0; w < sizeof(k_words) / sizeof(k_words[0]); w++) {
        const int len = (int)strlen(k_words[w].dibits);
        for (size_t c = 0; c < sizeof(offsets) / sizeof(offsets[0]); c++) {
            for (int polarity = -1; polarity <= 1; polarity += 2) {
                make_word_signal(k_words[w].dibits, len, (double)offsets[c], (double)polarity, 0.0, samples, centres,
                                 dibits);
                double measured = 99.0;
                assert(dsd_symbol_anchor_measure_offset(samples, N_SYMBOLS * SPS, &centres[8], &dibits[8], len, SPS,
                                                        &measured)
                       == 1);
                const int left = offsets[c] - slip_for(measured);
                if (offsets[c] == 0) {
                    assert(left == 0);
                } else {
                    assert(slip_for(measured) != 0 && abs(left) <= k_words[w].slack);
                }
            }
        }
    }
}

/* Push @p symbols symbols of @p samples (from symbol @p first) through the anchor, naming the DMR sync at its end when
   @p name is set. Returns the anchor. */
static dsd_symbol_anchor*
feed_symbols(dsd_state* state, const float* samples, int first, int symbols, int name) {
    dsd_symbol_anchor* anchor = DSD_STATE_EXT_GET_AS(dsd_symbol_anchor, state, DSD_STATE_EXT_DSP_SYMBOL_ANCHOR);
    assert(anchor != NULL);
    for (int k = first; k < first + symbols; k++) {
        for (int i = 0; i < SPS; i++) {
            dsd_symbol_anchor_push_sample(anchor, samples[(k % N_SYMBOLS) * SPS + i], i == SPS / 2);
        }
        dsd_symbol_anchor_end_symbol(anchor, SPS);
        if (name && k == 8 + SYNC_LEN - 1) {
            dsd_symbol_note_sync_anchor(state, k_sync, SYNC_LEN);
        }
    }
    return anchor;
}

/* A recording a frame arms for the word the hunt will read next holds the grid (keeps the hunt's crossing loop off it)
   only once a measured word has placed the grid: the first frame after acquisition, a recording that lapsed or could
   not be measured, a reset and an M17 preamble's hold all leave the grid to the crossing loop (issue #834). */
static void
test_hunt_recording_holds_only_a_placed_grid(void) {
    static float samples[N_SYMBOLS * SPS];
    static float flat[N_SYMBOLS * SPS];
    int centres[N_SYMBOLS];
    char dibits[N_SYMBOLS];
    make_signal(0.0, 1.0, 0.0, samples, centres, dibits);
    DSD_MEMSET(flat, 0, sizeof(flat));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(state != NULL);
    state->lastsynctype = DSD_SYNC_DMR_MS_VOICE; /* an MS burst arms the holds below */

    dsd_symbol_arm_hunt_sync_anchor(state);
    dsd_symbol_anchor* anchor = DSD_STATE_EXT_GET_AS(dsd_symbol_anchor, state, DSD_STATE_EXT_DSP_SYMBOL_ANCHOR);
    assert(anchor != NULL);
    assert(dsd_symbol_anchor_recording(anchor));
    assert(!dsd_symbol_anchor_holds_grid(anchor, state->lastsynctype)); /* nothing has placed the grid yet */
    (void)feed_symbols(state, samples, 0, 8 + SYNC_LEN + 1, 1);
    assert(!dsd_symbol_anchor_recording(anchor)); /* measured */
    assert(!dsd_symbol_anchor_holds_grid(anchor, state->lastsynctype));

    dsd_symbol_arm_hunt_sync_anchor(state);
    assert(dsd_symbol_anchor_holds_grid(anchor, state->lastsynctype)); /* the word placed it */
    dsd_symbol_hold_sync_anchor(state);                                /* an M17 preamble's run is the hunt's to time */
    assert(dsd_symbol_anchor_recording(anchor));
    assert(!dsd_symbol_anchor_holds_grid(anchor, state->lastsynctype));

    dsd_symbol_arm_hunt_sync_anchor(state);
    assert(dsd_symbol_anchor_holds_grid(anchor, state->lastsynctype));
    (void)feed_symbols(state, samples, 0, 65, 0); /* no word came: the recording lapses */
    assert(!dsd_symbol_anchor_recording(anchor));
    dsd_symbol_arm_hunt_sync_anchor(state);
    assert(!dsd_symbol_anchor_holds_grid(anchor, state->lastsynctype));

    (void)feed_symbols(state, samples, 0, 8 + SYNC_LEN + 1, 1); /* placed again */
    dsd_symbol_arm_hunt_sync_anchor(state);
    assert(dsd_symbol_anchor_holds_grid(anchor, state->lastsynctype));
    (void)feed_symbols(state, flat, 0, 8 + SYNC_LEN + 1, 1); /* a word the trace cannot place */
    dsd_symbol_arm_hunt_sync_anchor(state);
    assert(!dsd_symbol_anchor_holds_grid(anchor, state->lastsynctype));

    dsd_symbol_arm_sync_anchor(state);
    (void)feed_symbols(state, samples, 0, 8 + SYNC_LEN + 1, 1);
    dsd_symbol_arm_sync_anchor(state); /* a frame's own recording (DMR BS) never holds */
    assert(!dsd_symbol_anchor_holds_grid(anchor, state->lastsynctype));
    dsd_symbol_arm_hunt_sync_anchor(state);
    assert(dsd_symbol_anchor_holds_grid(anchor, state->lastsynctype));
    dsd_symbol_anchor_reset(state); /* the stream ended */
    dsd_symbol_arm_hunt_sync_anchor(state);
    assert(!dsd_symbol_anchor_holds_grid(anchor, state->lastsynctype));

    dsd_state_ext_free_all(state);
    free(state);
}

/* A word accepted with no recording armed was read on a grid the hunt timed: a frame whose LICH or FICH was refused
   armed nothing, the hunt's crossing loop moved the grid, and the next frame's word lands unrecorded. The grid is no
   longer where a measured word put it, so the next hunt-read recording does not hold it (issue #834). */
static void
test_unrecorded_word_unplaces_the_grid(void) {
    static float samples[N_SYMBOLS * SPS];
    int centres[N_SYMBOLS];
    char dibits[N_SYMBOLS];
    make_signal(0.0, 1.0, 0.0, samples, centres, dibits);
    dsd_state* state = calloc(1, sizeof(*state));
    assert(state != NULL);
    state->lastsynctype = DSD_SYNC_NXDN_POS;

    dsd_symbol_arm_hunt_sync_anchor(state);
    dsd_symbol_anchor* anchor = feed_symbols(state, samples, 0, 8 + SYNC_LEN + 1, 1); /* measured: placed */
    assert(!dsd_symbol_anchor_recording(anchor));
    dsd_symbol_note_sync_anchor(state, k_sync, SYNC_LEN); /* the next frame's word, with nothing armed */
    dsd_symbol_arm_hunt_sync_anchor(state);
    assert(dsd_symbol_anchor_recording(anchor));
    assert(!dsd_symbol_anchor_holds_grid(anchor, state->lastsynctype));

    /* The control: the same sequence with the word recorded holds. */
    (void)feed_symbols(state, samples, 0, 8 + SYNC_LEN + 1, 1);
    dsd_symbol_arm_hunt_sync_anchor(state);
    assert(dsd_symbol_anchor_holds_grid(anchor, state->lastsynctype));

    dsd_state_ext_free_all(state);
    free(state);
}

/* A hold belongs to the protocol whose frame armed it. Once the hunt accepts another protocol's sync (lastsynctype
   names it), P25's included, the hold ends for the rest of the recording, so that frame is read on the grid the hunt
   times; a recording armed after any other protocol's frame never holds (issue #834). */
static void
test_hold_ends_at_another_protocols_sync(void) {
    static float samples[N_SYMBOLS * SPS];
    int centres[N_SYMBOLS];
    char dibits[N_SYMBOLS];
    make_signal(0.0, 1.0, 0.0, samples, centres, dibits);
    static const int k_others[] = {DSD_SYNC_P25P1_POS,        DSD_SYNC_P25P2_POS,   DSD_SYNC_YSF_POS,
                                   DSD_SYNC_DMR_BS_VOICE_POS, DSD_SYNC_M17_LSF_POS, DSD_SYNC_NONE};
    for (size_t o = 0; o < sizeof(k_others) / sizeof(k_others[0]); o++) {
        dsd_state* state = calloc(1, sizeof(*state));
        assert(state != NULL);
        state->lastsynctype = DSD_SYNC_NXDN_NEG;
        dsd_symbol_arm_sync_anchor(state);
        dsd_symbol_anchor* anchor = feed_symbols(state, samples, 0, 8 + SYNC_LEN + 1, 1); /* placed */
        dsd_symbol_arm_hunt_sync_anchor(state);
        assert(dsd_symbol_anchor_holds_grid(anchor, DSD_SYNC_NXDN_POS)); /* the same protocol, either polarity */
        assert(!dsd_symbol_anchor_holds_grid(anchor, k_others[o]));
        assert(!dsd_symbol_anchor_holds_grid(anchor, DSD_SYNC_NXDN_NEG)); /* released for good */
        assert(dsd_symbol_anchor_recording(anchor));

        dsd_state_ext_free_all(state);
        free(state);
    }
}

/* A P25 Phase 1 frame read on C4FM arms a hold of its own: the next word, either polarity, is read on the grid the last
   measured word placed, and the hunt accepting any other protocol's sync (or noCarrier's NONE) ends it for good, as a
   P25 sync ends theirs. A recording a P25 frame arms holds nothing for NXDN, YSF or DMR, nor theirs for P25. */
static void
test_p25_hold_is_its_own(void) {
    static float samples[N_SYMBOLS * SPS];
    int centres[N_SYMBOLS];
    char dibits[N_SYMBOLS];
    make_signal(0.0, 1.0, 0.0, samples, centres, dibits);
    static const int k_others[] = {DSD_SYNC_NXDN_POS,         DSD_SYNC_P25P2_POS,   DSD_SYNC_YSF_POS,
                                   DSD_SYNC_DMR_BS_VOICE_POS, DSD_SYNC_M17_LSF_POS, DSD_SYNC_NONE};
    for (size_t o = 0; o < sizeof(k_others) / sizeof(k_others[0]); o++) {
        dsd_state* state = calloc(1, sizeof(*state));
        assert(state != NULL);
        state->lastsynctype = DSD_SYNC_P25P1_POS;
        dsd_symbol_arm_sync_anchor(state);
        dsd_symbol_anchor* anchor = feed_symbols(state, samples, 0, 8 + SYNC_LEN + 1, 1); /* placed */
        dsd_symbol_arm_hunt_sync_anchor(state);
        assert(dsd_symbol_anchor_holds_grid(anchor, DSD_SYNC_P25P1_NEG)); /* the same protocol, either polarity */
        assert(dsd_symbol_anchor_holds_grid(anchor, DSD_SYNC_P25P1_POS));
        assert(!dsd_symbol_anchor_holds_grid(anchor, k_others[o]));
        assert(!dsd_symbol_anchor_holds_grid(anchor, DSD_SYNC_P25P1_POS)); /* released for good */
        assert(dsd_symbol_anchor_recording(anchor));

        (void)feed_symbols(state, samples, 0, 8 + SYNC_LEN + 1, 1); /* placed again */
        state->lastsynctype = k_others[o];                          /* another protocol's frame arms */
        dsd_symbol_arm_hunt_sync_anchor(state);
        assert(!dsd_symbol_anchor_holds_grid(anchor, DSD_SYNC_P25P1_POS));
        dsd_state_ext_free_all(state);
        free(state);
    }
}

/* A P25 word on a grid of @p whole + @p rem / @p den samples a symbol, as the RTL FSK timing alternates spans
   (symbol_rtl_fsk_next_sync()): @p lead symbols of a frame's tail, then the P25p1 sync word, then two more symbols, each
   centred where the grid's span puts it, (span - 1) / 2. @p walk[k] is the grid's phase at the word's symbol k, in
   samples, as the hunt's crossing loop moves it: each change is a slip at that symbol's start, which the symbol's
   samples show (one more or one fewer than its span) and every later centre follows. The transmitter's symbols are
   uniform at its own period (the grid's times 1 + @p ppm 1e-6), @p offset samples after the grid the frame goes on with
   (the word's last centre's). Feeds it through the anchor under @p lastsynctype, names the word from its second symbol
   once read (as the P25 frame sync names it, dsd_symbol_note_p25p1_sync_anchor(), or as @p namer says), and returns
   the move the measurement queued, or 99 when it did not measure. @p word, when set, replaces the P25 word (YSF's, at
   most P25_WORD symbols). */
typedef struct {
    int whole;
    int rem;
    int den;
    double ppm;
    int lead;
    double offset;
    double polarity;
    int lastsynctype;
    int named_from; /* the word's first named symbol: 1, as frame sync names it, or 0 */
    const int* walk;
    int namer; /* WORD_NAMED_*: 0 as P25 names its word; 1 dsd_symbol_note_sync_anchor(), as NXDN, DMR and M17 name
                  theirs; 2 dsd_symbol_note_walked_sync_anchor(), as YSF names its */
    const char* word;
} p25_word_case;

enum {
    WORD_NAMED_P25 = 0,
    WORD_NAMED_PLAIN = 1,
    WORD_NAMED_WALKED = 2,
};

#define P25_WORD    24
#define P25_TAIL    2
#define P25_MAX_LEN (64 + P25_WORD + P25_TAIL)
#define P25_MAX_SPS 24

/* Issue #1035: with g_arm_held the word is read into a recording a YSF frame armed while holding the grid (as ysf.c
   arms its next word's), not a plain one; after the look-ahead g_meas_* hold the YSF measurement it left (0 none, 1
   placed, 2 refused), its instant and its move. */
static int g_arm_held;
/* Samples the look-ahead symbol (the one after the word) takes beyond its span, as a move queued for it would. */
static int g_lookahead_shift;
static int g_meas_state;
static double g_meas_offset;
static int g_meas_slip;

static int
run_p25_word(const p25_word_case* c) {
    const char* word = c->word != NULL ? c->word : P25P1_SYNC;
    const int len = (int)strlen(word);
    assert(len >= 2 && len <= P25_WORD);
    const int total = c->lead + len + P25_TAIL;
    assert(total <= P25_MAX_LEN);
    int spans[P25_MAX_LEN];
    int shifts[P25_MAX_LEN];
    char dibits[P25_MAX_LEN];
    int accum = 0;
    for (int k = 0; k < total; k++) {
        spans[k] = c->whole;
        accum += c->rem;
        if (c->den > 0 && accum >= c->den) {
            spans[k]++;
            accum -= c->den;
        }
        const int w = k - c->lead;
        shifts[k] = (w > 0 && w < len) ? c->walk[w] - c->walk[w - 1] : (w == len ? g_lookahead_shift : 0);
        dibits[k] = (w >= 0 && w < len) ? word[w] : (char)('0' + (int)((noise() + 0.5) * 3.999));
    }
    /* The grid without the walk, ending at the word's last centre (a span's centre is (span - 1) / 2 into it), where
       the frame's grid goes on; and the samples as the walking grid takes them. */
    const int last = c->lead + len - 1;
    int nominal[P25_MAX_LEN];
    int at = 0;
    for (int k = 0; k < total; k++) {
        nominal[k] = at + (spans[k] - 1) / 2;
        at += spans[k];
    }
    int samples_total = 0;
    for (int k = 0; k < total; k++) {
        samples_total += spans[k] + shifts[k];
    }
    int walked_by = 0;
    for (int k = c->lead + 1; k <= last; k++) {
        walked_by += shifts[k];
    }
    /* The transmitter's symbols sit @p offset after the grid's average phase over the word: a rate the grid takes in
       whole samples puts its centres up to half a sample either side of the symbols' own. */
    const double period =
        ((double)c->whole + (c->den > 0 ? (double)c->rem / (double)c->den : 0.0)) * (1.0 + c->ppm * 1e-6);
    double phase = 0.0;
    for (int k = c->lead; k <= last; k++) {
        phase += (double)nominal[k] - ((double)k * period);
    }
    phase = (phase / (double)len) + (double)walked_by + c->offset;
    static float samples[P25_MAX_LEN * (P25_MAX_SPS + 2)];
    assert(samples_total <= (int)(sizeof(samples) / sizeof(samples[0])));
    for (int n = 0; n < samples_total; n++) {
        double v = 0.0;
        for (int k = 0; k < total; k++) {
            const double centre = phase + ((double)k * period);
            v += level_for(dibits[k]) * rc_pulse(((double)n - centre) / period);
        }
        samples[n] = (float)(c->polarity * v);
    }

    dsd_state* state = calloc(1, sizeof(*state));
    assert(state != NULL);
    state->rtl_ctx = FAKE_RTL_CTX; /* the radio's stream: the move cap is timed for its rate */
    state->lastsynctype = c->lastsynctype;
    if (g_arm_held) {
        dsd_symbol_anchor_test_place_grid(state);
        dsd_symbol_arm_hunt_sync_anchor(state);
    } else {
        dsd_symbol_arm_sync_anchor(state);
    }
    dsd_symbol_anchor* anchor = DSD_STATE_EXT_GET_AS(dsd_symbol_anchor, state, DSD_STATE_EXT_DSP_SYMBOL_ANCHOR);
    assert(anchor != NULL);
    int n = 0;
    int slip = 99;
    for (int k = 0; k < total; k++) {
        const int centre_at = (spans[k] - 1) / 2 + shifts[k];
        for (int i = 0; i < spans[k] + shifts[k]; i++) {
            dsd_symbol_anchor_push_sample(anchor, samples[n++], i == centre_at);
        }
        dsd_symbol_anchor_end_symbol(anchor, spans[k]);
        if (k == last) {
            if (c->namer == WORD_NAMED_WALKED) {
                dsd_symbol_note_walked_sync_anchor(state, &word[c->named_from], len - c->named_from);
            } else if (c->namer == WORD_NAMED_PLAIN) {
                dsd_symbol_note_sync_anchor(state, &word[c->named_from], len - c->named_from);
            } else {
                dsd_symbol_note_p25p1_sync_anchor(state, &word[c->named_from], len - c->named_from);
            }
        }
        if (k == last + 1) {
            g_meas_state = dsd_symbol_anchor_test_ysf_measurement(state, &g_meas_offset, &g_meas_slip);
            slip = dsd_symbol_anchor_test_placed(state) ? dsd_symbol_anchor_take_slip(anchor, state) : 99;
        }
    }
    dsd_state_ext_free_all(state);
    free(state);
    return slip;
}

/* The hunt's crossing loop over a P25 word, as measured on a clean signal: the grid walks off by
   up to three samples over the word's middle and back by its alternating end, a sample past the eye. */
static const int k_p25_walk[P25_WORD] = {0,  0,  0,  0,  -1, -1, 0, -1, -1, -1, -2, -2,
                                         -3, -3, -3, -3, -2, -1, 0, 0,  0,  0,  0,  0};
static const int k_no_walk[P25_WORD] = {0};

/* The move a grid @p offset whole samples off its symbols takes at @p sps samples a symbol of a 4800 sym/s radio stream
   (symbol_anchor.c): all of it up to two samples at 48 kHz and below, up to the same time at a faster rate. */
static int
capped_move(int offset, int sps) {
    const int rate_hz = sps * 4800;
    const int cap = rate_hz > 48000 ? ((2 * rate_hz) + 24000) / 48000 : 2;
    return offset > cap ? cap : (offset < -cap ? -cap : offset);
}

/* The P25 Phase 1 word, named from its second symbol as the frame sync names it, measures where the frame's grid sits
   against its symbols, and queues the move that centres it (at most capped_move()'s cap a word): at 24, 48, 72 and
   96 kHz (5, 10, 15 and 20 samples a symbol), at a fractional rate (50 kHz, spans of 10 and 11), with the transmitter's clock 20 ppm off
   ours, either polarity. A grid already centred queues no move, measured all the same. */
static void
test_p25_word_measures_the_frame_grid(void) {
    static const struct {
        int whole;
        int rem;
        int den;
        int max_offset;
    } k_rates[] = {
        {10, 0, 0, 3},       /* 48 kHz */
        {5, 0, 0, 1},        /* 24 kHz: the measurement reaches one sample either way */
        {20, 0, 0, 3},       /* 96 kHz */
        {10, 2000, 4800, 3}, /* 50 kHz */
        {15, 0, 0, 4},       /* 72 kHz: capped at three */
    };

    for (size_t r = 0; r < sizeof(k_rates) / sizeof(k_rates[0]); r++) {
        for (int offset = -k_rates[r].max_offset; offset <= k_rates[r].max_offset; offset++) {
            for (int polarity = -1; polarity <= 1; polarity += 2) {
                for (int ppm = -20; ppm <= 20; ppm += 40) {
                    const p25_word_case c = {k_rates[r].whole,
                                             k_rates[r].rem,
                                             k_rates[r].den,
                                             (double)ppm,
                                             0,
                                             (double)offset,
                                             (double)polarity,
                                             DSD_SYNC_P25P1_POS,
                                             1,
                                             k_no_walk,
                                             WORD_NAMED_P25,
                                             NULL};
                    const int slip = run_p25_word(&c);
                    const int want = capped_move(offset, k_rates[r].whole);
                    if (slip != want) {
                        DSD_FPRINTF(stderr, "P25 word, %d+%d/%d sps, offset %d, polarity %d, %d ppm: moved %d\n",
                                    k_rates[r].whole, k_rates[r].rem, k_rates[r].den, offset, polarity, ppm, slip);
                    }
                    assert(slip == want);
                }
            }
        }
    }
}

/* The recording a frame arms at its end starts on the next word's first symbol, so the word is named from its second:
   the measurement needs a symbol of samples before the first centre it reads. Named whole, it never measures (the grid
   stays the hunt's), unless a tail before the word (a TSDU's null pad, which its decoder leaves to the hunt) gives that
   margin. */
static void
test_p25_word_named_from_its_second_symbol(void) {
    p25_word_case c = {10, 0, 0, 0.0, 0, 1.0, 1.0, DSD_SYNC_P25P1_POS, 0, k_no_walk, WORD_NAMED_P25, NULL};
    assert(run_p25_word(&c) == 99);
    c.named_from = 1;
    assert(run_p25_word(&c) == 1);
    c.named_from = 0;
    c.lead = 22;
    assert(run_p25_word(&c) == 1);
    c.named_from = 1;
    assert(run_p25_word(&c) == 1);
}

/* The first P25 word after acquisition (a lapse, a reset) is read on a grid nothing holds, so the hunt's crossing loop
   walks it over the word. Measured against the centres it recorded, the fit reads the walk (a sample and more early),
   not the grid the frame goes on with. A P25 word is measured against the grid without the walk, ending at its last
   centre: the move centres the frame, either polarity, at whole and fractional rates (SPS 5's measurement reaches one
   sample either way). Every other caller's word keeps its recorded centres (issue #834's measurement), whatever
   lastsynctype says: M17 names its word before its accept sets lastsynctype, which a P25 frame may have left. */
static void
test_p25_word_read_on_a_walking_grid(void) {
    static const struct {
        int whole;
        int rem;
        int den;
        int reach;
    } k_rates[] = {{10, 0, 0, 2}, {10, 2000, 4800, 2}, {20, 0, 0, 2}, {5, 0, 0, 1}};

    int differs = 0;
    for (size_t r = 0; r < sizeof(k_rates) / sizeof(k_rates[0]); r++) {
        for (int offset = -k_rates[r].reach; offset <= k_rates[r].reach; offset++) {
            for (int polarity = -1; polarity <= 1; polarity += 2) {
                p25_word_case c = {k_rates[r].whole,
                                   k_rates[r].rem,
                                   k_rates[r].den,
                                   0.0,
                                   0,
                                   (double)offset,
                                   (double)polarity,
                                   DSD_SYNC_P25P1_POS,
                                   1,
                                   k_p25_walk,
                                   WORD_NAMED_P25,
                                   NULL};
                const int slip = run_p25_word(&c);
                if (slip != offset) {
                    DSD_FPRINTF(stderr, "P25 word on a walking grid, %d+%d/%d sps, offset %d, polarity %d: moved %d\n",
                                k_rates[r].whole, k_rates[r].rem, k_rates[r].den, offset, polarity, slip);
                }
                assert(slip == offset);
                /* The same samples named by another caller measure on the recorded centres, after a P25 frame (an M17
                   word) as after an NXDN one. */
                c.namer = WORD_NAMED_PLAIN;
                const int after_p25 = run_p25_word(&c);
                c.lastsynctype = DSD_SYNC_NXDN_POS;
                const int after_nxdn = run_p25_word(&c);
                assert(after_p25 == after_nxdn);
                differs += after_p25 != offset;
            }
        }
    }
    assert(differs > 0);
}

/* The hunt's crossing loop over the YSF frame sync of a clean frame, up to two samples behind the frame's grid over the
   word's middle and back by its end (issue #938): measured on its recorded centres, a grid a sample behind its symbols
   asks for two, and a centred one for one. */
static const int k_ysf_walk[20] = {0, 0, 0, -1, -1, -1, -1, -2, -2, -2, -2, -1, -1, -1, 0, 0, 0, 0, 0, 0};

/* The move both readings of a word agree on, as symbol_anchor.c takes it for YSF. */
static int
agreed_move(int recorded, int nominal) {
    if (recorded == 0 || nominal == 0 || (recorded < 0) != (nominal < 0)) {
        return 0;
    }
    return abs(recorded) < abs(nominal) ? recorded : nominal;
}

/* YSF's frame sync, named from its second symbol as ysf.c names it, measured both ways
   (dsd_symbol_note_walked_sync_anchor()): the grid moves only as far as the recorded and the walk-free readings of the
   same samples agree. On a word the loop walked, where the recorded centres ask for more than the grid is off (issue
   #938: two samples where it needed one, and the next word, held there, lost its frame), it moves as far as the grid
   is off; it never moves further than either reading, nor against the walk-free one; on a held grid the readings are
   one. At 20 samples a symbol the word's few crossings leave the walk-free reading itself up to a sample out, and only
   those relations are held to.
   Named whole, the word has no symbol of samples before its first centre, and nothing is placed. Both polarities, at
   whole and alternating spans. */
static void
test_ysf_word_moves_as_far_as_both_readings_agree(void) {
    static const struct {
        int whole;
        int rem;
        int den;
    } k_rates[] = {{10, 0, 0}, {10, 2000, 4800}, {20, 0, 0}};

    int recorded_overshoots = 0;
    for (size_t r = 0; r < sizeof(k_rates) / sizeof(k_rates[0]); r++) {
        for (int offset = -2; offset <= 2; offset++) {
            for (int polarity = -1; polarity <= 1; polarity += 2) {
                p25_word_case c = {k_rates[r].whole, k_rates[r].rem,    k_rates[r].den,   0.0, 0,
                                   (double)offset,   (double)polarity,  DSD_SYNC_YSF_POS, 1,   k_ysf_walk,
                                   WORD_NAMED_PLAIN, FUSION_SYNC_DIBITS};
                /* Every reading of a case sees the same symbols around the word. */
                const uint64_t seed = g_rng;
                const int recorded = run_p25_word(&c);
                c.namer = WORD_NAMED_P25;
                g_rng = seed;
                const int nominal = run_p25_word(&c);
                c.namer = WORD_NAMED_WALKED;
                g_rng = seed;
                const int walked = run_p25_word(&c);
                if (walked != agreed_move(recorded, nominal) || (k_rates[r].whole == 10 && nominal != offset)) {
                    DSD_FPRINTF(
                        stderr, "YSF word, %d+%d/%d sps, offset %d, polarity %d: recorded %d nominal %d moved %d\n",
                        k_rates[r].whole, k_rates[r].rem, k_rates[r].den, offset, polarity, recorded, nominal, walked);
                }
                assert(recorded != 99 && nominal != 99);
                assert(walked == agreed_move(recorded, nominal));
                assert(abs(walked) <= abs(recorded) && abs(walked) <= abs(nominal));
                assert(walked == 0 || (walked < 0) == (nominal < 0));
                if (k_rates[r].whole == 10) {
                    /* YSF's spans at 48 kHz: the walk-free reading is where the grid is. */
                    assert(nominal == offset);
                    if (abs(recorded) > abs(offset)) {
                        /* The issue's case: the recorded centres ask for more than the grid is off (a centred grid
                           included), the move does not. */
                        assert(walked == offset);
                        recorded_overshoots++;
                    }
                }

                c.walk = k_no_walk;
                g_rng = seed;
                const int held = run_p25_word(&c);
                c.namer = WORD_NAMED_PLAIN;
                g_rng = seed;
                assert(run_p25_word(&c) == held);
                assert(k_rates[r].whole != 10 || held == offset);

                c.named_from = 0;
                c.namer = WORD_NAMED_WALKED;
                g_rng = seed;
                assert(run_p25_word(&c) == 99);
            }
        }
    }
    assert(recorded_overshoots > 0);
}

/* A P25 word the hunt read with no recording armed (the first of a transmission): the grid recorded nothing, and the
   word is measured on the raw stream the matched-filter seam keeps. The stream is @c HUNT_LEAD symbols, the P25 word and
   the symbols after it whose pulses reach back, up to the word's last sample; the grid's centre is (sps - 1) / 2 into
   each span, and when the hunt read through a filter of @c delay, the raw stream runs that far ahead of it. */
typedef struct {
    int sps;
    double offset; /* the symbols' centres after the grid's, in samples */
    double polarity;
    int delay;
    double noise_amp;
} hunt_word_case;

#define HUNT_LEAD  30
#define HUNT_AFTER 6

/* The seam as the grid left it after reading the word's last symbol, with the clock on the symbol after. */
static dsd_state*
hunt_word_state(const hunt_word_case* c) {
    const int sps = c->sps;
    const int centre = (sps - 1) / 2;
    const int total = HUNT_LEAD + P25_WORD + HUNT_AFTER;
    char dibits[HUNT_LEAD + P25_WORD + HUNT_AFTER];
    for (int k = 0; k < total; k++) {
        const int w = k - HUNT_LEAD;
        dibits[k] = (w >= 0 && w < P25_WORD) ? P25P1_SYNC[w] : (char)('0' + (int)((noise() + 0.5) * 3.999));
    }
    dsd_state* state = calloc(1, sizeof(*state));
    assert(state != NULL);
    state->rtl_ctx = FAKE_RTL_CTX; /* the radio's stream: the move cap is timed for its rate */
    state->samplesPerSymbol = sps;
    state->symbolCenter = centre;
    state->lastsynctype = c->polarity < 0.0 ? DSD_SYNC_P25P1_NEG : DSD_SYNC_P25P1_POS;
    state->symbol_clock = (uint64_t)(HUNT_LEAD + P25_WORD);
    dsd_matched_filter_seam* seam = &state->matched_filter;
    seam->kind = c->delay > 0 ? (int)DSD_SPS_FILTER_P25 : (int)DSD_SPS_FILTER_NONE;
    seam->sps = sps;
    seam->delay = c->delay;
    const int samples = (HUNT_LEAD + P25_WORD) * sps;
    for (int n = 0; n < samples; n++) {
        double v = 0.0;
        for (int k = 0; k < total; k++) {
            const double at = (double)(k * sps + centre - c->delay) + c->offset;
            v += level_for(dibits[k]) * rc_pulse(((double)n - at) / (double)sps);
        }
        seam->raw[seam->raw_head] = (float)((c->polarity * v) + (c->noise_amp * noise()));
        seam->raw_head = (seam->raw_head + 1) % DSD_MATCHED_FILTER_HISTORY;
        seam->raw_count += seam->raw_count < DSD_MATCHED_FILTER_HISTORY;
    }
    return state;
}

/* Names the word as the frame sync names a P25 word (or, with @p plain, as every other caller names its own) and
   returns the move it queued for the grid, 0 for none; @p out_from_raw (may be NULL) says the move was the seam's. */
static int
hunt_word_move(dsd_state* state, const hunt_word_case* c, int plain, int* out_from_raw) {
    const char* word = c->polarity < 0.0 ? INV_P25P1_SYNC : P25P1_SYNC;
    if (plain) {
        dsd_symbol_note_sync_anchor(state, word + 1, P25_WORD - 1);
    } else {
        dsd_symbol_note_p25p1_sync_anchor(state, word + 1, P25_WORD - 1);
    }
    dsd_symbol_anchor* anchor = DSD_STATE_EXT_GET_AS(dsd_symbol_anchor, state, DSD_STATE_EXT_DSP_SYMBOL_ANCHOR);
    if (out_from_raw != NULL) {
        *out_from_raw = dsd_symbol_anchor_slip_from_raw(anchor);
    }
    const int slip = dsd_symbol_anchor_take_slip(anchor, state);
    assert(slip == 0 || state->symbol_anchor_hot != 0U);
    return slip;
}

static int
run_hunt_word(const hunt_word_case* c, int plain, int* out_from_raw) {
    dsd_state* state = hunt_word_state(c);
    const int slip = hunt_word_move(state, c, plain, out_from_raw);
    dsd_state_ext_free_all(state);
    free(state);
    return slip;
}

/* The word moves the grid toward its symbols, at most capped_move()'s cap, at 24, 48 and 96 kHz, either polarity, read
   unfiltered or through the P25 filter (whose group delay the raw stream runs ahead by), on noise of about a sixth of
   an outer level; the move is the seam's, which a filter switch keeps. A centred grid does not move. */
static void
test_p25_hunt_word_moves_the_grid(void) {
    static const struct {
        int sps;
        int reach;
        int delay;
    } k_rates[] = {{10, 3, 0}, {10, 3, 45}, {5, 1, 0}, {5, 1, 22}, {20, 3, 0}};

    for (size_t r = 0; r < sizeof(k_rates) / sizeof(k_rates[0]); r++) {
        for (int offset = -k_rates[r].reach; offset <= k_rates[r].reach; offset++) {
            for (int polarity = -1; polarity <= 1; polarity += 2) {
                const hunt_word_case c = {k_rates[r].sps, (double)offset, (double)polarity, k_rates[r].delay, 1.0};
                int from_raw = 0;
                const int slip = run_hunt_word(&c, 0, &from_raw);
                const int want = capped_move(offset, k_rates[r].sps);
                if (slip != want) {
                    DSD_FPRINTF(stderr, "P25 hunt word, %d sps, delay %d, offset %d, polarity %d: moved %d\n",
                                k_rates[r].sps, k_rates[r].delay, offset, polarity, slip);
                }
                assert(slip == want);
                assert(from_raw == (want != 0));
            }
        }
    }
}

/* The dead zone: measured on the raw stream on a grid the crossing loop just walked, a word moves the grid only when it
   sits three quarters of a sample off or more; nearer, the measurement cannot tell well enough which side of the
   half-sample line the grid is on. A recorded word moves the grid at more than half a sample
   (test_ring_queues_the_move_toward_the_symbols). */
static void
test_p25_hunt_word_dead_zone(void) {
    for (int polarity = -1; polarity <= 1; polarity += 2) {
        for (int sign = -1; sign <= 1; sign += 2) {
            const hunt_word_case near = {10, 0.6 * sign, (double)polarity, 0, 0.0};
            assert(run_hunt_word(&near, 0, NULL) == 0);
            const hunt_word_case far = {10, 0.9 * sign, (double)polarity, 0, 0.0};
            assert(run_hunt_word(&far, 0, NULL) == sign);
        }
    }
}

/* Only the P25 frame sync's word (and YSF's, test_symbol_anchor_ysf_hunt.c, and NXDN48's through its own entry point,
   test_symbol_anchor_nxdn_hunt.c) is measured on the seam: a word named through dsd_symbol_note_sync_anchor() (DMR, M17,
   any recorded word) with no recording armed moves nothing, and allocates nothing. */
static void
test_hunt_word_is_p25s_own(void) {
    const hunt_word_case c = {10, 1.0, 1.0, 0, 0.0};
    dsd_state* state = hunt_word_state(&c);
    dsd_symbol_note_sync_anchor(state, &P25P1_SYNC[1], P25_WORD - 1);
    assert(DSD_STATE_EXT_GET_AS(dsd_symbol_anchor, state, DSD_STATE_EXT_DSP_SYMBOL_ANCHOR) == NULL);
    assert(state->symbol_anchor_hot == 0U);
    assert(hunt_word_move(state, &c, 0, NULL) == 1); /* the P25 frame sync's own word, on the same seam */
    dsd_state_ext_free_all(state);
    free(state);
}

/* The seam places the word only when the grid took every sample of it live, one each, at one span: a change of span
   or a hand-back inside it (steady_clock; a fractional rate alternates its span every few symbols), a hand-back still
   being read, a stream flush that left less history than the word, a span the grid no longer reads at. A recording a
   protocol armed measures its own word, not the seam's. */
static void
test_p25_hunt_word_declines(void) {
    const hunt_word_case c = {10, 1.0, 1.0, 0, 0.0};
    dsd_state* state = hunt_word_state(&c);
    state->matched_filter.steady_clock = (uint64_t)(HUNT_LEAD + 2);
    assert(hunt_word_move(state, &c, 0, NULL) == 0);
    state->matched_filter.steady_clock = (uint64_t)(HUNT_LEAD - 4);
    assert(hunt_word_move(state, &c, 0, NULL) == 1); /* the change came before the word */
    state->matched_filter.replay = 3;
    assert(hunt_word_move(state, &c, 0, NULL) == 0);
    state->matched_filter.replay = 0;
    state->matched_filter.raw_count = 20 * c.sps;
    assert(hunt_word_move(state, &c, 0, NULL) == 0);
    state->matched_filter.raw_count = DSD_MATCHED_FILTER_HISTORY;
    state->samplesPerSymbol = 11;
    assert(hunt_word_move(state, &c, 0, NULL) == 0);
    state->samplesPerSymbol = c.sps;
    dsd_symbol_arm_sync_anchor(state); /* a recording armed: nothing recorded in it, so nothing measured */
    assert(hunt_word_move(state, &c, 0, NULL) == 0);
    dsd_state_ext_free_all(state);
    free(state);
}

/* The NID's read behind a word, as the frame behind it takes it at have_sync (nothing moves the grid): @p symbols
   symbols of @p sps samples each, live, into the seam. */
static void
seam_take_symbols(dsd_state* state, int symbols, int sps) {
    dsd_matched_filter_seam* seam = &state->matched_filter;
    for (int n = 0; n < symbols * sps; n++) {
        seam->raw[seam->raw_head] = (float)(noise() < 0.0 ? -3.0 : 3.0);
        seam->raw_head = (seam->raw_head + 1) % DSD_MATCHED_FILTER_HISTORY;
        seam->raw_count += seam->raw_count < DSD_MATCHED_FILTER_HISTORY;
    }
    state->symbol_clock += (uint64_t)symbols;
}

#define NID_SYMBOLS 33 /* the NID's 32 dibits and the status symbol */

/* Measures the word @p mark noted, as the frame sync does once its NID passed, and returns the move it queued, 0 for
   none; @p out_measured (may be NULL) receives what the measurement returned, @p out_from_raw (may be NULL) whether the
   move was the seam's. */
static int
marked_word_move(dsd_state* state, const hunt_word_case* c, const dsd_matched_filter_seam_mark* mark, int* out_measured,
                 int* out_from_raw) {
    const char* word = c->polarity < 0.0 ? INV_P25P1_SYNC : P25P1_SYNC;
    const int measured = dsd_symbol_note_p25p1_marked_sync_anchor(state, mark, word + 1, P25_WORD - 1);
    if (out_measured != NULL) {
        *out_measured = measured;
    }
    dsd_symbol_anchor* anchor = DSD_STATE_EXT_GET_AS(dsd_symbol_anchor, state, DSD_STATE_EXT_DSP_SYMBOL_ANCHOR);
    if (out_from_raw != NULL) {
        *out_from_raw = dsd_symbol_anchor_slip_from_raw(anchor);
    }
    return anchor != NULL ? dsd_symbol_anchor_take_slip(anchor, state) : 0;
}

/* A word the hunt accepted within a tolerance is marked where it ends and measured only once its NID passed: the mark
   moves nothing and allocates nothing, and the measurement behind the NID's samples queues the move an exact word's
   would have at its accept, at 24, 48 and 96 kHz, either polarity, unfiltered or through the P25 filter, on noise. */
static void
test_p25_marked_word_moves_the_grid_once_confirmed(void) {
    static const struct {
        int sps;
        int reach;
        int delay;
    } k_rates[] = {{10, 3, 0}, {10, 3, 45}, {5, 1, 0}, {5, 1, 22}, {20, 3, 0}};

    for (size_t r = 0; r < sizeof(k_rates) / sizeof(k_rates[0]); r++) {
        for (int offset = -k_rates[r].reach; offset <= k_rates[r].reach; offset++) {
            for (int polarity = -1; polarity <= 1; polarity += 2) {
                const hunt_word_case c = {k_rates[r].sps, (double)offset, (double)polarity, k_rates[r].delay, 1.0};
                dsd_state* state = hunt_word_state(&c);
                dsd_matched_filter_seam_mark mark;
                DSD_MEMSET(&mark, 0, sizeof(mark));
                dsd_symbol_mark_p25p1_sync_anchor(state, P25_WORD - 1, &mark);
                assert(mark.valid == 1U);
                assert(DSD_STATE_EXT_GET_AS(dsd_symbol_anchor, state, DSD_STATE_EXT_DSP_SYMBOL_ANCHOR) == NULL);
                assert(state->symbol_anchor_hot == 0U);
                seam_take_symbols(state, NID_SYMBOLS, c.sps);
                int measured = 0;
                int from_raw = 0;
                const int slip = marked_word_move(state, &c, &mark, &measured, &from_raw);
                const int want = capped_move(offset, k_rates[r].sps);
                if (slip != want) {
                    DSD_FPRINTF(stderr, "P25 marked word, %d sps, delay %d, offset %d, polarity %d: moved %d\n", c.sps,
                                c.delay, offset, polarity, slip);
                }
                assert(measured == 1 && slip == want);
                assert(from_raw == (want != 0));
                dsd_state_ext_free_all(state);
                free(state);
            }
        }
    }
}

/* A marked word is measured only while the seam still holds it as it was marked: not once the samples since have
   overwritten it, nor after the seam was forgotten (a stream flush), nor at another span, nor with a recording armed
   (at the mark, which then marks nothing, or at the measurement). A measured word places no grid for a hold, as an
   exact word read with no recording armed does not. */
static void
test_p25_marked_word_declines(void) {
    const hunt_word_case c = {10, 1.0, 1.0, 0, 0.0};
    for (int k = 0; k < 6; k++) {
        dsd_state* state = hunt_word_state(&c);
        dsd_matched_filter_seam_mark mark;
        DSD_MEMSET(&mark, 0, sizeof(mark));
        if (k == 0) {
            dsd_symbol_arm_sync_anchor(state);
        }
        dsd_symbol_mark_p25p1_sync_anchor(state, P25_WORD - 1, &mark);
        assert(mark.valid == (k == 0 ? 0U : 1U));
        if (k == 1) {
            seam_take_symbols(state, (DSD_MATCHED_FILTER_HISTORY / c.sps) + 1, c.sps); /* overwritten */
        } else if (k == 2) {
            state->matched_filter.raw_head = 0; /* forgotten, then the NID's samples */
            state->matched_filter.raw_count = 0;
            seam_take_symbols(state, NID_SYMBOLS, c.sps);
        } else if (k == 3) {
            seam_take_symbols(state, NID_SYMBOLS, c.sps);
            state->samplesPerSymbol = 11;
        } else if (k == 4) {
            seam_take_symbols(state, NID_SYMBOLS, c.sps);
            dsd_symbol_arm_sync_anchor(state);
        } else {
            seam_take_symbols(state, NID_SYMBOLS, c.sps);
            dsd_symbol_anchor_test_place_grid(state);
        }
        int measured = -1;
        const int slip = marked_word_move(state, &c, &mark, &measured, NULL);
        assert(measured == (k == 5) && slip == (k == 5));
        if (k == 5) {
            assert(!dsd_symbol_anchor_test_placed(state));
        }
        dsd_state_ext_free_all(state);
        free(state);
    }
}

/* Issue #1035. A held YSF word on a grid nothing walked places the sub-sample instant its symbols sit at: the level fit
   of its samples puts it within 0.02 samples of the truth, where the crossings the grid moves by are up to half a
   sample out, and the move queued with it is the one the measurement returns; at 48 kHz, either polarity, offsets up
   to the move cap. The same word read into a plain recording (not held), named as P25, DMR, NXDN or M17 name theirs, or
   read at spans the rate alternates (50 kHz) leaves a refused measurement, which ends the tracker of the frame before
   it and places nothing. */
static void
test_ysf_held_word_places_its_instant(void) {
    static const double k_offsets[] = {-1.6, -1.25, -0.45, -0.2, 0.0, 0.3, 0.45, 0.8, 1.3, 1.7};
    for (size_t o = 0; o < sizeof(k_offsets) / sizeof(k_offsets[0]); o++) {
        for (int polarity = -1; polarity <= 1; polarity += 2) {
            p25_word_case c = {10,
                               0,
                               0,
                               0.0,
                               0,
                               k_offsets[o],
                               (double)polarity,
                               DSD_SYNC_YSF_POS,
                               1,
                               k_no_walk,
                               WORD_NAMED_WALKED,
                               FUSION_SYNC_DIBITS};
            const uint64_t seed = g_rng;
            g_arm_held = 1;
            const int slip = run_p25_word(&c);
            if (g_meas_state != 1 || fabs(g_meas_offset - k_offsets[o]) > 0.02) {
                DSD_FPRINTF(stderr, "YSF instant, offset %.2f polarity %d: measurement %d at %.3f, move %d (%d)\n",
                            k_offsets[o], polarity, g_meas_state, g_meas_offset, g_meas_slip, slip);
            }
            assert(g_meas_state == 1);
            assert(fabs(g_meas_offset - k_offsets[o]) <= 0.02);
            assert(g_meas_slip == slip);
            assert(fabs(g_meas_offset - (double)slip) <= 1.0);

            /* Not held, or another protocol's way of naming its word: refused. */
            for (int namer = WORD_NAMED_P25; namer <= WORD_NAMED_WALKED; namer++) {
                c.namer = namer;
                g_arm_held = namer != WORD_NAMED_WALKED;
                g_rng = seed;
                (void)run_p25_word(&c);
                assert(g_meas_state == 2);
            }
            c.namer = WORD_NAMED_WALKED;
        }
    }

    /* A look-ahead that took a sample more or fewer than its span (a move applied to it) reads the frame's first symbol
       off the grid the word was measured on: refused, where the same word with an unshifted look-ahead places. */
    for (int shift = -1; shift <= 1; shift++) {
        const p25_word_case c = {
            10, 0, 0, 0.0, 0, 0.3, 1.0, DSD_SYNC_YSF_POS, 1, k_no_walk, WORD_NAMED_WALKED, FUSION_SYNC_DIBITS};
        g_arm_held = 1;
        g_lookahead_shift = shift;
        (void)run_p25_word(&c);
        assert(g_meas_state == (shift == 0 ? 1 : 2));
    }
    g_lookahead_shift = 0;

    /* 50 kHz: spans of 10 and 11 alternate across the word. */
    for (int offset = -1; offset <= 1; offset++) {
        const p25_word_case c = {10,
                                 2000,
                                 4800,
                                 0.0,
                                 0,
                                 (double)offset + 0.3,
                                 1.0,
                                 DSD_SYNC_YSF_POS,
                                 1,
                                 k_no_walk,
                                 WORD_NAMED_WALKED,
                                 FUSION_SYNC_DIBITS};
        g_arm_held = 1;
        (void)run_p25_word(&c);
        assert(g_meas_state == 2);
    }
    g_arm_held = 0;
}

/* Issue #1035. The trust rule on the readings alone, at 48 kHz where the move is capped at two samples: both readings
   must ask for the same move the cap did not cut, lie within a quarter sample of each other and within half a sample
   of the move, and the level fit within a sample of it. A pair the cap brings to the same move (2.56 asks for three,
   2.49 for two) places nothing, either way round. */
static void
test_ysf_instant_trust_rule(void) {
    assert(dsd_symbol_anchor_test_instant_trusted(1.20, 1.10, 1.15) == 1);
    assert(dsd_symbol_anchor_test_instant_trusted(-0.30, -0.20, -0.25) == 1);
    assert(dsd_symbol_anchor_test_instant_trusted(2.40, 2.30, 2.35) == 1);
    assert(dsd_symbol_anchor_test_instant_trusted(1.40, 1.30, 0.05) == 1); /* the fit 0.95 off the move */
    assert(dsd_symbol_anchor_test_instant_trusted(2.564, 2.493, 2.45) == 0);
    assert(dsd_symbol_anchor_test_instant_trusted(2.493, 2.564, 2.45) == 0);
    assert(dsd_symbol_anchor_test_instant_trusted(2.80, 2.70, 2.75) == 0);
    assert(dsd_symbol_anchor_test_instant_trusted(0.60, 0.40, 0.50) == 0); /* the readings ask for 1 and 0 */
    assert(dsd_symbol_anchor_test_instant_trusted(1.30, 1.00, 1.15) == 0); /* more than a quarter apart */
    assert(dsd_symbol_anchor_test_instant_trusted(0.10, 0.05, 1.20) == 0); /* the fit more than a sample off */
}

int
main(void) {
    test_measures_whole_and_fractional_offsets();
    test_inverted_signal_measures_the_same();
    test_noise_does_not_move_a_centred_grid();
    test_declines();
    test_ring_queues_the_move_toward_the_symbols();
    test_reset_drops_the_pending_move();
    test_switch_measures_without_a_look_ahead_symbol();
    test_switch_without_a_named_word_moves_nothing();
    test_words_with_inner_symbols_measure();
    test_hunt_recording_holds_only_a_placed_grid();
    test_unrecorded_word_unplaces_the_grid();
    test_hold_ends_at_another_protocols_sync();
    test_p25_hold_is_its_own();
    test_p25_word_measures_the_frame_grid();
    test_p25_word_named_from_its_second_symbol();
    test_p25_word_read_on_a_walking_grid();
    test_p25_hunt_word_moves_the_grid();
    test_p25_hunt_word_dead_zone();
    test_hunt_word_is_p25s_own();
    test_p25_hunt_word_declines();
    test_p25_marked_word_moves_the_grid_once_confirmed();
    test_p25_marked_word_declines();
    /* Last: its words draw on the shared random sequence, which the cases above were written against. */
    test_move_cap_follows_the_rate();
    /* After it, for the same reason: its frames' random symbols come from the same sequence. */
    test_ysf_word_moves_as_far_as_both_readings_agree();
    test_ysf_held_word_places_its_instant();
    test_ysf_instant_trust_rule();
    printf("symbol anchor: OK\n");
    return 0;
}
