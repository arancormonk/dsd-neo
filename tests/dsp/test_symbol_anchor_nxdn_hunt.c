// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * The NXDN48 frame sync word the hunt reads with no recording armed (src/dsp/symbol_anchor.c, issue #1055): measured
 * on the matched-filter seam's raw history, so the frame behind it is read on a measured grid rather than where the
 * hunt's 2400 symbol/s crossing bands left it. The move is a ticket the frame settles once its LICH is read: given back
 * when the LICH disproves the word, and reported as read on the moved grid when it was read whole there. Every other
 * NXDN word (NXDN96, NXDN48 at 10 samples a symbol or fewer, a rate that is not the span times 2400, symbol replay, a
 * recording armed) keeps the path it had.
 */

#include <assert.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/sync_patterns.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/dsp/frame_sync.h>
#include <dsd-neo/dsp/sps_filters.h>
#include <dsd-neo/dsp/symbol_anchor.h>
#include <dsd-neo/runtime/rtl_stream_metrics_hooks.h>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "symbol_anchor_internal.h"

#define TEST_PI    3.14159265358979323846
#define SPS        20 /* NXDN48 at 48 kHz */
#define FSW_LEN    DSD_SYMBOL_ANCHOR_NXDN_FSW_SYMBOLS
#define LICH_LEN   DSD_SYMBOL_ANCHOR_NXDN_LICH_SYMBOLS
#define HUNT_LEAD  30
#define HUNT_AFTER 6
#define TOTAL_SYMS (HUNT_LEAD + FSW_LEN + HUNT_AFTER)
#define REC_LEAD   2 /* symbols a recording armed before the word holds ahead of its first */

/* The NXDN filter's group delay: 80 samples at 20 a symbol, four symbols at every span. */
static int
nxdn_delay(int sps) {
    return 4 * sps;
}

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

/* The symbols around the word, and the noise on it, are drawn afresh for every word from this seed. The reading
   depends on the symbols around the word, whose pulses reach into it: on these raised-cosine pulses it reads, the same
   at every offset, from about a tenth of a sample low to nine tenths high at 20 samples a symbol, depending on them.
   These read 0.15 high at 20 a symbol (0.11 at 15, 0.22 at 30, 0.29 at 40), so each word below moves its offset to the
   nearest sample, and the values near a line are chosen clear of it. */
#define WORD_SEED 0x4A8BE9229ED9BA3AULL

static uint64_t g_rng = WORD_SEED;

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
nxdn_word(double polarity) {
    return polarity < 0.0 ? INV_NXDN_FSW_DIBITS : NXDN_FSW_DIBITS;
}

/* ------------------------------------------------------------------ the stream the word was read from */

/* Where and how the hunt read the word, and the input it came from. */
typedef struct {
    int sps;
    int input;    /* dsd_audio_in_type */
    int rate_hz;  /* the input's rate: wav_sample_rate, pulse_digi_rate_in or the radio's output rate */
    int variants; /* 48 or 96: that NXDN variant alone enabled; 0 both, the hunt profile then decides */
    int hunt_idx; /* dsd_state::sps_hunt_idx */
    int replay;   /* dsd_matched_filter_seam::replay */
    int steady;   /* dsd_matched_filter_seam::steady_clock */
    double offset;
    int c4fm; /* C4FM slicing (dsd_state::rf_mod 0); GFSK, NXDN48's own (rf_mod 2), otherwise */
} word_env;

/* NXDN48 alone, from a WAV file whose rate is exactly @p sps times 2400: the word is measured. */
static word_env
base_env(int sps, double offset) {
    word_env env;
    DSD_MEMSET(&env, 0, sizeof(env));
    env.sps = sps;
    env.input = AUDIO_IN_WAV;
    env.rate_hz = sps * 2400;
    env.variants = 48;
    env.offset = offset;
    return env;
}

static unsigned int g_rtl_rate_hz;

static unsigned int
fake_rtl_output_rate_hz(void) {
    return g_rtl_rate_hz;
}

