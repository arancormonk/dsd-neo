// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The YSF frame sync's tolerant match and warm-start choice (issue #1056).
 *
 * A YSF transmission opens on its header frame's sync word with no preamble. Over a gap with no carrier the hunt's grid
 * sits wherever the noise left it, and the crossing loop walks it in a sample a symbol while it reads that word: an
 * outer symbol read on the slope beside it can come out with the wrong sign (the header is lost), or every sign survives but the levels the warm start
 * fits are distorted (the header frame is read against those rails and loses its callsigns).
 *
 * The word helpers (src/dsp/frame_sync_ysf_word.c) are checked directly: the four-level gate a re-read must pass, on
 * clean words, on near misses, on noise windows that passed the signs alone, and on random magnitudes; the rule that
 * lets a re-read calibrate the slicer for an exact word. The matcher is driven through the real frame sync
 * (dsd_frame_sync_test_try_protocol_matches()) with a word laid on the matched-filter seam's raw history: a tolerant
 * accept, noise refused, an exact NXDN word that wins, the exact slot's eligibility, the bookkeeping of the accept.
 */

#include <assert.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/sync_patterns.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/dsp/frame_sync.h>
#include <dsd-neo/dsp/symbol_anchor.h>
#include <dsd-neo/dsp/sync_calibration.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/frame_sync_hooks.h>
#include <dsd-neo/runtime/rtl_stream_metrics_hooks.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_ext.h"
#include "dsd-neo/core/state_fwd.h"
#include "frame_sync_dibit_stubs.h"
#include "frame_sync_state_buffers.h"
#include "frame_sync_test_support.h"
#include "frame_sync_ysf_word.h"
#include "symbol_anchor_internal.h"
#include "test_env.h"

#if defined(__GNUC__) && !defined(__cplusplus)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-prototypes"
#endif

#define WORD     DSD_YSF_WORD_SYMBOLS
#define TEST_PI  3.14159265358979323846
#define SPS      10
#define CENTRE   4
#define LEAD     30
#define AFTER    6
#define LEVEL_HZ 4500.0f /* the discriminator's counts for one level unit, about YSF's */

/* A NaN and an infinity from their bit patterns: a NAN or INFINITY literal is a build error under Clang's fast-math
   (-Wnan-infinity-disabled). The bits pass through a volatile object, so the compiler cannot fold them into a constant
   that fast-math takes as undefined, and they reach the checks under test unchanged. */
static float
float_from_bits(uint32_t bits) {
    volatile uint32_t held = bits;
    const uint32_t read = held;
    float value = 0.0f;
    DSD_MEMCPY(&value, &read, sizeof(value));
    return value;
}

static float
nan_value(void) {
    return float_from_bits(0x7FC00000u);
}

static float
infinity_value(void) {
    return float_from_bits(0x7F800000u);
}

static double
level_for(char dibit) {
    switch (dibit) {
        case '0': return 1.0;
        case '1': return 3.0;
        case '2': return -1.0;
        default: return -3.0;
    }
}

/* The word's own levels times @p unit, plus @p centre. */
static void
clean_values(const char* dibits, float unit, float centre, float* out) {
    for (int i = 0; i < WORD; i++) {
        out[i] = centre + (unit * (float)level_for(dibits[i]));
    }
}

/* ------------------------------------------------------------------ the word helpers */

/* The rolling register's view of a window: its signs as bits, oldest highest. The word's constant is FUSION_SYNC's,
   the inverted word its complement; a near miss is one to three signs off either, an exact word or four off neither. */
static void
test_sign_bits_and_near_miss(void) {
    assert(dsd_ysf_word_sign_bits(FUSION_SYNC, WORD) == DSD_YSF_WORD_SIGN_BITS);
    assert(dsd_ysf_word_sign_bits(INV_FUSION_SYNC, WORD) == (DSD_YSF_WORD_SIGN_BITS ^ DSD_YSF_WORD_SIGN_MASK));
    assert(dsd_ysf_word_sign_bits(FUSION_SYNC_DIBITS, WORD) == DSD_YSF_WORD_SIGN_BITS); /* '0' +1 and '2' -1 too */
    assert(dsd_ysf_word_near_miss(DSD_YSF_WORD_SIGN_BITS) == 0);
    assert(dsd_ysf_word_near_miss(DSD_YSF_WORD_SIGN_BITS ^ DSD_YSF_WORD_SIGN_MASK) == 0);
    assert(dsd_ysf_word_near_miss(dsd_ysf_word_sign_bits("31111313313113131131", WORD)) == 1);
    /* Bits above the window's 20 do not count. */
    assert(dsd_ysf_word_near_miss(0xFFF00000U | dsd_ysf_word_sign_bits("31111313313113131131", WORD)) == 1);
    for (int errors = 1; errors <= 4; errors++) {
        uint32_t flip = 0U;
        for (int e = 0; e < errors; e++) {
            flip |= 1U << (3 * e + 1);
        }
        const int want = errors <= DSD_YSF_TOLERANT_MAX_SIGN_ERRORS;
        assert(dsd_ysf_word_near_miss(DSD_YSF_WORD_SIGN_BITS ^ flip) == (want ? 1 : 0));
        assert(dsd_ysf_word_near_miss(DSD_YSF_WORD_SIGN_BITS ^ DSD_YSF_WORD_SIGN_MASK ^ flip) == (want ? -1 : 0));
    }
}

