// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * The YSF word the hunt reads with no recording armed (src/dsp/symbol_anchor.c, issue #1034): measured on the
 * matched-filter seam's raw history, so the frame behind it is read on a measured grid, and the next word measured
 * against the crossing loop's walk away from that grid, undone. The mark that links the two lives only as long as the
 * frame and the recording it arms.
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

#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "symbol_anchor_internal.h"

#define TEST_PI    3.14159265358979323846
#define SPS        10
#define CENTRE     4 /* the grid's centre sample in a span, (SPS - 1) / 2 */
#define YSF_WORD   20
#define HUNT_LEAD  30
#define HUNT_AFTER 6
#define DMR_DELAY  40 /* the YSF (DMR RRC 0.2) filter's group delay at 10 samples a symbol */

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

static uint64_t g_rng = 0x2545F4914F6CDD1DULL;

static double
noise(void) {
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 7;
    g_rng ^= g_rng << 17;
    return ((double)(g_rng >> 11) / 9007199254740992.0) - 0.5;
}

static char
random_dibit(void) {
    return (char)('0' + (int)((noise() + 0.5) * 3.999));
}

static const char*
ysf_word(double polarity) {
    return polarity < 0.0 ? INV_FUSION_SYNC_DIBITS : FUSION_SYNC_DIBITS;
}

/* ------------------------------------------------------------------ the word on the seam */

typedef struct {
    double offset; /* the symbols' centres after the grid's, in samples */
    double polarity;
    int delay; /* the filter the hunt read through: the raw stream runs this far ahead of the grid */
    double noise_amp;
    int sps; /* samples a symbol; 0 for SPS */
} seam_case;

/* The seam as the grid left it after reading the YSF word's last symbol (the clock on the symbol after): @c HUNT_LEAD
   symbols, the word and the symbols after it whose pulses reach back. The grid's centre is (sps - 1) / 2 into each span.
   The waveform is the positive word's, times the polarity: an inverted signal sends the inverted word. */
static dsd_state*
seam_state(const seam_case* c) {
    const int sps = c->sps > 0 ? c->sps : SPS;
    const int centre = (sps - 1) / 2;
    const int total = HUNT_LEAD + YSF_WORD + HUNT_AFTER;
    const char* word = FUSION_SYNC_DIBITS;
    char dibits[HUNT_LEAD + YSF_WORD + HUNT_AFTER];
    for (int k = 0; k < total; k++) {
        const int w = k - HUNT_LEAD;
        dibits[k] = (w >= 0 && w < YSF_WORD) ? word[w] : random_dibit();
    }
    dsd_state* state = calloc(1, sizeof(*state));
    assert(state != NULL);
    state->rtl_ctx = FAKE_RTL_CTX;
    state->samplesPerSymbol = sps;
    state->symbolCenter = centre;
    state->synctype = c->polarity < 0.0 ? DSD_SYNC_YSF_NEG : DSD_SYNC_YSF_POS;
    state->lastsynctype = state->synctype;
    state->symbol_clock = (uint64_t)(HUNT_LEAD + YSF_WORD);
    dsd_matched_filter_seam* seam = &state->matched_filter;
    seam->kind = c->delay > 0 ? (int)DSD_SPS_FILTER_DMR : (int)DSD_SPS_FILTER_NONE;
    seam->sps = sps;
    seam->delay = c->delay;
    const int samples = (HUNT_LEAD + YSF_WORD) * sps;
    for (int n = 0; n < samples; n++) {
        double v = 0.0;
        for (int k = 0; k < total; k++) {
            const double at = (double)((k * sps) + centre - c->delay) + c->offset;
            v += level_for(dibits[k]) * rc_pulse(((double)n - at) / (double)sps);
        }
        seam->raw[seam->raw_head] = (float)((c->polarity * v) + (c->noise_amp * noise()));
        seam->raw_head = (seam->raw_head + 1) % DSD_MATCHED_FILTER_HISTORY;
        seam->raw_count += seam->raw_count < DSD_MATCHED_FILTER_HISTORY;
    }
    return state;
}