/* The options @p env names. The radio's rate comes from the RTL stream hook, installed only for an RTL input. */
static dsd_opts*
env_opts(const word_env* env) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    assert(opts != NULL);
    opts->audio_in_type = (dsd_audio_in_type)env->input;
    opts->frame_nxdn48 = env->variants != 96;
    opts->frame_nxdn96 = env->variants != 48;
    if (env->input == AUDIO_IN_PULSE) {
        opts->pulse_digi_rate_in = env->rate_hz;
    } else {
        opts->wav_sample_rate = env->rate_hz;
    }
    dsd_rtl_stream_metrics_hooks_set(NULL);
    if (env->input == AUDIO_IN_RTL && env->rate_hz > 0) {
        dsd_rtl_stream_metrics_hooks hooks;
        DSD_MEMSET(&hooks, 0, sizeof(hooks));
        g_rtl_rate_hz = (unsigned int)env->rate_hz;
        hooks.output_rate_hz = fake_rtl_output_rate_hz;
        dsd_rtl_stream_metrics_hooks_set(&hooks);
    }
    return opts;
}

/* The symbols around the word and how they sit against the grid: the grid's centre sample in symbol k is
   k * sps + centre, and the symbols' own centres lie @c offset samples after it. */
typedef struct {
    char dibits[TOTAL_SYMS];
    int sps;
    int centre;
    double offset;
    double polarity;
} synth;

/* The waveform the grid reads (the content, one filter delay behind the raw stream) at sample @p n. The positive
   word's waveform times the polarity: an inverted signal sends the inverted word. */
static double
content_at(const synth* s, double n) {
    double v = 0.0;
    for (int k = 0; k < TOTAL_SYMS; k++) {
        const double at = (double)((k * s->sps) + s->centre) + s->offset;
        v += level_for(s->dibits[k]) * rc_pulse((n - at) / (double)s->sps);
    }
    return s->polarity * v;
}

/* The seam as the grid left it after reading the word's last symbol (the clock on the symbol after): @c HUNT_LEAD
   symbols, the word, and the symbols after it whose pulses reach back. The grid read through a filter of @p delay
   samples, so the raw stream runs that far ahead of it. @p out (may be NULL) receives the symbols. */
static dsd_state*
seam_state(const word_env* env, double polarity, int delay, double noise_amp, synth* out) {
    synth s;
    g_rng = WORD_SEED;
    s.sps = env->sps;
    s.centre = (env->sps - 1) / 2;
    s.offset = env->offset;
    s.polarity = polarity;
    for (int k = 0; k < TOTAL_SYMS; k++) {
        const int w = k - HUNT_LEAD;
        s.dibits[k] = (w >= 0 && w < FSW_LEN) ? NXDN_FSW_DIBITS[w] : random_dibit();
    }
    dsd_state* state = calloc(1, sizeof(*state));
    assert(state != NULL);
    state->samplesPerSymbol = env->sps;
    state->symbolCenter = s.centre;
    state->rf_mod = env->c4fm ? 0 : 2;
    state->sps_hunt_idx = env->hunt_idx;
    state->synctype = polarity < 0.0 ? DSD_SYNC_NXDN_NEG : DSD_SYNC_NXDN_POS;
    state->lastsynctype = state->synctype;
    state->symbol_clock = (uint64_t)(HUNT_LEAD + FSW_LEN);
    dsd_matched_filter_seam* seam = &state->matched_filter;
    seam->kind = delay > 0 ? DSD_SPS_FILTER_NXDN : DSD_SPS_FILTER_NONE;
    seam->sps = env->sps;
    seam->delay = delay;
    seam->replay = env->replay;
    seam->steady_clock = (uint64_t)env->steady;
    const int samples = (HUNT_LEAD + FSW_LEN) * env->sps;
    assert(samples <= DSD_MATCHED_FILTER_HISTORY);
    for (int n = 0; n < samples; n++) {
        seam->raw[seam->raw_head] = (float)(content_at(&s, (double)(n + delay)) + (noise_amp * noise()));
        seam->raw_head = (seam->raw_head + 1) % DSD_MATCHED_FILTER_HISTORY;
        seam->raw_count += seam->raw_count < DSD_MATCHED_FILTER_HISTORY;
        seam->raw_since_change += seam->raw_since_change < DSD_MATCHED_FILTER_HISTORY;
    }
    if (out != NULL) {
        *out = s;
    }
    return state;
}

static dsd_symbol_anchor*
anchor_of(const dsd_state* state) {
    return DSD_STATE_EXT_GET_AS(dsd_symbol_anchor, state, DSD_STATE_EXT_DSP_SYMBOL_ANCHOR);
}