static void
test_fit_levels(void) {
    float values[WORD];
    dsd_ysf_word_fit fit;
    clean_values(FUSION_SYNC_DIBITS, LEVEL_HZ, 300.0f, values);
    assert(dsd_ysf_word_fit_levels(FUSION_SYNC_DIBITS, values, 0, &fit));
    assert(fabs(fit.gain - (double)LEVEL_HZ) < 1e-3 && fabs(fit.centre - 300.0) < 1e-3 && fit.misfit < 1e-6);
    assert(dsd_ysf_word_fit_levels(FUSION_SYNC_DIBITS, values, 1, &fit));
    /* The inverted word read off an upright signal fits a negative gain: no levels. */
    assert(!dsd_ysf_word_fit_levels(INV_FUSION_SYNC_DIBITS, values, 1, &fit));
    /* A character outside '0'..'3', a value that is not finite, a span under the warm start's minimum. */
    assert(!dsd_ysf_word_fit_levels("3110130130211203103x", values, 0, &fit));
    values[5] = nan_value();
    assert(!dsd_ysf_word_fit_levels(FUSION_SYNC_DIBITS, values, 0, &fit));
    clean_values(FUSION_SYNC_DIBITS, 0.05f, 0.0f, values);
    assert(!dsd_ysf_word_fit_levels(FUSION_SYNC_DIBITS, values, 0, &fit));
}

static void
test_matches(void) {
    float values[WORD];
    for (int inverted = 0; inverted <= 1; inverted++) {
        const char* dibits = inverted ? INV_FUSION_SYNC_DIBITS : FUSION_SYNC_DIBITS;
        clean_values(dibits, LEVEL_HZ, -200.0f, values);
        assert(dsd_ysf_word_matches(dibits, values));
        /* The first symbol at an inner level's size, its sign right: the transmission's first after no carrier. */
        values[0] = values[0] > 0.0f ? 900.0f : -900.0f;
        assert(dsd_ysf_word_matches(dibits, values));
        /* Its sign wrong: refused. */
        values[0] = -values[0];
        assert(!dsd_ysf_word_matches(dibits, values));
    }
    clean_values(FUSION_SYNC_DIBITS, LEVEL_HZ, 0.0f, values);
    values[7] = -1214.0f; /* the issue's misread +3 */
    assert(!dsd_ysf_word_matches(FUSION_SYNC_DIBITS, values));
    clean_values(FUSION_SYNC_DIBITS, LEVEL_HZ, 0.0f, values);
    values[3] = 3.0f * LEVEL_HZ; /* an inner +1 read as outer */
    assert(!dsd_ysf_word_matches(FUSION_SYNC_DIBITS, values));
    clean_values(FUSION_SYNC_DIBITS, LEVEL_HZ, 0.0f, values);
    values[4] = LEVEL_HZ; /* an outer +3 read as inner */
    assert(!dsd_ysf_word_matches(FUSION_SYNC_DIBITS, values));
    clean_values(FUSION_SYNC_DIBITS, LEVEL_HZ, 0.0f, values);
    values[12] = infinity_value();
    assert(!dsd_ysf_word_matches(FUSION_SYNC_DIBITS, values));
    clean_values(FUSION_SYNC_DIBITS, -LEVEL_HZ, 0.0f, values); /* the inverted word in the upright polarity */
    assert(!dsd_ysf_word_matches(FUSION_SYNC_DIBITS, values));
}

/* Re-reads of windows of receiver noise with no carrier whose 20 signs matched the word (either polarity), from a
   generated 1200 s run: a match on the signs alone accepted each of them. The levels refuse every one. */
static const float k_noise_rereads[][WORD] = {
    {19529, -12132, -25965, -15884, -23119, 12676, -18355, -11792, 19357, -14798,
     14734, -16297, -32452, 30128,  -21525, 13588, -24576, -8814,  14555, -20030},
    {27651, -24454, -13499, -24962, -22820, 30164, -29716, -14336, 1922,  -14717,
     27654, -3190,  -12555, 9160,   -10276, 18724, -33511, -1546,  12509, -4397},
    {-3785,  33564, 7353,  26587,  58873, -16687, 20013, 20899, -2732,  24857,
     -44713, 21059, 31169, -28436, 7844,  -23217, 31642, 8924,  -25610, 8253},
    {-18384, 13903, 12040, 497,   10399, -14706, 107,   27440, -4630,  29058,
     -19671, 29624, 37774, -7303, 23009, -22632, 22894, 35771, -24084, 25838},
    {-23689, 23682, 16468, 16566,  23837, -19945, 22579, 25442, -17336, 20674,
     -13024, 13276, 31467, -16934, 5845,  -15325, 6037,  9457,  -3337,  7522},
    {27419, -2706, -5801,  -30203, -29583, 11693, -9415,  -7890, 3224,  -28363,
     10373, -5654, -26540, 13429,  -17250, 27460, -18544, -3763, 23100, -676},
};