/* Names the word as processYSF() does (from its second symbol) and returns the move it queued, 0 for none. */
static int
note_ysf(dsd_state* state, double polarity, int* out_from_raw) {
    dsd_symbol_note_walked_sync_anchor(state, ysf_word(polarity) + 1, YSF_WORD - 1);
    dsd_symbol_anchor* anchor = DSD_STATE_EXT_GET_AS(dsd_symbol_anchor, state, DSD_STATE_EXT_DSP_SYMBOL_ANCHOR);
    if (out_from_raw != NULL) {
        *out_from_raw = dsd_symbol_anchor_slip_from_raw(anchor);
    }
    return anchor != NULL ? dsd_symbol_anchor_take_slip(anchor, state) : 0;
}

static void
free_state(dsd_state* state) {
    dsd_state_ext_free_all(state);
    free(state);
}

static int
capped(int offset) {
    return offset > 2 ? 2 : (offset < -2 ? -2 : offset);
}

/* The first word of a transmission, or after a frame that armed nothing: the grid recorded nothing, and the word is
   measured on the raw history, read unfiltered or through the YSF filter (the hunt after a lost frame), either
   polarity, on noise of about a sixth of an outer level. The move is the seam's, which the filter switching on behind
   the word keeps, and the measurement is marked for the frame's hunt arm whether or not it moved the grid. On main the
   word moved nothing. */
static void
test_word_moves_the_grid(void) {
    static const int k_delays[] = {0, DMR_DELAY};
    for (size_t d = 0; d < sizeof(k_delays) / sizeof(k_delays[0]); d++) {
        for (int offset = -3; offset <= 3; offset++) {
            for (int polarity = -1; polarity <= 1; polarity += 2) {
                const seam_case c = {(double)offset, (double)polarity, k_delays[d], 1.0, 0};
                dsd_state* state = seam_state(&c);
                int from_raw = 0;
                const int slip = note_ysf(state, c.polarity, &from_raw);
                if (slip != capped(offset)) {
                    DSD_FPRINTF(stderr, "YSF hunt word, delay %d, offset %d, polarity %d: moved %d\n", c.delay, offset,
                                polarity, slip);
                }
                assert(slip == capped(offset));
                assert(from_raw == (slip != 0));
                assert(dsd_symbol_anchor_test_raw_mark(state));
                assert(!dsd_symbol_anchor_test_placed(state)); /* a raw word places nothing for a hold */
                free_state(state);
            }
        }
    }
}

/* As P25's: the grid moves only when the word sits three quarters of a sample off or more. Inside the dead zone the
   word is still measured, on a state the anchor was never allocated on, and marked. */
static void
test_dead_zone_still_marks(void) {
    for (int sign = -1; sign <= 1; sign += 2) {
        const seam_case near = {0.6 * sign, 1.0, 0, 0.0, 0};
        dsd_state* state = seam_state(&near);
        assert(DSD_STATE_EXT_GET_AS(dsd_symbol_anchor, state, DSD_STATE_EXT_DSP_SYMBOL_ANCHOR) == NULL);
        assert(note_ysf(state, 1.0, NULL) == 0);
        assert(dsd_symbol_anchor_test_raw_mark(state));
        free_state(state);
        const seam_case far = {0.9 * sign, 1.0, 0, 0.0, 0};
        state = seam_state(&far);
        assert(note_ysf(state, 1.0, NULL) == sign);
        free_state(state);
    }
}

/* The seam places the word only where it places P25's: every sample of it taken live at one span (steady_clock), no
   hand-back being read, enough history, the span the grid reads at. A recording armed measures its own word: with
   nothing recorded in it, nothing is measured and nothing marked. And only at 10 samples a symbol, on C4FM: at 5
   (24 kHz) and 20 (96 kHz), and on a YSF signal AUTO slices as GFSK, the grid stays the hunt's, as on main. */