static void
free_state(dsd_state* state) {
    dsd_state_ext_free_all(state);
    free(state);
}

/* ------------------------------------------------------------------ naming the word */

typedef struct {
    int allocated;   /* the word allocated the anchor */
    int ticket;      /* the ticket after the word: 0 none, 1 queued, 2 taken */
    int ticket_move; /* the move the ticket holds */
    int from_raw;    /* the queued move was measured on the raw history */
    int slip;        /* the move the grid takes at the next symbol */
    int after_take;  /* the ticket once the grid took the move */
} word_result;

/* Names the word as nxdn_frame.c does (the whole FSW in the signal's polarity), then takes the move the next symbol
   would take, on the stream it was measured on. */
static word_result
note_nxdn(const dsd_opts* opts, dsd_state* state, double polarity) {
    word_result r;
    DSD_MEMSET(&r, 0, sizeof(r));
    dsd_symbol_note_nxdn_sync_anchor(opts, state, nxdn_word(polarity));
    dsd_symbol_anchor* anchor = anchor_of(state);
    r.allocated = anchor != NULL;
    r.ticket = dsd_symbol_anchor_test_nxdn_move(state, &r.ticket_move);
    r.from_raw = dsd_symbol_anchor_slip_from_raw(anchor);
    r.slip = anchor != NULL ? dsd_symbol_anchor_take_slip(anchor, state) : 0;
    r.after_take = dsd_symbol_anchor_test_nxdn_move(state, NULL);
    return r;
}

/* The word of @p env read at @p polarity through a filter of @p delay samples on noise of @p noise_amp. */
static word_result
run_word(const word_env* env, double polarity, int delay, double noise_amp) {
    dsd_opts* opts = env_opts(env);
    dsd_state* state = seam_state(env, polarity, delay, noise_amp, NULL);
    const word_result r = note_nxdn(opts, state, polarity);
    free_state(state);
    free(opts);
    dsd_rtl_stream_metrics_hooks_set(NULL);
    return r;
}

/* A move queued as a raw-history slip, held by a ticket with the same move, which the grid's taking marks taken; or,
   for @p want 0, nothing queued, no ticket, and no anchor allocated for it. */
static void
check_move(const word_result* r, int want, const char* what, double offset) {
    if (r->slip != want) {
        DSD_FPRINTF(stderr, "NXDN hunt word, %s, offset %.2f: moved %d, want %d\n", what, offset, r->slip, want);
    }
    assert(r->slip == want);
    if (want == 0) {
        assert(!r->from_raw);
        assert(r->ticket == 0 && r->after_take == 0);
        assert(!r->allocated);
        return;
    }
    assert(r->from_raw);
    assert(r->ticket == 1 && r->ticket_move == want);
    assert(r->after_take == 2);
}

/* ------------------------------------------------------------------ the move */

/* The word that acquires a transmission at 20 samples a symbol, a third of a symbol or so off the grid where the
   crossing bands leave it: read unfiltered or through the NXDN filter (delay 80), either polarity, on noise of up to a
   twelfth of an outer level. The move is the word's offset to the nearest sample, queued as a raw-history slip with a
   ticket for the frame to settle. On main the word moved nothing. */
static void
test_word_moves_the_grid(void) {
    static const int k_offsets[] = {3, 6, 8, -3, -6, -8};
    const int delays[] = {0, nxdn_delay(SPS)};
    for (size_t d = 0; d < sizeof(delays) / sizeof(delays[0]); d++) {
        for (size_t o = 0; o < sizeof(k_offsets) / sizeof(k_offsets[0]); o++) {
            for (int polarity = -1; polarity <= 1; polarity += 2) {
                const word_env env = base_env(SPS, (double)k_offsets[o]);
                const word_result r = run_word(&env, (double)polarity, delays[d], 0.5);
                check_move(&r, k_offsets[o], polarity < 0 ? "20 sps, inverted" : "20 sps", env.offset);
            }
        }
    }
}

/* A move is at most the measurement's reach, sps / 2 - 1 (9 at 20): the locator's coarse search runs that far either
   way and its fine fit one sample more, so a word ten samples off measures about ten and moves nine, and one past half
   a symbol (twelve) is read at the edge of the reach and moves nine too. */