static int
signs_match(const char* dibits, const float* values) {
    for (int i = 0; i < WORD; i++) {
        if ((level_for(dibits[i]) > 0.0) != (values[i] > 0.0f)) {
            return 0;
        }
    }
    return 1;
}

static void
test_noise_rereads_refused(void) {
    for (size_t n = 0; n < sizeof(k_noise_rereads) / sizeof(k_noise_rereads[0]); n++) {
        const int upright = signs_match(FUSION_SYNC_DIBITS, k_noise_rereads[n]);
        const int inverted = signs_match(INV_FUSION_SYNC_DIBITS, k_noise_rereads[n]);
        assert(upright || inverted);
        assert(!dsd_ysf_word_matches(upright ? FUSION_SYNC_DIBITS : INV_FUSION_SYNC_DIBITS, k_noise_rereads[n]));
    }
}

/* Windows with the word's signs and magnitudes drawn at random (seeded): the levels pass fewer than one in a thousand. */
static void
test_random_magnitudes_rarely_pass(void) {
    uint32_t seed = 1056U;
    int passed = 0;
    const int words = 100000;
    float values[WORD];
    for (int w = 0; w < words; w++) {
        for (int i = 0; i < WORD; i++) {
            seed = (seed * 1664525U) + 1013904223U;
            const float magnitude = (float)((seed >> 8) & 0xFFFFU) / 65535.0f * 4.0f * LEVEL_HZ;
            values[i] = level_for(FUSION_SYNC_DIBITS[i]) > 0.0 ? magnitude + 1.0f : -magnitude - 1.0f;
        }
        passed += dsd_ysf_word_matches(FUSION_SYNC_DIBITS, values);
    }
    DSD_FPRINTF(stderr, "random magnitudes with the word's signs: %d of %d pass\n", passed, words);
    assert(passed * 1000 < words);
}

/* A word the hunt read as the grid walked onto it (5, 5, 4, ... -1 samples late, its five-sample window, RRC 0.2
   pulses: generated), every sign right but its levels distorted, and the same word read on the measured grid. */
static const float k_walked_reading[WORD] = {-2715, 19786, 5683, 10931, 3619, -13109, 13634, 3364, -10116, 5167,
                                             -4301, 17682, 8006, -3849, 4690, -13067, 10358, 4676, -15046, 13370};
static const float k_measured_reading[WORD] = {-12557, 14580, 12413, 5165,  12458, -13675, 5925,  12195, -13612, 5276,
                                               -4914,  14721, 12180, -4453, 4416,  -13561, 14644, 2937,  -13157, 15143};

/* A re-read that is the word in all four levels with every symbol near the edge of its level (misfit 0.91), and a hunt
   reading with every sign right that misfits 0.87 (both generated). */
static const float k_rough_reading[WORD] = {-9661, 17500, 17661, 8736,  9222, -9451,  546,  9176, -17396, 8363,
                                            -540,  9387,  17876, -8751, 8655, -17630, 9269, 309,  -9478,  17379};
static const float k_fair_hunt[WORD] = {-9810, 9810, 9810, 8190, 17190, -17190, 8190,  9810, -17190, 8190,
                                        -810,  9810, 9810, -810, 810,   -9810,  17190, 810,  -9810,  9810};