static void
test_word_declines(void) {
    for (int k = 0; k < 8; k++) {
        const seam_case c = {1.0, 1.0, 0, 0.0, k == 5 ? 5 : (k == 6 ? 20 : 0)};
        dsd_state* state = seam_state(&c);
        if (k == 0) {
            state->matched_filter.steady_clock = (uint64_t)(HUNT_LEAD + 2);
        } else if (k == 1) {
            state->matched_filter.replay = 3;
        } else if (k == 2) {
            state->matched_filter.raw_count = 15 * SPS;
        } else if (k == 3) {
            state->samplesPerSymbol = SPS + 1;
        } else if (k == 4) {
            dsd_symbol_arm_sync_anchor(state);
        } else if (k == 7) {
            state->rf_mod = 2;
        }
        assert(note_ysf(state, 1.0, NULL) == 0);
        assert(!dsd_symbol_anchor_test_raw_mark(state));
        free_state(state);
    }
}

/* ------------------------------------------------------------------ the next word, against the walk */

#define REC_MAX (64 + 2)

typedef struct {
    int lead;        /* symbols recorded before the word */
    int shift_at[4]; /* recorded symbols (0 = the first after the arm) whose span the crossing loop slipped */
    int shift_by[4]; /* by these samples */
    int offset;      /* where the word's symbols sit after the grid that goes on from its last centre */
    int marked;      /* the frame before was placed by a raw measurement */
    int perturb;     /* between the arm and the word: 1 the reception changes, 2 the timeline, 3 a read is cut */
} walk_case;

/* The YSF hunt arm at the end of a frame (with the raw measurement's mark when @p c->marked), then the recording: the
   lead, the word and one look-ahead symbol, read by a grid the crossing loop slipped where @p c says. Returns the move
   the word queued (99 when it was not measured); @p out_placed receives whether the grid counts as placed. */
static int
run_walk(const walk_case* c, int* out_placed) {
    const int len = YSF_WORD;
    const int total = c->lead + len + 1;
    assert(total <= REC_MAX);
    int shifts[REC_MAX];
    DSD_MEMSET(shifts, 0, sizeof(shifts));
    for (int i = 0; i < 4; i++) {
        if (c->shift_by[i] != 0) {
            shifts[c->shift_at[i]] += c->shift_by[i];
        }
    }
    /* The symbols around the word are the same in every run, whatever ran before. */
    g_rng = 0x9E3779B97F4A7C15ULL;
    char dibits[REC_MAX + 4];
    for (int k = 0; k < total + 4; k++) {
        const int w = k - c->lead;
        dibits[k] = (w >= 0 && w < len) ? FUSION_SYNC_DIBITS[w] : random_dibit();
    }
    /* The grid's centre of symbol k is k * SPS + CENTRE plus every shift up to it; the word's symbols sit @p offset
       after the grid without the walk that ends at its last centre. */
    const int last = c->lead + len - 1;
    int walk = 0;
    for (int k = 0; k <= last; k++) {
        walk += shifts[k];
    }
    const double phase = (double)(CENTRE + walk + c->offset);
    static float samples[(REC_MAX + 4) * (SPS + 2)];
    int samples_total = 0;
    for (int k = 0; k < total; k++) {
        samples_total += SPS + shifts[k];
    }
    for (int n = 0; n < samples_total; n++) {
        double v = 0.0;
        for (int k = 0; k < total + 4; k++) {
            v += level_for(dibits[k]) * rc_pulse(((double)n - (phase + (double)(k * SPS))) / (double)SPS);
        }
        samples[n] = (float)v;
    }

    dsd_state* state = calloc(1, sizeof(*state));
    assert(state != NULL);
    state->rtl_ctx = FAKE_RTL_CTX;
    state->samplesPerSymbol = SPS;
    state->symbolCenter = CENTRE;
    state->synctype = DSD_SYNC_YSF_POS;
    state->lastsynctype = DSD_SYNC_YSF_POS;
    if (c->marked) {
        dsd_symbol_anchor_test_mark_raw(state);
    }
    dsd_symbol_arm_hunt_sync_anchor(state);
    assert(dsd_symbol_anchor_test_unwalk_bound(state) == (c->marked != 0));
    if (c->perturb == 1) {
        state->carrier_seq++;
    } else if (c->perturb == 2) {
        state->symbol_clock_epoch++;
    } else if (c->perturb == 3) {
        state->input_interrupt_seq++; /* a hunt read gave way to a queued command, and the engine took it up */
    }
    dsd_symbol_anchor* anchor = DSD_STATE_EXT_GET_AS(dsd_symbol_anchor, state, DSD_STATE_EXT_DSP_SYMBOL_ANCHOR);
    assert(anchor != NULL);
    int n = 0;
    int slip = 99;
    for (int k = 0; k < total; k++) {
        const int centre_at = CENTRE + shifts[k];
        for (int i = 0; i < SPS + shifts[k]; i++) {
            dsd_symbol_anchor_push_sample(anchor, samples[n++], i == centre_at);
        }
        dsd_symbol_anchor_end_symbol(anchor, SPS);
        if (k == last) {
            dsd_symbol_note_walked_sync_anchor(state, &FUSION_SYNC_DIBITS[1], len - 1);
            assert(!dsd_symbol_anchor_test_unwalk_bound(state)); /* consumed */
        }
        if (k == last + 1) {
            *out_placed = dsd_symbol_anchor_test_placed(state);
            slip = *out_placed ? dsd_symbol_anchor_take_slip(anchor, state) : 99;
        }
    }
    free_state(state);
    return slip;
}