static void
test_move_is_capped_at_the_reach(void) {
    static const double k_offsets[] = {10.0, -10.0, 12.0, -12.0};
    const int delays[] = {0, nxdn_delay(SPS)};
    for (size_t d = 0; d < sizeof(delays) / sizeof(delays[0]); d++) {
        for (size_t o = 0; o < sizeof(k_offsets) / sizeof(k_offsets[0]); o++) {
            const word_env env = base_env(SPS, k_offsets[o]);
            const word_result r = run_word(&env, 1.0, delays[d], 0.0);
            check_move(&r, k_offsets[o] < 0.0 ? -9 : 9, "20 sps, capped", env.offset);
        }
    }
}

/* The grid moves only when the word sits an eighth of a symbol off or more (2.5 samples at 20): below that a frame
   reads as well as on the grid, so a move there only adds the reading's noise. Inside the dead zone nothing is queued
   and nothing allocated. The words read 0.15 high (WORD_SEED), so these read +-1.85..2.15 inside and +-2.75 outside,
   clear of the line either way. */
static void
test_dead_zone_is_an_eighth_of_a_symbol(void) {
    for (int sign = -1; sign <= 1; sign += 2) {
        const word_env within = base_env(SPS, 2.0 * sign);
        word_result r = run_word(&within, 1.0, 0, 0.0);
        check_move(&r, 0, "20 sps, dead zone", within.offset);
        const word_env beyond = base_env(SPS, sign > 0 ? 2.6 : -2.9);
        r = run_word(&beyond, 1.0, 0, 0.0);
        check_move(&r, 3 * sign, "20 sps, past the dead zone", beyond.offset);
    }
}

/* The other spans the measurement runs at, each at its exact rate: 30 (72 kHz) and 40 (96 kHz) samples a symbol. A
   word about a quarter symbol off moves, either polarity, unfiltered or through a filter four symbols long; the dead
   zone is an eighth of the span there (3.75, 5 samples), not a fixed count of samples: inside it the words read 3.2 and
   4.5, outside -4.2 and -5.7. */
static void
test_other_spans(void) {
    static const struct {
        int sps;
        double quarter; /* about a quarter symbol: moves */
        double inside;  /* inside an eighth: moves nothing */
        double outside; /* just past an eighth: moves */
        int outside_move;
    } k_spans[] = {
        {30, 7.0, 3.0, 4.4, 4},
        {40, 10.0, 4.2, 6.0, 6},
    };

    for (size_t s = 0; s < sizeof(k_spans) / sizeof(k_spans[0]); s++) {
        const int sps = k_spans[s].sps;
        for (int polarity = -1; polarity <= 1; polarity += 2) {
            for (int filtered = 0; filtered <= 1; filtered++) {
                const word_env env = base_env(sps, k_spans[s].quarter * polarity);
                const word_result r = run_word(&env, (double)polarity, filtered ? nxdn_delay(sps) : 0, 0.5);
                check_move(&r, (int)k_spans[s].quarter * polarity, "other span, quarter", env.offset);
            }
        }
        const word_env inside = base_env(sps, k_spans[s].inside);
        word_result r = run_word(&inside, 1.0, 0, 0.0);
        check_move(&r, 0, "other span, dead zone", inside.offset);
        const word_env outside = base_env(sps, -k_spans[s].outside);
        r = run_word(&outside, 1.0, 0, 0.0);
        check_move(&r, -k_spans[s].outside_move, "other span, past the dead zone", outside.offset);
    }
}

/* Every input whose rate is known exactly measures the word: a PCM input at its rate (file, stdin, UDP, TCP, the live
   Pulse stream) and the radio at its FSK output rate; and with both NXDN variants enabled, the hunt's 2400 symbol/s
   profile makes it NXDN48. */
static void
test_rate_sources_that_measure(void) {
    static const int k_inputs[] = {
        AUDIO_IN_WAV, AUDIO_IN_STDIN, AUDIO_IN_UDP, AUDIO_IN_TCP, AUDIO_IN_PULSE, AUDIO_IN_RTL,
    };
    for (size_t i = 0; i < sizeof(k_inputs) / sizeof(k_inputs[0]); i++) {
        word_env env = base_env(SPS, 6.0);
        env.input = k_inputs[i];
        const word_result r = run_word(&env, 1.0, 0, 0.0);
        check_move(&r, 6, "input with an exact rate", env.offset);
    }
    word_env both = base_env(SPS, 6.0);
    both.variants = 0;
    both.hunt_idx = DSD_FRAME_SYNC_SPS_PROFILE_2400_4;
    const word_result r = run_word(&both, 1.0, 0, 0.0);
    check_move(&r, 6, "both variants, 2400 profile", both.offset);
}