static void
test_reread_calibrates(void) {
    float reread[WORD];
    float hunt[WORD];
    dsd_ysf_word_fit fit;
    assert(dsd_ysf_word_fit_levels(FUSION_SYNC_DIBITS, k_walked_reading, 0, &fit) && fit.misfit > DSD_YSF_HUNT_MISFIT);
    assert(dsd_ysf_word_reread_calibrates(FUSION_SYNC_DIBITS, k_walked_reading, k_measured_reading));
    /* A hunt reading that places the levels keeps them. */
    assert(!dsd_ysf_word_reread_calibrates(FUSION_SYNC_DIBITS, k_measured_reading, k_measured_reading));
    clean_values(FUSION_SYNC_DIBITS, LEVEL_HZ, 0.0f, hunt);
    assert(!dsd_ysf_word_reread_calibrates(FUSION_SYNC_DIBITS, hunt, k_measured_reading));
    /* A re-read that is not the word in all four levels never calibrates, however bad the hunt's reading. */
    DSD_MEMCPY(reread, k_measured_reading, sizeof(reread));
    reread[9] = -reread[9];
    assert(!dsd_ysf_word_reread_calibrates(FUSION_SYNC_DIBITS, k_walked_reading, reread));
    /* A re-read not under half the hunt's misfit keeps the hunt's levels. */
    DSD_MEMCPY(reread, k_walked_reading, sizeof(reread));
    assert(!dsd_ysf_word_reread_calibrates(FUSION_SYNC_DIBITS, k_walked_reading, reread));
    /* Each guard on its own. A re-read that is the word in all four levels but misfits 0.91, not under half the
       walked reading's 1.42: the hunt's levels stay. A hunt reading with every sign right that misfits 0.87, under
       the threshold, against the clean re-read: the hunt's levels stay. */
    assert(dsd_ysf_word_matches(FUSION_SYNC_DIBITS, k_rough_reading));
    assert(dsd_ysf_word_fit_levels(FUSION_SYNC_DIBITS, k_rough_reading, 1, &fit) && fit.misfit > 0.9);
    assert(!dsd_ysf_word_reread_calibrates(FUSION_SYNC_DIBITS, k_walked_reading, k_rough_reading));
    assert(dsd_ysf_word_fit_levels(FUSION_SYNC_DIBITS, k_fair_hunt, 0, &fit) && fit.misfit > 0.85
           && fit.misfit < DSD_YSF_HUNT_MISFIT);
    assert(!dsd_ysf_word_reread_calibrates(FUSION_SYNC_DIBITS, k_fair_hunt, k_measured_reading));
    /* A hunt reading that places no levels at all: main's path, which keeps the rails. */
    DSD_MEMCPY(hunt, k_walked_reading, sizeof(hunt));
    hunt[2] = nan_value();
    assert(!dsd_ysf_word_reread_calibrates(FUSION_SYNC_DIBITS, hunt, k_measured_reading));
    /* The re-read's first symbol does not move its levels. */
    DSD_MEMCPY(reread, k_measured_reading, sizeof(reread));
    reread[0] = -90000.0f;
    dsd_ysf_word_fit outlier;
    assert(dsd_ysf_word_fit_levels(FUSION_SYNC_DIBITS, k_measured_reading, 1, &fit));
    assert(dsd_ysf_word_fit_levels(FUSION_SYNC_DIBITS, reread, 1, &outlier));
    assert(fabs(fit.centre - outlier.centre) < 1e-6 && fabs(fit.gain - outlier.gain) < 1e-6);
}

/* The four-level decision the slicer makes against its thresholds. */
static int
slice(const dsd_state* state, float symbol) {
    if (symbol > state->center) {
        return symbol > state->umid ? 3 : 1;
    }
    return symbol < state->lmid ? -3 : -1;
}

/* The rails each reading sets: the walked reading's put the outer levels near -10000 / +11600 about a centre near +800,
   where the signal's sit at +-13500 / +-4500 about 0, and a -1 read at -6500 and a +1 at 7800 slice as outer symbols;
   the measured reading's slice them as they were sent. With warm start off, neither moves anything. */
static void
test_rails_from_each_reading(void) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts != NULL && state != NULL);
    assert(init_state_buffers(state));
    for (int i = 0; i < WORD; i++) {
        dsd_symbol_history_push(state, k_walked_reading[i]);
    }
    assert(dsd_sync_warm_start_thresholds_from_dibits(opts, state, FUSION_SYNC_DIBITS, WORD) == DSD_WARM_START_OK);
    assert(state->max < 12000.0f && state->min > -10500.0f && state->center > 500.0f);
    assert(slice(state, -6500.0f) == -3 && slice(state, 7800.0f) == 3);
    dsd_ysf_word_fit fit;
    float neg = 0.0f;
    float pos = 0.0f;
    assert(dsd_ysf_word_fit_levels(FUSION_SYNC_DIBITS, k_measured_reading, 1, &fit));
    dsd_ysf_word_outer_levels(&fit, &neg, &pos);
    assert(dsd_sync_warm_start_apply_levels(opts, state, neg, pos) == DSD_WARM_START_OK);
    assert(fabs((double)state->max - (fit.centre + (3.0 * fit.gain))) < 1.0);
    assert(fabs((double)state->min - (fit.centre - (3.0 * fit.gain))) < 1.0);
    assert(state->max > 13000.0f && state->min < -13000.0f && fabs((double)state->center) < 300.0);
    assert(slice(state, -6500.0f) == -1 && slice(state, 7800.0f) == 1);

    /* Levels that are not finite, or not apart the right way round: nothing changes. */
    const float max_before = state->max;
    assert(dsd_sync_warm_start_apply_levels(opts, state, nan_value(), 1000.0f) == DSD_WARM_START_DEGENERATE);
    assert(dsd_sync_warm_start_apply_levels(opts, state, 1000.0f, -1000.0f) == DSD_WARM_START_DEGENERATE);
    assert(dsd_sync_warm_start_apply_levels(opts, NULL, -1000.0f, 1000.0f) == DSD_WARM_START_NULL_STATE);
    assert(fabs((double)(state->max - max_before)) < 1e-3);
    (void)dsd_test_setenv("DSD_NEO_SYNC_WARMSTART", "0", 1);
    dsd_neo_config_init();
    assert(dsd_sync_warm_start_apply_levels(opts, state, -1000.0f, 1000.0f) == DSD_WARM_START_DISABLED);
    assert(fabs((double)(state->max - max_before)) < 1e-3);
    (void)dsd_test_unsetenv("DSD_NEO_SYNC_WARMSTART");
    dsd_neo_config_init();
    free_state_buffers(state);
    free(state);
    free(opts);
}

/* ------------------------------------------------------------------ through the frame sync */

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

static uint32_t g_noise_seed;

