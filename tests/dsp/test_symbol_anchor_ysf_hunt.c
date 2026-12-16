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
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/sync_patterns.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/dsp/sps_filters.h>
#include <dsd-neo/dsp/symbol_anchor.h>
#include <dsd-neo/runtime/config.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "symbol_anchor_internal.h"
#include "test_env.h"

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

/* Where seam_state() starts writing the raw ring: a value near its end makes the word wrap round it. */
static int g_head_start;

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
    seam->raw_head = g_head_start;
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
    /* Every sample is this stream's: nothing changed since the seam began. */
    seam->raw_since_change = seam->raw_count;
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
        const seam_case inside = {0.6 * sign, 1.0, 0, 0.0, 0};
        dsd_state* state = seam_state(&inside);
        assert(DSD_STATE_EXT_GET_AS(dsd_symbol_anchor, state, DSD_STATE_EXT_DSP_SYMBOL_ANCHOR) == NULL);
        assert(note_ysf(state, 1.0, NULL) == 0);
        assert(dsd_symbol_anchor_test_raw_mark(state));
        free_state(state);
        const seam_case outside = {0.9 * sign, 1.0, 0, 0.0, 0};
        state = seam_state(&outside);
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

/* ------------------------------------------------------------------ the re-read (issue #1056) */

/* The raw samples a seam_state() holds, oldest first (the newest is raw[raw_count - 1]). */
static int
seam_samples(const dsd_state* state, float* out, int cap) {
    const dsd_matched_filter_seam* seam = &state->matched_filter;
    const int count = seam->raw_count < cap ? seam->raw_count : cap;
    for (int n = 0; n < count; n++) {
        int idx = seam->raw_head - count + n;
        while (idx < 0) {
            idx += DSD_MATCHED_FILTER_HISTORY;
        }
        out[n] = seam->raw[idx];
    }
    return count;
}

/* What the grid would have read for the word through the live filter (dsd_sps_filter_apply(), fed the raw samples in
   order from a cleared history) moved @p slip samples: symbol k's centre on the filtered stream is the grid's, (lead +
   k) spans plus symbolCenter, and the symbol the mean of the C4FM window centre - 1 .. centre + 2. Independent of the
   re-read's own raw-history arithmetic. */
static void
reference_reread(const dsd_state* state, int slip, int before, float* out) {
    static float raw[DSD_MATCHED_FILTER_HISTORY];
    static float filtered[DSD_MATCHED_FILTER_HISTORY];
    const int count = seam_samples(state, raw, DSD_MATCHED_FILTER_HISTORY);
    const dsd_sps_filter_kind kind = (dsd_sps_filter_kind)state->matched_filter.kind;
    init_rrc_filter_memory();
    for (int n = 0; n < count; n++) {
        filtered[n] = dsd_sps_filter_apply(kind, raw[n], state->samplesPerSymbol);
    }
    const int sps = state->samplesPerSymbol;
    const int first = count - ((YSF_WORD * sps)) + state->symbolCenter;
    for (int k = 0; k < YSF_WORD; k++) {
        double sum = 0.0;
        for (int s = -before; s <= 2; s++) {
            sum += (double)filtered[first + (k * sps) + slip + s];
        }
        out[k] = (float)(sum / (double)(before + 3));
    }
    init_rrc_filter_memory();
}

static dsd_opts*
reread_opts(void) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    assert(opts != NULL);
    return opts;
}

/* The move the walked note would queue for the same word, on a copy of @p state's seam taken before the re-read. */
static int
queued_slip(const dsd_state* state, double polarity) {
    dsd_state* copy = calloc(1, sizeof(*copy));
    assert(copy != NULL);
    DSD_MEMCPY(copy, state, sizeof(*copy));
    const int slip = note_ysf(copy, polarity, NULL);
    free_state(copy);
    return slip;
}

/* A word read with no recording armed is read again where the raw measurement moves the grid: it matches the live
   filter's reading there (unfiltered and through the YSF filter, either polarity, grids up to four samples off, the
   word wrapping round the ring), the move it assumes is the one the walked note queues, and it changes no anchor
   state. */