/* ------------------------------------------------------------------ the words that keep the hunt's grid */

/* The word is measured only on NXDN48 sliced as GFSK at 20, 30 or 40 samples a symbol whose stream rate is exactly
   the span times 2400, on samples the grid took live at one span since before the word. Everything else keeps the
   hunt's grid, as on main, and allocates nothing: C4FM slicing (its in-frame clip keeps the rails the FSW set), NXDN96
   (alone, or the hunt's 4800 symbol/s profile with both enabled) at 20 and at 10, NXDN48 at 10 (24 kHz, where the 4800
   symbol/s rules run), the spans between those measured (14, 15, 25), a span past 40, a rate that only rounds to the
   span (48,001 Hz; a 44.1 kHz WAV at 18), symbol replay, the radio with no known rate or one off the span, a hand-back
   still being read, and a span change inside the word. Each would move the word some samples were its rule gone. */
static void
test_word_declines(void) {
    static const struct {
        const char* what;
        word_env env; /* sps, input, rate_hz, variants, hunt_idx, replay, steady, offset, c4fm */
    } k_cases[] = {
        {"NXDN96 at 20", {SPS, AUDIO_IN_WAV, 48000, 96, 0, 0, 0, 6.0, 0}},
        {"both variants, 4800 profile", {SPS, AUDIO_IN_WAV, 48000, 0, DSD_FRAME_SYNC_SPS_PROFILE_4800_4, 0, 0, 6.0, 0}},
        /* 24 kHz: a WAV at that rate is upsampled to 48 kHz, so the live Pulse stream gives the span its exact rate. */
        {"NXDN96 at 10", {10, AUDIO_IN_PULSE, 24000, 96, 0, 0, 0, 3.0, 0}},
        {"NXDN48 at 10", {10, AUDIO_IN_PULSE, 24000, 48, 0, 0, 0, 3.0, 0}},
        {"NXDN48 at 48", {48, AUDIO_IN_WAV, 115200, 48, 0, 0, 0, 6.0, 0}},
        /* Between the spans it was measured at, the slicer's window centre is a larger share of the dead zone. */
        {"NXDN48 at 14", {14, AUDIO_IN_WAV, 33600, 48, 0, 0, 0, 4.0, 0}},
        {"NXDN48 at 15", {15, AUDIO_IN_WAV, 36000, 48, 0, 0, 0, 4.0, 0}},
        {"NXDN48 at 25", {25, AUDIO_IN_WAV, 60000, 48, 0, 0, 0, 6.0, 0}},
        {"48001 Hz", {SPS, AUDIO_IN_WAV, 48001, 48, 0, 0, 0, 6.0, 0}},
        {"44.1 kHz at 18", {18, AUDIO_IN_WAV, 44100, 48, 0, 0, 0, 6.0, 0}},
        {"symbol replay (bin)", {SPS, AUDIO_IN_SYMBOL_BIN, 48000, 48, 0, 0, 0, 6.0, 0}},
        {"symbol replay (float)", {SPS, AUDIO_IN_SYMBOL_FLT, 48000, 48, 0, 0, 0, 6.0, 0}},
        {"radio, no rate", {SPS, AUDIO_IN_RTL, 0, 48, 0, 0, 0, 6.0, 0}},
        {"radio at 48001 Hz", {SPS, AUDIO_IN_RTL, 48001, 48, 0, 0, 0, 6.0, 0}},
        {"seam replay", {SPS, AUDIO_IN_WAV, 48000, 48, 0, 3, 0, 6.0, 0}},
        {"span change inside the word", {SPS, AUDIO_IN_WAV, 48000, 48, 0, 0, HUNT_LEAD + 2, 6.0, 0}},
        {"C4FM slicing", {SPS, AUDIO_IN_WAV, 48000, 48, 0, 0, 0, 6.0, 1}},
    };

    for (size_t i = 0; i < sizeof(k_cases) / sizeof(k_cases[0]); i++) {
        const word_result r = run_word(&k_cases[i].env, 1.0, 0, 0.0);
        check_move(&r, 0, k_cases[i].what, k_cases[i].env.offset);
    }
    /* The control: a span change before the word is no part of it. */
    word_env before = base_env(SPS, 6.0);
    before.steady = HUNT_LEAD - 12;
    const word_result r = run_word(&before, 1.0, 0, 0.0);
    check_move(&r, 6, "span change before the word", before.offset);
}