/* After a frame a raw measurement placed, the crossing loop walks the grid back inside the next word, and the word's
   recorded reading can ask for a sample less than the walk-free one: the plain agreed rule then moved nothing and held
   the word after it a sample off. Undoing the walk is a second corroborating reading: the grid moves as far as the
   walk-free reading, no further than the larger of the recorded reading and the walk undone that point its way, and is
   placed whatever the move. The word follows the frame with no gap (lead 0: the recording starts on its first symbol).
   The same recordings without the mark take the plain agreed rule. */
static void
test_next_word_moves_as_far_as_a_corroborating_reading(void) {
    static const struct {
        int shift_at[4];
        int shift_by[4];
        int offset;
        int want;
    } k_cases[] = {
        {{6, 13, 0, 0}, {-1, -1, 0, 0}, 2, 2}, /* walk -2, grid 2 off: every reading says 2 */
        {{17, 0, 0, 0}, {-1, 0, 0, 0}, 2, 1},  /* walk -1 late in the word, recorded ~1.2: neither corroborates 2 */
        {{6, 13, 0, 0}, {-1, -1, 0, 0}, 1, 1}, /* the walk-back: recorded ~0.1 moves nothing, the undo corroborates */
        {{0, 0, 0, 0}, {0, 0, 0, 0}, 1, 1},    /* no walk (drift the walk cannot see): the recorded reading does */
        {{0, 0, 0, 0}, {0, 0, 0, 0}, 2, 2},
        {{10, 0, 0, 0}, {1, 0, 0, 0}, 1, 1},     /* walked the other way: the recorded reading still corroborates */
        {{3, 16, 0, 0}, {-1, -1, 0, 0}, -1, -1}, /* the undo against the reading: the recorded reading decides */
        {{0, 18, 0, 0}, {-1, -1, 0, 0}, 2, 2},   /* a shift on the first recorded symbol counts in the walk */
        {{18, 0, 0, 0}, {-1, 0, 0, 0}, 2, 1},    /* its control: without it the walk undone is one sample */
    };

    int plain_stays_off = 0;
    for (size_t i = 0; i < sizeof(k_cases) / sizeof(k_cases[0]); i++) {
        walk_case c;
        DSD_MEMSET(&c, 0, sizeof(c));
        DSD_MEMCPY(c.shift_at, k_cases[i].shift_at, sizeof(c.shift_at));
        DSD_MEMCPY(c.shift_by, k_cases[i].shift_by, sizeof(c.shift_by));
        c.offset = k_cases[i].offset;
        c.marked = 1;
        const uint64_t seed = g_rng;
        int placed = 0;
        const int moved = run_walk(&c, &placed);
        c.marked = 0;
        g_rng = seed;
        int plain_placed = 0;
        const int plain = run_walk(&c, &plain_placed);
        if (moved != k_cases[i].want) {
            DSD_FPRINTF(stderr, "YSF next word, case %zu: moved %d, want %d (plain rule %d)\n", i, moved,
                        k_cases[i].want, plain);
        }
        assert(placed && plain_placed);
        assert(moved == k_cases[i].want);
        assert(abs(moved) <= abs(c.offset) && (moved == 0 || (moved < 0) == (c.offset < 0)));
        assert(abs(moved) >= abs(plain)); /* the walk only lets a corroborated move through */
        if (plain == 0 && moved != 0) {
            plain_stays_off++;
        }
    }
    assert(plain_stays_off > 0);
}