static double
noise(void) {
    g_noise_seed = (g_noise_seed * 1664525U) + 1013904223U;
    return ((double)(g_noise_seed >> 8) / 16777216.0) - 0.5;
}

/* The raw samples the grid took, as the matched-filter seam keeps them after the hunt read the word's last symbol:
   the upright YSF word, LEAD symbols of data before it and AFTER after (their pulses reach back), the symbols
   @p offset samples after the grid's centres; or, with @p noise_only, receiver noise with no carrier. */
static void
seam_word(dsd_state* state, double offset, int noise_only) {
    char dibits[LEAD + WORD + AFTER];
    g_noise_seed = 7U;
    for (int k = 0; k < LEAD + WORD + AFTER; k++) {
        const int w = k - LEAD;
        dibits[k] = (w >= 0 && w < WORD) ? FUSION_SYNC_DIBITS[w] : (char)('0' + (int)((noise() + 0.5) * 3.999));
    }
    dsd_matched_filter_seam* seam = &state->matched_filter;
    DSD_MEMSET(seam, 0, sizeof(*seam));
    seam->sps = SPS;
    const int samples = (LEAD + WORD) * SPS;
    for (int n = 0; n < samples; n++) {
        double v = 0.0;
        for (int k = 0; k < LEAD + WORD + AFTER && !noise_only; k++) {
            const double at = (double)((k * SPS) + CENTRE) + offset;
            v += level_for(dibits[k]) * rc_pulse(((double)n - at) / (double)SPS);
        }
        const double sample = noise_only ? 40.0 * noise() : v;
        seam->raw[seam->raw_head] = (float)(sample * (double)LEVEL_HZ);
        seam->raw_head = (seam->raw_head + 1) % DSD_MATCHED_FILTER_HISTORY;
        seam->raw_count++;
    }
    seam->raw_since_change = seam->raw_count;
}

static int g_proof_resets;

static void
note_proof(uint64_t proof) {
    g_proof_resets += proof == 0U;
}

/* A YSF hunt on C4FM at 10 samples a symbol, 4800/4. */
static void
setup(dsd_opts** out_opts, dsd_state** out_state) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts != NULL && state != NULL);
    assert(init_state_buffers(state));
    *out_opts = opts;
    *out_state = state;
    opts->frame_ysf = 1;
    opts->msize = 1;
    state->rf_mod = 0;
    state->samplesPerSymbol = SPS;
    state->symbolCenter = CENTRE;
    state->sps_hunt_idx = DSD_FRAME_SYNC_SPS_PROFILE_4800_4;
    state->symbol_clock = (uint64_t)(LEAD + WORD);
    state->symbolcnt = 1000;
    state->min = -3.0f * LEVEL_HZ;
    state->max = 3.0f * LEVEL_HZ;
    state->center = 0.0f;
    state->lastsynctype = DSD_SYNC_NONE;
    dsd_rtl_stream_metrics_hooks hooks;
    DSD_MEMSET(&hooks, 0, sizeof hooks);
    hooks.p25_timing_proof = note_proof;
    dsd_rtl_stream_metrics_hooks_set(&hooks);
    g_proof_resets = 0;
}

static void
teardown(dsd_opts* opts, dsd_state* state) {
    dsd_rtl_stream_metrics_hooks_set(NULL);
    dsd_state_ext_free_all(state);
    free_state_buffers(state);
    free(state);
    free(opts);
}

/* Rails well away from any reading of the seam's word, so a warm start that did not run shows. */
static void
rails_away(dsd_state* state) {
    state->max = 6.0f * LEVEL_HZ;
    state->min = -6.0f * LEVEL_HZ;
}

/* Whether the rails are the re-read's: the seam's clean word, its outer levels about +-13500. */
static int
rails_from_reread(const dsd_state* state) {
    return state->max > 12000.0f && state->max < 15000.0f && state->min < -12000.0f && state->min > -15000.0f;
}

/* The hunt's window: 20 filler symbols, then @p window (its 20 signs). */
static int
try_window(dsd_opts* opts, dsd_state* state, const char* window) {
    char symbols[2 * WORD + 1];
    for (int i = 0; i < WORD; i++) {
        symbols[i] = (i & 1) ? '1' : '3';
    }
    DSD_MEMCPY(&symbols[WORD], window, WORD);
    symbols[sizeof(symbols) - 1U] = '\0';
    return dsd_frame_sync_test_try_protocol_matches(opts, state, symbols, 2 * WORD);
}

/* The issue's window: the word with its 8th symbol read negative. */
#define NEAR_MISS "31111313313113131131"