/* Pushes the content of symbols @p first .. @p last into the recording, centres flagged, as the grid reads them. */
static void
record_symbols(dsd_symbol_anchor* anchor, const synth* s, int first, int last) {
    for (int k = first; k <= last; k++) {
        for (int i = 0; i < s->sps; i++) {
            const int n = (k * s->sps) + i;
            dsd_symbol_anchor_push_sample(anchor, (float)content_at(s, (double)n), i == s->centre);
        }
        dsd_symbol_anchor_end_symbol(anchor, s->sps);
    }
}

/* A recording armed ahead of the word (the hunt arm a frame read whole leaves) holds the word's samples: the word is
   named to it from its second symbol and measured on its recorded centres after one symbol of look-ahead, exactly as
   dsd_symbol_note_sync_anchor() names it, with the recorded path's cap (two samples off the radio) and no ticket, even
   though the seam's raw history would have measured it six samples off. */
static void
armed_word(int via_nxdn, int* out_slip, int* out_placed) {
    const word_env env = base_env(SPS, 6.0);
    dsd_opts* opts = env_opts(&env);
    synth s;
    dsd_state* state = seam_state(&env, 1.0, 0, 0.0, &s);
    dsd_symbol_arm_hunt_sync_anchor(state);
    dsd_symbol_anchor* anchor = anchor_of(state);
    assert(anchor != NULL);
    record_symbols(anchor, &s, HUNT_LEAD - REC_LEAD, HUNT_LEAD + FSW_LEN - 1);
    if (via_nxdn) {
        dsd_symbol_note_nxdn_sync_anchor(opts, state, NXDN_FSW_DIBITS);
    } else {
        dsd_symbol_note_sync_anchor(state, &NXDN_FSW_DIBITS[1], FSW_LEN - 1);
    }
    assert(dsd_symbol_anchor_test_nxdn_move(state, NULL) == 0);
    assert(!dsd_symbol_anchor_slip_from_raw(anchor));
    assert(dsd_symbol_anchor_recording(anchor)); /* named and pending: it waits for its look-ahead */
    record_symbols(anchor, &s, HUNT_LEAD + FSW_LEN, HUNT_LEAD + FSW_LEN);
    assert(!dsd_symbol_anchor_recording(anchor));
    *out_placed = dsd_symbol_anchor_test_placed(state);
    assert(!dsd_symbol_anchor_slip_from_raw(anchor));
    *out_slip = dsd_symbol_anchor_take_slip(anchor, state);
    free_state(state);
    free(opts);
}

static void
test_armed_word_takes_the_recorded_path(void) {
    int nxdn_slip = 0;
    int nxdn_placed = 0;
    armed_word(1, &nxdn_slip, &nxdn_placed);
    int plain_slip = 0;
    int plain_placed = 0;
    armed_word(0, &plain_slip, &plain_placed);
    assert(nxdn_placed && plain_placed);
    assert(nxdn_slip == 2 && plain_slip == 2);
}

/* ------------------------------------------------------------------ settling the ticket */

/* A word six samples off at 20 a symbol, its move queued with a ticket. */
static dsd_state*
queued_state(dsd_opts** out_opts) {
    const word_env env = base_env(SPS, 6.0);
    *out_opts = env_opts(&env);
    dsd_state* state = seam_state(&env, 1.0, 0, 0.0, NULL);
    dsd_symbol_note_nxdn_sync_anchor(*out_opts, state, NXDN_FSW_DIBITS);
    int move = 0;
    assert(dsd_symbol_anchor_test_nxdn_move(state, &move) == 1 && move == 6);
    return state;
}

/* The same, with the move taken by the grid at the LICH's first symbol. */
static dsd_state*
taken_state(dsd_opts** out_opts) {
    dsd_state* state = queued_state(out_opts);
    assert(dsd_symbol_anchor_take_slip(anchor_of(state), state) == 6);
    assert(dsd_symbol_anchor_test_nxdn_move(state, NULL) == 2);
    return state;
}