/* Only the word that follows the frame with no gap is measured against the walk: a word that ends later (another
   transmission after a short gap, or the frame's word after symbols of nothing) takes the plain agreed rule. */
static void
test_a_later_word_drops_the_walk(void) {
    for (int lead = 1; lead <= 40; lead += 13) {
        walk_case c;
        DSD_MEMSET(&c, 0, sizeof(c));
        c.lead = lead;
        c.shift_at[0] = lead + 6;
        c.shift_by[0] = -1;
        c.shift_at[1] = lead + 13;
        c.shift_by[1] = -1;
        c.offset = 1;
        const uint64_t seed = g_rng;
        int placed = 0;
        const int plain = run_walk(&c, &placed);
        c.marked = 1;
        g_rng = seed;
        assert(run_walk(&c, &placed) == plain);
    }
    /* The control: with no gap the same word moves where the plain rule does not. */
    walk_case c;
    DSD_MEMSET(&c, 0, sizeof(c));
    c.shift_at[0] = 6;
    c.shift_by[0] = -1;
    c.shift_at[1] = 13;
    c.shift_by[1] = -1;
    c.offset = 1;
    const uint64_t seed = g_rng;
    int placed = 0;
    const int plain = run_walk(&c, &placed);
    c.marked = 1;
    g_rng = seed;
    assert(plain == 0 && run_walk(&c, &placed) == 1);
}

/* A reception, stream or input change between the frame's arm and the word, or a hunt read cut by a queued command: the
   walk no longer describes the grid, and the word takes the plain agreed rule. */
static void
test_stream_change_drops_the_walk(void) {
    for (int perturb = 1; perturb <= 3; perturb++) {
        walk_case c;
        DSD_MEMSET(&c, 0, sizeof(c));
        c.shift_at[0] = 6;
        c.shift_by[0] = -1;
        c.shift_at[1] = 13;
        c.shift_by[1] = -1;
        c.offset = 1;
        const uint64_t seed = g_rng;
        int placed = 0;
        const int plain = run_walk(&c, &placed);
        c.marked = 1;
        c.perturb = perturb;
        g_rng = seed;
        assert(run_walk(&c, &placed) == plain);
        assert(plain == 0);
    }
}

/* ------------------------------------------------------------------ the mark's lifetime */

static dsd_state*
marked_state(void) {
    dsd_state* state = calloc(1, sizeof(*state));
    assert(state != NULL);
    state->samplesPerSymbol = SPS;
    state->symbolCenter = CENTRE;
    state->lastsynctype = DSD_SYNC_YSF_POS;
    dsd_symbol_anchor_test_mark_raw(state);
    assert(dsd_symbol_anchor_test_raw_mark(state));
    return state;
}