static void
test_tolerant_accept(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    setup(&opts, &state);
    seam_word(state, 1.0, 0);
    rails_away(state);
    assert(dsd_symbol_anchor_get(state) != NULL);
    assert(try_window(opts, state, NEAR_MISS) == DSD_SYNC_YSF_POS);
    assert(state->lastsynctype == DSD_SYNC_YSF_POS && opts->inverted_ysf == 0);
    /* A non-P25 accept withdraws the P25 timing proof; the slicer took the re-read's levels (about +-13500). */
    assert(g_proof_resets >= 1);
    assert(rails_from_reread(state));
    /* Issue #1035: the anchor is told the word came through the tolerant match, which places no sub-sample instant; an
       exact word after it clears that. */
    assert(dsd_symbol_anchor_test_ysf_tolerant(state) == 1);
    assert(try_window(opts, state, FUSION_SYNC) == DSD_SYNC_YSF_POS);
    assert(dsd_symbol_anchor_test_ysf_tolerant(state) == 0);
    teardown(opts, state);

    /* Receiver noise under the same window: refused, nothing changed. */
    setup(&opts, &state);
    seam_word(state, 0.0, 1);
    assert(try_window(opts, state, NEAR_MISS) == DSD_SYNC_NONE);
    assert(state->lastsynctype == DSD_SYNC_NONE && fabs((double)state->max - (3.0 * LEVEL_HZ)) < 1e-3);
    teardown(opts, state);

    /* Four signs off: not tried. */
    setup(&opts, &state);
    seam_word(state, 1.0, 0);
    assert(try_window(opts, state, "31111313313113111311") == DSD_SYNC_NONE);
    teardown(opts, state);

    /* YSF off, or the carrier still settling: not tried. */
    setup(&opts, &state);
    seam_word(state, 1.0, 0);
    opts->frame_ysf = 0;
    assert(try_window(opts, state, NEAR_MISS) == DSD_SYNC_NONE);
    teardown(opts, state);
    setup(&opts, &state);
    seam_word(state, 1.0, 0);
    state->carrier_change_seen = 1U;
    state->carrier_change_symbol_clock = state->symbol_clock - 5U;
    assert(try_window(opts, state, NEAR_MISS) == DSD_SYNC_NONE);
    teardown(opts, state);
}

/* A window three signs from the YSF word whose last ten symbols are an exact NXDN FSW. With NXDN96 corroborated (its
   previous FSW a frame earlier) the exact NXDN word wins; without, the NXDN hit only writes lastsynctype and the
   tolerant YSF match, tried after it, takes the word. Under P25 trunking with a P25 carrier up, YSF is not eligible at
   its exact slot, and the NXDN hit's write does not make it so. */
static void
test_exact_words_win_and_eligibility_holds(void) {
    static const char window[] = "31111311313131331131";
    assert(dsd_ysf_word_near_miss(dsd_ysf_word_sign_bits(window, WORD)) == 1);
    assert(strcmp(window + 10, NXDN_FSW) == 0);
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;

    setup(&opts, &state);
    seam_word(state, 1.0, 0);
    opts->frame_nxdn96 = 1;
    state->nxdn96_sync.lock_type = (uint8_t)DSD_SYNC_NXDN_POS;
    state->nxdn96_sync.lock_symbolcnt = (uint32_t)(state->symbolcnt - 192);
    assert(try_window(opts, state, window) == DSD_SYNC_NXDN_POS);
    teardown(opts, state);

    setup(&opts, &state);
    seam_word(state, 1.0, 0);
    opts->frame_nxdn96 = 1;
    assert(try_window(opts, state, window) == DSD_SYNC_YSF_POS);
    teardown(opts, state);

    setup(&opts, &state);
    seam_word(state, 1.0, 0);
    opts->frame_nxdn96 = 1;
    opts->trunk_enable = 1;
    state->carrier = 1;
    state->lastsynctype = DSD_SYNC_P25P1_POS;
    assert(try_window(opts, state, window) == DSD_SYNC_NONE);
    teardown(opts, state);
}

/* Issue #1056, the word after a YSF frame: read into the recording that frame armed (its first 20 symbols), a few signs
   off, it is taken when its re-read is the word in all four levels. The accept changes nothing of the recording;
   naming the word, as processYSF() does next, consumes it once, and the recording then measures it as before. */
static void
test_recorded_word_accept(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    setup(&opts, &state);
    seam_word(state, 1.0, 0);
    state->lastsynctype = DSD_SYNC_YSF_POS;
    dsd_symbol_arm_hunt_sync_anchor(state);
    dsd_symbol_anchor* anchor = DSD_STATE_EXT_GET_AS(dsd_symbol_anchor, state, DSD_STATE_EXT_DSP_SYMBOL_ANCHOR);
    assert(anchor != NULL);
    for (int k = 0; k < WORD; k++) {
        for (int i = 0; i < SPS; i++) {
            dsd_symbol_anchor_push_sample(anchor, 0.0f, i == CENTRE);
        }
        dsd_symbol_anchor_end_symbol(anchor, SPS);
    }
    assert(dsd_symbol_anchor_recording(anchor));
    rails_away(state);
    assert(try_window(opts, state, NEAR_MISS) == DSD_SYNC_YSF_POS);
    assert(dsd_symbol_anchor_recording(anchor));
    /* The tolerant accept of a recorded word calibrates from its re-read as well. */
    assert(rails_from_reread(state));
    dsd_symbol_note_walked_sync_anchor(state, &FUSION_SYNC_DIBITS[1], WORD - 1);
    float values[WORD];
    /* Named: the recording no longer serves a re-read of another word. */
    assert(dsd_symbol_reread_ysf_word(opts, state, state->lastsynctype, FUSION_SYNC_DIBITS, 0, values)
           == DSD_YSF_REREAD_NONE);
    teardown(opts, state);

    /* Another family's recording: the near miss is left to the hunt. */
    setup(&opts, &state);
    seam_word(state, 1.0, 0);
    state->lastsynctype = DSD_SYNC_NXDN_POS;
    dsd_symbol_arm_hunt_sync_anchor(state);
    state->lastsynctype = DSD_SYNC_YSF_POS;
    anchor = DSD_STATE_EXT_GET_AS(dsd_symbol_anchor, state, DSD_STATE_EXT_DSP_SYMBOL_ANCHOR);
    for (int k = 0; k < WORD; k++) {
        for (int i = 0; i < SPS; i++) {
            dsd_symbol_anchor_push_sample(anchor, 0.0f, i == CENTRE);
        }
        dsd_symbol_anchor_end_symbol(anchor, SPS);
    }
    assert(try_window(opts, state, NEAR_MISS) == DSD_SYNC_NONE);
    teardown(opts, state);
}