static void
free_both(dsd_state* state, dsd_opts* opts) {
    free_state(state);
    free(opts);
}

/* The history the LICH's symbols are committed into: static, since the state keeps a pointer to it. */
static float g_lich_history[LICH_LEN];

/* The LICH's eight symbols committed after the symbol clock stood at @p from, into a history that holds them. */
static void
commit_lich(dsd_state* state, uint64_t from) {
    DSD_MEMSET(g_lich_history, 0, sizeof g_lich_history);
    state->symbol_clock = from + LICH_LEN;
    state->symbol_history = g_lich_history;
    state->symbol_history_count = LICH_LEN;
}

/* A LICH that fails with the move still queued (the frame read it before the grid took it): the move is cancelled, and
   a LICH that passes with it still queued says the LICH was not read on the moved grid, even with every other
   condition holding (the clock eight past the ticket's taken clock, which no take set). Either way the ticket ends. */
static void
test_settle_a_queued_move(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = queued_state(&opts);
    assert(dsd_symbol_settle_nxdn_sync_anchor(state, 0) == 0);
    assert(!dsd_symbol_anchor_slip_from_raw(anchor_of(state)));
    assert(dsd_symbol_anchor_take_slip(anchor_of(state), state) == 0);
    assert(dsd_symbol_anchor_test_nxdn_move(state, NULL) == 0);
    free_both(state, opts);

    state = queued_state(&opts);
    commit_lich(state, 0);
    assert(dsd_symbol_settle_nxdn_sync_anchor(state, 1) == 0);
    assert(dsd_symbol_anchor_test_nxdn_move(state, NULL) == 0);
    /* Cancelled whatever the LICH said: the frame was not read on it, and nothing takes it after the LICH. */
    assert(dsd_symbol_anchor_take_slip(anchor_of(state), state) == 0);
    free_both(state, opts);
}

/* A LICH that fails after the grid took the move: the word was no FSW of the frame followed, and the grid goes back
   where the hunt had it at the next symbol, as a raw-history slip on the same stream. */
static void
test_settle_gives_a_taken_move_back(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = taken_state(&opts);
    assert(dsd_symbol_settle_nxdn_sync_anchor(state, 0) == 0);
    assert(dsd_symbol_anchor_test_nxdn_move(state, NULL) == 0);
    assert(dsd_symbol_anchor_slip_from_raw(anchor_of(state)));
    assert(dsd_symbol_anchor_take_slip(anchor_of(state), state) == -6);
    free_both(state, opts);
}

/* Changes the stream the move was measured on: 1 the clock epoch (a flush, a retune), 2 the carrier, 3 an input
   interruption the engine took up, 4 one standing, 5 the span. */
static void
change_stream(dsd_state* state, int how) {
    switch (how) {
        case 1: state->symbol_clock_epoch++; break;
        case 2: state->carrier_seq++; break;
        case 3: state->input_interrupt_seq++; break;
        case 4: state->input_interrupted = 1; break;
        default: state->samplesPerSymbol = SPS + 1; break;
    }
}

/* After a stream change the samples ahead are not the ones the move was measured for: a failed LICH gives back
   nothing, and a passed one was not read on the moved grid. */
static void
test_settle_after_a_stream_change(void) {
    for (int how = 1; how <= 5; how++) {
        dsd_opts* opts = NULL;
        dsd_state* state = taken_state(&opts);
        change_stream(state, how);
        assert(dsd_symbol_settle_nxdn_sync_anchor(state, 0) == 0);
        assert(!dsd_symbol_anchor_slip_from_raw(anchor_of(state)));
        assert(dsd_symbol_anchor_test_nxdn_move(state, NULL) == 0);
        free_both(state, opts);

        state = taken_state(&opts);
        commit_lich(state, state->symbol_clock);
        change_stream(state, how);
        assert(dsd_symbol_settle_nxdn_sync_anchor(state, 1) == 0);
        free_both(state, opts);
    }
}

/* A LICH that passed was read whole on the moved grid only when the grid took the move at its first symbol and exactly
   its eight symbols were committed since, none of them cut short (no input fallback pending), with a history holding
   them: the frame then sets the slicer from them. Each condition, broken alone, says no; and the ticket ends. */