static void
test_reread_matches_the_live_filter(void) {
    static const int k_delays[] = {0, DMR_DELAY};
    /* The second start leaves the word's samples either side of the ring's wrap: 500 samples written from 400 before its
       end put the newest 100 after it, and the re-read reaches 279 back. */
    static const int k_heads[] = {0, DSD_MATCHED_FILTER_HISTORY - 400};
    /* Whole samples off, and fractions of one, where the move rounds. */
    static const double k_offsets[] = {-4.0, -3.0, -2.0, -1.4, -1.0, 0.0, 0.6, 1.0, 2.0, 3.0, 4.0};
    dsd_opts* opts = reread_opts();
    /* Also with the slicer's window frozen (DSD_NEO_WINDOW_FREEZE): centre - 2 to centre + 2, as select_window_c4fm()
       then reads every protocol. */
    for (int frozen = 0; frozen <= 1; frozen++) {
        if (frozen) {
            (void)dsd_test_setenv("DSD_NEO_WINDOW_FREEZE", "1", 1);
        } else {
            (void)dsd_test_unsetenv("DSD_NEO_WINDOW_FREEZE");
        }
        dsd_neo_config_init();
        for (size_t d = 0; d < sizeof(k_delays) / sizeof(k_delays[0]); d++) {
            for (size_t h = 0; h < sizeof(k_heads) / sizeof(k_heads[0]); h++) {
                for (size_t o = 0; o < sizeof(k_offsets) / sizeof(k_offsets[0]); o++) {
                    const double offset = k_offsets[o];
                    for (int polarity = -1; polarity <= 1; polarity += 2) {
                        const seam_case c = {offset, (double)polarity, k_delays[d], 0.0, 0};
                        g_head_start = k_heads[h];
                        dsd_state* state = seam_state(&c);
                        const int slip = queued_slip(state, c.polarity);
                        float got[YSF_WORD];
                        float want[YSF_WORD];
                        assert(
                            dsd_symbol_reread_ysf_word(opts, state, state->lastsynctype, ysf_word(c.polarity), 0, got)
                            == DSD_YSF_REREAD_ACQUIRING);
                        reference_reread(state, slip, frozen ? 2 : 1, want);
                        for (int k = 0; k < YSF_WORD; k++) {
                            if (fabs((double)got[k] - (double)want[k]) > 1e-3) {
                                DSD_FPRINTF(stderr,
                                            "re-read, delay %d, offset %g, polarity %d, symbol %d: %f, want %f\n",
                                            c.delay, offset, polarity, k, (double)got[k], (double)want[k]);
                            }
                            assert(fabs((double)got[k] - (double)want[k]) <= 1e-3);
                        }
                        /* Asked to stop at the first sign that is not the word's: the word read in the other polarity
                       stops at once, and the word itself stops exactly when its full reading has a wrong sign (a grid
                       four samples off, two left after the capped move, can read one). */
                        const char* other = c.polarity < 0.0 ? FUSION_SYNC_DIBITS : INV_FUSION_SYNC_DIBITS;
                        float stopped[YSF_WORD];
                        assert(dsd_symbol_reread_ysf_word(opts, state, state->lastsynctype, other, 1, stopped)
                               == DSD_YSF_REREAD_NONE);
                        int signs_right = 1;
                        for (int k = 0; k < YSF_WORD; k++) {
                            signs_right &= (got[k] > 0.0f) == (level_for(ysf_word(c.polarity)[k]) > 0.0);
                        }
                        assert(dsd_symbol_reread_ysf_word(opts, state, state->lastsynctype, ysf_word(c.polarity), 1,
                                                          stopped)
                               == (signs_right ? DSD_YSF_REREAD_ACQUIRING : DSD_YSF_REREAD_NONE));
                        if (fabs(offset) <= 2.0) {
                            assert(signs_right);
                        }
                        /* Read-only: nothing allocated, nothing queued, no mark. */
                        assert(DSD_STATE_EXT_GET_AS(dsd_symbol_anchor, state, DSD_STATE_EXT_DSP_SYMBOL_ANCHOR) == NULL);
                        free_state(state);
                        g_head_start = 0;
                    }
                }
            }
        }
    }
    (void)dsd_test_unsetenv("DSD_NEO_WINDOW_FREEZE");
    dsd_neo_config_init();
    free(opts);
}

/* The re-read declines wherever its samples or its grid cannot be trusted, and then changes nothing. */
static void
test_reread_declines(void) {
    dsd_opts* opts = reread_opts();
    float got[YSF_WORD];
    for (int k = 0; k < 14; k++) {
        const seam_case c = {1.0, 1.0, DMR_DELAY, 0.0, k == 1 ? 5 : (k == 2 ? 20 : 0)};
        dsd_state* state = seam_state(&c);
        dsd_matched_filter_seam* seam = &state->matched_filter;
        switch (k) {
            case 0: state->rf_mod = 2; break;                             /* GFSK slicing */
            case 1:                                                       /* 5 samples a symbol */
            case 2: break;                                                /* 20 samples a symbol */
            case 3: seam->replay = 1; break;                              /* a hand-back being read out */
            case 4: seam->steady_clock = state->symbol_clock - 3U; break; /* the span changed inside the word */
            case 5: seam->raw_since_change = 200; break;                  /* the stream changed inside the reach */
            case 6: state->symbol_clock_epoch = 1U; break;   /* a matcher moved the epoch since the last symbol */
            case 7: state->carrier_seq = 1U; break;          /* a carrier boundary not seen by the seam yet */
            case 8: opts->iq_replay_center_freq = 1U; break; /* a replay centre change */
            case 9: state->input_interrupted = 1; break;     /* a read a queued command cut */
            case 10:
                seam->raw_count = 250;
                seam->raw_since_change = 250;
                break;                                        /* too little history */
            case 11: state->input_interrupt_seq++; break;     /* an interruption the engine took up since */
            case 12: opts->pulse_digi_rate_in = 48500; break; /* 48.5 kHz: 10 samples a symbol only rounded */
            default: state->symbolCenter = SPS - 1; break;    /* the last window's samples are not in yet */
        }
        if (dsd_symbol_reread_ysf_word(opts, state, state->lastsynctype, FUSION_SYNC_DIBITS, 0, got)
            != DSD_YSF_REREAD_NONE) {
            DSD_FPRINTF(stderr, "re-read declines, case %d: read\n", k);
        }
        assert(dsd_symbol_reread_ysf_word(opts, state, state->lastsynctype, FUSION_SYNC_DIBITS, 0, got)
               == DSD_YSF_REREAD_NONE);
        assert(DSD_STATE_EXT_GET_AS(dsd_symbol_anchor, state, DSD_STATE_EXT_DSP_SYMBOL_ANCHOR) == NULL);
        opts->iq_replay_center_freq = 0U;
        opts->pulse_digi_rate_in = 0;
        free_state(state);
    }
    free(opts);
}