/* The exact word that acquires, read on the walking grid (the history holds the walked reading): its levels misfit, the
   re-read on the raw history is the word, and the slicer takes the re-read's rails (about +-13500), not the walked
   reading's (-9999 / +11563). With the hunt's reading clean, its own rails. */
static void
test_exact_word_warm_start(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    for (int walked = 1; walked >= 0; walked--) {
        setup(&opts, &state);
        seam_word(state, 1.0, 0);
        for (int i = 0; i < WORD; i++) {
            dsd_symbol_history_push(state, walked ? k_walked_reading[i] : k_measured_reading[i]);
        }
        rails_away(state);
        assert(try_window(opts, state, FUSION_SYNC) == DSD_SYNC_YSF_POS);
        dsd_ysf_word_fit fit;
        assert(dsd_ysf_word_fit_levels(FUSION_SYNC_DIBITS, walked ? k_walked_reading : k_measured_reading, 0, &fit));
        const double hunt_max = fit.centre + (3.0 * fit.gain);
        const double hunt_min = fit.centre - (3.0 * fit.gain);
        if (walked) {
            assert(fabs((double)state->max - hunt_max) > 1000.0 && rails_from_reread(state));
        } else {
            assert(fabs((double)state->max - hunt_max) < 1.0 && fabs((double)state->min - hunt_min) < 1.0);
        }
        teardown(opts, state);
    }
}

/* The word after a YSF frame, read into that frame's recording, a few signs off, in a window whose last ten symbols are
   an exact NXDN96 FSW that is not corroborated: the NXDN hit writes lastsynctype without accepting, and the recorded
   word is still the YSF frame's (its eligibility as the exact YSF slot found it). */
static void
test_recorded_word_after_an_nxdn_hit(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    setup(&opts, &state);
    seam_word(state, 1.0, 0);
    opts->frame_nxdn96 = 1;
    state->lastsynctype = DSD_SYNC_YSF_POS;
    dsd_symbol_arm_hunt_sync_anchor(state);
    dsd_symbol_anchor* anchor = DSD_STATE_EXT_GET_AS(dsd_symbol_anchor, state, DSD_STATE_EXT_DSP_SYMBOL_ANCHOR);
    for (int k = 0; k < WORD; k++) {
        for (int i = 0; i < SPS; i++) {
            dsd_symbol_anchor_push_sample(anchor, 0.0f, i == CENTRE);
        }
        dsd_symbol_anchor_end_symbol(anchor, SPS);
    }
    assert(try_window(opts, state, "31111311313131331131") == DSD_SYNC_YSF_POS);
    teardown(opts, state);
}

/* The hunt's reads for test_resumed_hunt_keeps_the_signs(): the levels of g_read_dibits, then filler, each pushed to the
   soft history with the symbol count and the stream's symbol clock moved on, as dsd_symbol.c's read leaves them. */
static const char* g_read_dibits = NULL;
static int g_read_pos = 0;

float
getSymbol(dsd_opts* opts, dsd_state* state, int have_sync) { // NOLINT(misc-use-internal-linkage)
    (void)opts;
    (void)have_sync;
    const char dibit = (g_read_dibits != NULL && g_read_dibits[g_read_pos] != '\0') ? g_read_dibits[g_read_pos] : '1';
    if (g_read_dibits != NULL && g_read_dibits[g_read_pos] != '\0') {
        g_read_pos++;
    }
    const float symbol = (float)level_for(dibit) * LEVEL_HZ;
    dsd_symbol_history_push(state, symbol);
    state->symbolcnt++;
    state->symbol_clock++;
    return symbol;
}

/* The issue's window read across a hand-back (dsd_frame_sync_hand_back_symbols()): its first ten symbols read and
   handed back, the next hunt reading the other ten. The hunt's sign register is rebuilt from the carried window
   (frame_sync_history_rebuild_sign_bits()), so the near miss is seen at the word's end and taken, as when one hunt reads
   all twenty. */