static void
feed_flat(dsd_state* state, int symbols) {
    dsd_symbol_anchor* anchor = DSD_STATE_EXT_GET_AS(dsd_symbol_anchor, state, DSD_STATE_EXT_DSP_SYMBOL_ANCHOR);
    for (int k = 0; k < symbols; k++) {
        for (int i = 0; i < SPS; i++) {
            dsd_symbol_anchor_push_sample(anchor, 0.0f, i == CENTRE);
        }
        dsd_symbol_anchor_end_symbol(anchor, SPS);
    }
}

/* The mark binds only to the YSF hunt arm of the frame it placed, on the reception, timeline and span it was taken on,
   with no move queued; everything else drops it: a reset, a frame's own (non-hunt) arm, an M17 preamble's hold,
   another protocol's hunt arm, another protocol's word, a P25 word confirmed later, a lapse, the hunt accepting another
   protocol's sync while the grid is not held. */
static void
test_mark_is_dropped_by_everything_else(void) {
    for (int k = 0; k < 15; k++) {
        dsd_state* state = marked_state();
        int expect_bound = 0;
        switch (k) {
            case 0: expect_bound = 1; break; /* the control */
            case 1: dsd_symbol_anchor_reset(state); break;
            case 2: dsd_symbol_arm_sync_anchor(state); break;
            case 3: dsd_symbol_hold_sync_anchor(state); break;
            case 4: state->lastsynctype = DSD_SYNC_NXDN_POS; break;
            case 5: dsd_symbol_note_sync_anchor(state, &FUSION_SYNC_DIBITS[1], YSF_WORD - 1); break;
            case 6: {
                dsd_matched_filter_seam_mark mark;
                DSD_MEMSET(&mark, 0, sizeof(mark));
                (void)dsd_symbol_note_p25p1_marked_sync_anchor(state, &mark, &P25P1_SYNC[1], 23);
                break;
            }
            case 7: state->carrier_seq++; break;
            case 8: state->symbol_clock_epoch++; break;
            case 9: state->samplesPerSymbol = SPS + 1; break;
            case 10: dsd_symbol_anchor_test_queue_slip(state, 1); break; /* the raw move not taken yet */
            case 13: state->input_interrupt_seq++; break;                /* a cut read the engine took up */
            case 14: state->input_interrupted = 1; break;                /* one standing */
            case 11:
            case 12: expect_bound = 1; break;
            default: break;
        }
        dsd_symbol_arm_hunt_sync_anchor(state);
        assert(dsd_symbol_anchor_test_unwalk_bound(state) == expect_bound);
        assert(!dsd_symbol_anchor_test_raw_mark(state)); /* the arm takes it either way */
        dsd_symbol_anchor* anchor = DSD_STATE_EXT_GET_AS(dsd_symbol_anchor, state, DSD_STATE_EXT_DSP_SYMBOL_ANCHOR);
        if (k == 11) {
            feed_flat(state, 65); /* no word came: the recording lapses */
            assert(!dsd_symbol_anchor_recording(anchor));
            assert(!dsd_symbol_anchor_test_unwalk_bound(state));
        } else if (k == 12) {
            feed_flat(state, 5);
            assert(!dsd_symbol_anchor_holds_grid(anchor, DSD_SYNC_DMR_BS_VOICE_POS)); /* the hunt took a DMR sync */
            assert(!dsd_symbol_anchor_test_unwalk_bound(state));
        } else if (k == 0) {
            dsd_symbol_hold_sync_anchor(state); /* an M17 preamble inside the recording */
            assert(!dsd_symbol_anchor_test_unwalk_bound(state));
        }
        free_state(state);
    }
}

int
main(void) {
    test_word_moves_the_grid();
    test_dead_zone_still_marks();
    test_word_declines();
    test_next_word_moves_as_far_as_a_corroborating_reading();
    test_a_later_word_drops_the_walk();
    test_stream_change_drops_the_walk();
    test_mark_is_dropped_by_everything_else();
    DSD_FPRINTF(stderr, "symbol anchor, YSF hunt word: OK\n");
    return 0;
}