static void
test_settle_reports_a_lich_read_on_the_moved_grid(void) {
    for (int broken = 0; broken <= 5; broken++) {
        dsd_opts* opts = NULL;
        dsd_state* state = taken_state(&opts);
        commit_lich(state, state->symbol_clock);
        switch (broken) {
            case 1: state->symbol_clock--; break;
            case 2: state->symbol_clock++; break;
            case 3: state->input_fallback_pending = 1; break;
            case 4: state->symbol_history = NULL; break;
            case 5: state->symbol_history_count = LICH_LEN - 1; break;
            default: break;
        }
        assert(dsd_symbol_settle_nxdn_sync_anchor(state, 1) == (broken == 0));
        assert(dsd_symbol_anchor_test_nxdn_move(state, NULL) == 0);
        assert(dsd_symbol_settle_nxdn_sync_anchor(state, 1) == 0); /* settled once */
        free_both(state, opts);
    }
}

/* With no ticket, settling does nothing: on a state with no anchor (a word inside the dead zone allocates none), and
   after a ticket was settled (a failed LICH then gives no move back). */
static void
test_settle_without_a_ticket(void) {
    dsd_state* bare = calloc(1, sizeof(*bare));
    assert(bare != NULL);
    assert(dsd_symbol_settle_nxdn_sync_anchor(bare, 0) == 0);
    assert(dsd_symbol_settle_nxdn_sync_anchor(bare, 1) == 0);
    assert(anchor_of(bare) == NULL);
    free_state(bare);

    dsd_opts* opts = NULL;
    dsd_state* state = taken_state(&opts);
    commit_lich(state, state->symbol_clock);
    assert(dsd_symbol_settle_nxdn_sync_anchor(state, 1) == 1);
    assert(dsd_symbol_settle_nxdn_sync_anchor(state, 0) == 0);
    assert(!dsd_symbol_anchor_slip_from_raw(anchor_of(state)));
    free_both(state, opts);
}

/* The ticket is the word's move and nothing else's: the grid taking it on a changed stream drops it, as does another
   move replacing it before it is taken, a give-back inside the symbol that took it, an anchor reset, a frame's
   recording armed, and a filter switch whose owed samples the seam could not cover. A covered switch keeps it: the seam
   keeps the content position the move was measured on. */
static void
test_ticket_ends_with_anything_else(void) {
    for (int k = 0; k < 8; k++) {
        dsd_opts* opts = NULL;
        dsd_state* state = k < 2 ? queued_state(&opts) : taken_state(&opts);
        dsd_symbol_anchor* anchor = anchor_of(state);
        int want = 0;
        switch (k) {
            case 0:
                state->symbol_clock_epoch++;
                assert(dsd_symbol_anchor_take_slip(anchor, state) == 0);
                break;
            case 1:
                dsd_symbol_anchor_test_queue_raw_slip(state, 5, 1);
                assert(dsd_symbol_anchor_take_slip(anchor, state) == 5);
                break;
            case 2: dsd_symbol_anchor_raw_move_given_back(anchor); break;
            case 3: dsd_symbol_anchor_reset(state); break;
            case 4: dsd_symbol_arm_sync_anchor(state); break;
            case 5: dsd_symbol_anchor_filter_switched(state, 0); break;
            case 6: dsd_symbol_anchor_span_changed(state); break; /* the span may come back before the settle */
            default:
                dsd_symbol_anchor_filter_switched(state, 1);
                want = 2;
                break;
        }
        assert(dsd_symbol_anchor_test_nxdn_move(state, NULL) == want);
        free_both(state, opts);
    }
}

int
main(void) {
    test_word_moves_the_grid();
    test_move_is_capped_at_the_reach();
    test_dead_zone_is_an_eighth_of_a_symbol();
    test_other_spans();
    test_rate_sources_that_measure();
    test_word_declines();
    test_armed_word_takes_the_recorded_path();
    test_settle_a_queued_move();
    test_settle_gives_a_taken_move_back();
    test_settle_after_a_stream_change();
    test_settle_reports_a_lich_read_on_the_moved_grid();
    test_settle_without_a_ticket();
    test_ticket_ends_with_anything_else();
    DSD_FPRINTF(stderr, "symbol anchor, NXDN hunt word: OK\n");
    return 0;
}