/* A word read into a recording is re-read only when the YSF frame before it armed that recording and the word is its
   first 20 symbols, while the hunt still names YSF. Another arm, an M17 preamble's hold, a lapse, a word named, a later
   word or another protocol's sync leave it to the hunt. The re-read touches none of the recording's state. */
static void
test_reread_recorded_word_provenance(void) {
    dsd_opts* opts = reread_opts();
    float got[YSF_WORD];
    for (int k = 0; k < 9; k++) {
        const seam_case c = {1.0, 1.0, DMR_DELAY, 0.0, 0};
        dsd_state* state = seam_state(&c);
        dsd_symbol_arm_hunt_sync_anchor(state); /* the YSF frame's end: lastsynctype is YSF */
        dsd_symbol_anchor* anchor = DSD_STATE_EXT_GET_AS(dsd_symbol_anchor, state, DSD_STATE_EXT_DSP_SYMBOL_ANCHOR);
        int want = DSD_YSF_REREAD_RECORDED;
        switch (k) {
            case 0: feed_flat(state, YSF_WORD); break;
            case 1:
                feed_flat(state, YSF_WORD + 1);
                want = DSD_YSF_REREAD_NONE;
                break; /* not the frame's next word */
            case 2:
                feed_flat(state, YSF_WORD - 1);
                want = DSD_YSF_REREAD_NONE;
                break;
            case 3:
                dsd_symbol_arm_sync_anchor(state);
                feed_flat(state, YSF_WORD);
                want = DSD_YSF_REREAD_NONE;
                break;
            case 4:
                dsd_symbol_hold_sync_anchor(state);
                feed_flat(state, YSF_WORD);
                want = DSD_YSF_REREAD_NONE;
                break;
            case 5: /* the recording lapsed and the hunt re-armed nothing: the next word is an acquiring one */
                feed_flat(state, 70);
                want = DSD_YSF_REREAD_ACQUIRING;
                break;
            case 6: /* the hunt took another protocol's sync during the recording */
                feed_flat(state, YSF_WORD);
                state->lastsynctype = DSD_SYNC_NXDN_POS;
                want = DSD_YSF_REREAD_NONE;
                break;
            case 7: /* another protocol's frame armed it */
                state->lastsynctype = DSD_SYNC_NXDN_POS;
                dsd_symbol_arm_hunt_sync_anchor(state);
                state->lastsynctype = DSD_SYNC_YSF_POS;
                feed_flat(state, YSF_WORD);
                want = DSD_YSF_REREAD_NONE;
                break;
            default: /* the hold ended when the hunt named another family, even back on YSF now */
                feed_flat(state, 5);
                (void)dsd_symbol_anchor_holds_grid(anchor, DSD_SYNC_DMR_BS_VOICE_POS);
                feed_flat(state, YSF_WORD - 5);
                want = DSD_YSF_REREAD_NONE;
                break;
        }
        const int recording = dsd_symbol_anchor_recording(anchor);
        const int got_kind = dsd_symbol_reread_ysf_word(opts, state, state->lastsynctype, FUSION_SYNC_DIBITS, 0, got);
        if (got_kind != want) {
            DSD_FPRINTF(stderr, "re-read of a recorded word, case %d: %d, want %d\n", k, got_kind, want);
        }
        assert(got_kind == want);
        assert(dsd_symbol_anchor_recording(anchor) == recording);
        assert(!dsd_symbol_anchor_test_placed(state));
        free_state(state);
    }
    free(opts);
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
    test_reread_matches_the_live_filter();
    test_reread_declines();
    test_reread_recorded_word_provenance();
    DSD_FPRINTF(stderr, "symbol anchor, YSF hunt word: OK\n");
    return 0;
}