static void
test_resumed_hunt_keeps_the_signs(void) {
    enum { FILLER = 40, HANDED = 10 };

    /* Static: the reads take it through the file-scope g_read_dibits. */
    static char stream[FILLER + WORD + 1];
    for (int i = 0; i < FILLER; i++) {
        stream[i] = (i & 1) ? '1' : '3';
    }
    DSD_MEMCPY(&stream[FILLER], NEAR_MISS, WORD);
    stream[FILLER + WORD] = '\0';
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    setup(&opts, &state);
    opts->msize = 1024;
    opts->ssize = 128;
    seam_word(state, 1.0, 0);
    state->symbol_clock = 0U;
    g_read_dibits = stream;
    g_read_pos = 0;
    for (int i = 0; i < FILLER + HANDED; i++) {
        (void)getSymbol(opts, state, 1);
    }
    dsd_frame_sync_hand_back_symbols(state, HANDED);
    assert(state->frame_sync_carry.valid == 1);
    const int sync = getFrameSync(opts, state);
    assert(sync == DSD_SYNC_YSF_POS);
    assert(g_read_pos == FILLER + WORD);
    g_read_dibits = NULL;
    dsd_frame_sync_hooks_set(NULL);
    teardown(opts, state);
}

/* A tune made off the decoder thread, noted before this symbol's matchers run: the re-read's samples are the carrier
   the tune left. With NXDN96 off the pending notice refuses the tolerant match; with it on, the NXDN96 matcher
   reconciles the notice first (dsd_frame_sync_apply_off_thread_tunes(), which drops the sync join histories), and the
   tolerant match, tried after it, is still refused. */
static void
test_tune_reconciled_by_an_earlier_matcher(void) {
    static const char window[] = "31111311313131331131";
    for (int nxdn96 = 0; nxdn96 <= 1; nxdn96++) {
        dsd_opts* opts = NULL;
        dsd_state* state = NULL;
        setup(&opts, &state);
        seam_word(state, 1.0, 0);
        opts->frame_nxdn96 = nxdn96;
        dsd_frame_sync_off_thread_tunes_reset(state);
        dsd_p25p1_decision read;
        dsd_frame_sync_p25p1_read_decision(&read);
        dsd_frame_sync_note_off_thread_tune(&read);
        assert(dsd_frame_sync_off_thread_tune_pending());
        const uint32_t drops = state->frame_sync_carry.drops;
        assert(try_window(opts, state, window) == DSD_SYNC_NONE);
        if (nxdn96) {
            assert(!dsd_frame_sync_off_thread_tune_pending() && state->frame_sync_carry.drops != drops);
        }
        assert(fabs((double)state->max - (3.0 * LEVEL_HZ)) < 1e-3);
        dsd_frame_sync_off_thread_tunes_reset(state);
        teardown(opts, state);
    }
}

/* Issue #1035: the hunt slices on the window's reading, also for a symbol read at its sub-sample instant, and its
   capture records that reading: the instant decides a frame's dibits only (the hunt's word, and with it the matcher a
   word goes through and the calibration it takes, stay main's). */
static void
test_hunt_ignores_the_instant(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    setup(&opts, &state);
    state->center = 150.0f;
    opts->symbol_out_f = stdout; /* any open stream: the capture writer is a stub that keeps the record */
    const float window[4] = {100.0f, -100.0f, 100.0f, -100.0f};
    const float instant[4] = {100.0f, 200.0f, 200.0f, 100.0f};
    for (int live = 0; live <= 1; live++) {
        for (int i = 0; i < 4; i++) {
            state->symbol_instant_live = (uint8_t)live;
            state->symbol_instant = instant[i];
            DSD_MEMSET(&g_frame_sync_capture_stub, 0, sizeof(g_frame_sync_capture_stub));
            const int dibit = dsd_frame_sync_test_process_dibit_and_payload(opts, state, window[i]);
            assert(dibit == (window[i] > 0.0f ? '1' : '3'));
            assert(g_frame_sync_capture_stub.calls == 1);
            assert(fabsf(g_frame_sync_capture_stub.symbol - window[i]) < 1e-6f);
            assert(g_frame_sync_capture_stub.dibit == (window[i] > 0.0f ? 1 : 3));
        }
    }
    opts->symbol_out_f = NULL;
    teardown(opts, state);
}

int
main(void) {
    test_sign_bits_and_near_miss();
    test_hunt_ignores_the_instant();
    test_fit_levels();
    test_matches();
    test_noise_rereads_refused();
    test_random_magnitudes_rarely_pass();
    test_reread_calibrates();
    test_rails_from_each_reading();
    test_tolerant_accept();
    test_exact_words_win_and_eligibility_holds();
    test_recorded_word_accept();
    test_exact_word_warm_start();
    test_recorded_word_after_an_nxdn_hit();
    test_resumed_hunt_keeps_the_signs();
    test_tune_reconciled_by_an_earlier_matcher();
    DSD_FPRINTF(stderr, "frame sync, YSF word: OK\n");
    return 0;
}

#if defined(__GNUC__) && !defined(__cplusplus)
#pragma GCC diagnostic pop
#endif
