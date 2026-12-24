// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * Unit tests for the OP25-aligned CQPSK demodulation chain.
 *
 * Signal flow (from OP25 p25_demodulator.py):
 *   AGC -> Gardner (timing) -> diff_phasor -> Costas (carrier)
 *
 * dsd-neo implements this as separate blocks:
 *   op25_gardner_cc -> op25_diff_phasor_cc -> op25_costas_loop_cc
 *
 * The differential phasor block preserves GNU Radio diff_phasor_cc phase.
 * Costas normalizes reliable magnitudes and weights loop updates by raw phasor
 * confidence, then smooths the discriminator error to reduce simulcast phase
 * kicks with adaptive damping for abrupt raw-error jumps.
 */

#include <atomic>
#include <cmath>
#include <dsd-neo/dsp/costas.h>
#include <dsd-neo/dsp/demod_pipeline.h>
#include <dsd-neo/dsp/demod_state.h>
#include <dsd-neo/dsp/ted.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/mem.h>
#include <dsd-neo/runtime/trunk_tuning_hooks.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <vector>

#include "dsd-neo/core/safe_api.h"
#include "test_env.h"

static demod_state*
alloc_state(void) {
    demod_state* s = static_cast<demod_state*>(dsd_neo_aligned_malloc(sizeof(demod_state)));
    if (s) {
        DSD_MEMSET(s, 0, sizeof(*s));
        /* Initialize TED state */
        ted_init_state(&s->ted_state);
    }
    return s;
}

/* Floats are written and checked through their bits, in memory: a fast-math build of this test may fold
 * std::isfinite() to true and treat an Inf or NaN float value as impossible, but it cannot do either to stored bits. */
static const uint32_t kBitsQuietNan = 0x7FC00000u;
static const uint32_t kBitsPosInf = 0x7F800000u;
static const uint32_t kBitsNegInf = 0xFF800000u;
static const uint32_t kBitsTwoPow60 = 0x5D800000u;      /* 2^60: the smallest magnitude the loops reject */
static const uint32_t kBitsBelowTwoPow60 = 0x5D7FFFFFu; /* the largest float below 2^60 */
static const uint32_t kBitsOneE30 = 0x7149F2CAu;        /* 1e30 */

static void
store_float_bits(float* dst, uint32_t bits) {
    DSD_MEMCPY(dst, &bits, sizeof(bits));
}

static int
stored_float_is_finite(const float* value) {
    uint32_t bits = 0;
    DSD_MEMCPY(&bits, value, sizeof(bits));
    return (bits & 0x7F800000u) != 0x7F800000u;
}

static int
stored_floats_are_finite(const float* values, size_t count) {
    for (size_t k = 0; k < count; k++) {
        if (!stored_float_is_finite(&values[k])) {
            return 0;
        }
    }
    return 1;
}

static void
run_cqpsk_chain(demod_state* s) {
    if (!s || !s->cqpsk_enable) {
        return;
    }
    op25_gardner_cc(s);
    op25_diff_phasor_cc(s);
    op25_costas_loop_cc(s);
}

/*
 * Test: Basic pipeline passes without crashing.
 *
 * Feed a buffer of constant-phase symbols through the chain and verify no
 * crashes and some output is produced.
 */
static int
test_basic_passthrough(void) {
    /* Generate oversampled symbols (5 samples/symbol, typical for P25 at 24kHz) */
    const int sps = 5;
    const int n_syms = 64;
    const int pairs = n_syms * sps;
    float* buf = (float*)malloc((size_t)pairs * 2 * sizeof(float));
    if (!buf) {
        DSD_FPRINTF(stderr, "alloc failed\n");
        return 1;
    }

    /* Fill with constant-phase symbols at 45° */
    const float a = 0.5f;
    for (int k = 0; k < pairs; k++) {
        buf[(size_t)k * 2 + 0] = a; /* I = 0.5 */
        buf[(size_t)k * 2 + 1] = a; /* Q = 0.5 */
    }

    demod_state* s = alloc_state();
    if (!s) {
        DSD_FPRINTF(stderr, "state alloc failed\n");
        free(buf);
        return 1;
    }
    s->cqpsk_enable = 1;
    s->lowpassed = buf;
    s->lp_len = pairs * 2;
    s->ted_sps = sps;
    s->ted_gain = 0.025f;
    /* Initialize diff prev to (1, 0) for diff_phasor */
    s->cqpsk_diff_prev_r = 1.0f;
    s->cqpsk_diff_prev_j = 0.0f;

    run_cqpsk_chain(s);

    /* Check that output was produced (decimated by ~sps) */
    int out_pairs = s->lp_len / 2;
    if (out_pairs < 1) {
        DSD_FPRINTF(stderr, "BASIC: no output symbols produced (lp_len=%d)\n", s->lp_len);
        free(buf);
        dsd_neo_aligned_free(s);
        return 1;
    }

    /* Verify Costas state was initialized */
    if (!s->costas_state.initialized) {
        DSD_FPRINTF(stderr, "BASIC: Costas loop not initialized\n");
        free(buf);
        dsd_neo_aligned_free(s);
        return 1;
    }

    /* Output symbols should have reasonable magnitudes */
    float mag_sum = 0.0f;
    for (int k = 0; k < out_pairs; k++) {
        float I = buf[(size_t)k * 2];
        float Q = buf[(size_t)k * 2 + 1];
        mag_sum += sqrtf(I * I + Q * Q);
    }
    float avg_mag = mag_sum / (float)out_pairs;
    if (avg_mag < 0.01f || avg_mag > 5.0f) {
        DSD_FPRINTF(stderr, "BASIC: output magnitude out of range (avg_mag=%f)\n", avg_mag);
        free(buf);
        dsd_neo_aligned_free(s);
        return 1;
    }

    free(buf);
    dsd_neo_aligned_free(s);
    return 0;
}

/*
 * Test: Costas loop takes up a carrier offset.
 *
 * After the differential detector a constant carrier offset is a constant rotation per symbol, so the loop locks by
 * its phase: the output settles on the 45 degree diagonal, the phase holds the rotation less a quarter of pi, and the
 * frequency integrator returns to about zero.
 */
static int
test_cfo_tracking(void) {
    const int sps = 5;
    const int n_syms = 512;
    const int pairs = n_syms * sps;
    float* buf = (float*)malloc((size_t)pairs * 2 * sizeof(float));
    if (!buf) {
        DSD_FPRINTF(stderr, "alloc failed\n");
        return 1;
    }

    /* Generate symbols with CFO (phase ramps linearly) */
    double dtheta = (2.0 * M_PI) / 200.0; /* 120 Hz at 24 kHz: 0.157 rad (9 degrees) per 5-sample symbol */
    double ph = 0.0;
    const double r = 0.5;
    for (int k = 0; k < pairs; k++) {
        buf[(size_t)k * 2 + 0] = (float)(r * cos(ph));
        buf[(size_t)k * 2 + 1] = (float)(r * sin(ph));
        ph += dtheta;
    }

    demod_state* s = alloc_state();
    if (!s) {
        DSD_FPRINTF(stderr, "state alloc failed\n");
        free(buf);
        return 1;
    }
    s->cqpsk_enable = 1;
    s->lowpassed = buf;
    s->lp_len = pairs * 2;
    s->ted_sps = sps;
    s->ted_gain = 0.025f;
    s->cqpsk_diff_prev_r = 1.0f;
    s->cqpsk_diff_prev_j = 0.0f;

    run_cqpsk_chain(s);

    const double rotation = dtheta * (double)sps;
    const double want_phase = rotation - M_PI / 4.0;
    /* The chain's output: the Gardner block writes its symbols to its own buffer. */
    const float* out = s->lowpassed;
    const int out_pairs = s->lp_len / 2;
    const double out_angle =
        (out_pairs > 0) ? atan2((double)out[(size_t)out_pairs * 2 - 1], (double)out[(size_t)out_pairs * 2 - 2]) : 0.0;
    /* Each check passes only on a finite value inside its tolerance: a NaN fails. */
    if (out_pairs < n_syms / 2 || !stored_floats_are_finite(out, (size_t)out_pairs * 2)
        || !stored_float_is_finite(&s->costas_state.phase) || !stored_float_is_finite(&s->costas_state.freq)
        || !(std::fabs(out_angle - M_PI / 4.0) <= 3.0 * M_PI / 180.0)
        || !(std::fabs((double)s->costas_state.phase - want_phase) <= 0.05)
        || !(std::fabs((double)s->costas_state.freq) <= 0.002)) {
        DSD_FPRINTF(stderr,
                    "CFO: out_pairs=%d out angle %.4f rad (want %.4f) phase %.4f (want %.4f) freq %.6f (want ~0)\n",
                    out_pairs, out_angle, M_PI / 4.0, s->costas_state.phase, want_phase, s->costas_state.freq);
        free(buf);
        dsd_neo_aligned_free(s);
        return 1;
    }

    free(buf);
    dsd_neo_aligned_free(s);
    return 0;
}

/*
 * Test: Loop is disabled when cqpsk_enable is false.
 */
static int
test_disabled_when_not_cqpsk(void) {
    static float buf[100];
    for (int i = 0; i < 100; i++) {
        buf[i] = 0.5f;
    }
    float ref[100];
    DSD_MEMCPY(ref, buf, sizeof(buf));

    demod_state* s = alloc_state();
    if (!s) {
        DSD_FPRINTF(stderr, "alloc failed\n");
        return 1;
    }
    s->cqpsk_enable = 0; /* disabled */
    s->lowpassed = buf;
    s->lp_len = 100;

    /* The blocks' own guards, not run_cqpsk_chain()'s. The Gardner block writes to its own buffer and then makes it
       the active one, so each block must leave the active buffer, its length and the loops' state alone. */
    op25_gardner_cc(s);
    if (s->lowpassed != buf || s->lp_len != 100 || s->ted_state.sps != 0 || s->ted_state.twice_sps != 0) {
        DSD_FPRINTF(stderr, "DISABLED: the Gardner block ran with cqpsk_enable=0 (lp_len=%d)\n", s->lp_len);
        dsd_neo_aligned_free(s);
        return 1;
    }
    op25_costas_loop_cc(s);
    if (s->lowpassed != buf || s->lp_len != 100 || s->costas_state.initialized != 0) {
        DSD_FPRINTF(stderr, "DISABLED: the Costas loop ran with cqpsk_enable=0 (lp_len=%d initialized=%d)\n", s->lp_len,
                    s->costas_state.initialized);
        dsd_neo_aligned_free(s);
        return 1;
    }

    /* Buffer should be unchanged when disabled */
    for (int i = 0; i < 100; i++) {
        if (buf[i] < ref[i] || ref[i] < buf[i]) {
            DSD_FPRINTF(stderr, "DISABLED: buffer modified when cqpsk_enable=0\n");
            dsd_neo_aligned_free(s);
            return 1;
        }
    }

    dsd_neo_aligned_free(s);
    return 0;
}

/*
 * Test: External diff_phasor phase matches GNU Radio diff_phasor_cc.
 *
 * Verify that op25_diff_phasor_cc preserves the expected differential phase
 * y[n] = x[n] * conj(x[n-1]).
 */
static int
test_diff_phasor_correctness(void) {
    static float buf[8]; /* 4 complex samples */

    /* Samples at phases: 0°, 90°, 180°, -90° */
    buf[0] = 1.0f;
    buf[1] = 0.0f; /* 0° */
    buf[2] = 0.0f;
    buf[3] = 1.0f; /* 90° */
    buf[4] = -1.0f;
    buf[5] = 0.0f; /* 180° */
    buf[6] = 0.0f;
    buf[7] = -1.0f; /* -90° (270°) */

    demod_state* s = alloc_state();
    if (!s) {
        DSD_FPRINTF(stderr, "alloc failed\n");
        return 1;
    }
    s->lowpassed = buf;
    s->lp_len = 8;
    /* Start diff prev at (1, 0) */
    s->cqpsk_diff_prev_r = 1.0f;
    s->cqpsk_diff_prev_j = 0.0f;

    op25_diff_phasor_cc(s);

    /* Expected differential phases:
     * diff[0] = (1,0) * conj(1,0) = (1,0) -> 0°
     * diff[1] = (0,1) * conj(1,0) = (0,1) -> 90°
     * diff[2] = (-1,0) * conj(0,1) = (-1,0)*(0,-1) = (0,1) -> 90°
     * diff[3] = (0,-1) * conj(-1,0) = (0,-1)*(-1,0) = (0,1) -> 90°
     */

    /* Check sample 0: should be ~0° */
    float ang0 = atan2f(buf[1], buf[0]);
    if (fabsf(ang0) > 0.1f) {
        DSD_FPRINTF(stderr, "DIFF: sample 0 angle wrong (ang=%f, expected ~0)\n", ang0);
        dsd_neo_aligned_free(s);
        return 1;
    }

    /* Check sample 1: should be ~90° */
    float ang1 = atan2f(buf[3], buf[2]);
    float target1 = 1.5708f; /* pi/2 */
    if (fabsf(ang1 - target1) > 0.1f) {
        DSD_FPRINTF(stderr, "DIFF: sample 1 angle wrong (ang=%f, expected ~90°)\n", ang1);
        dsd_neo_aligned_free(s);
        return 1;
    }

    dsd_neo_aligned_free(s);
    return 0;
}

/*
 * Test: reliable Costas detector magnitudes are normalized.
 *
 * The Costas phase detector gain is proportional to input magnitude, so
 * simulcast AM ripple should not directly change loop gain once the phasor has
 * enough magnitude to be trusted.
 */
static int
test_costas_normalizes_reliable_magnitude(void) {
    static float buf[8]; /* 4 complex samples */

    /* Differential phasors with large envelope swings. */
    buf[0] = 0.20f;
    buf[1] = 0.00f; /* 0 deg, mag 0.20 */
    buf[2] = 0.00f;
    buf[3] = 2.00f; /* 90 deg, mag 2.00 */
    buf[4] = -0.40f;
    buf[5] = 0.00f; /* 180 deg, mag 0.40 */
    buf[6] = 0.00f;
    buf[7] = -1.40f; /* -90 deg, mag 1.40 */

    demod_state* s = alloc_state();
    if (!s) {
        DSD_FPRINTF(stderr, "alloc failed\n");
        return 1;
    }
    s->lowpassed = buf;
    s->lp_len = 8;
    s->cqpsk_enable = 1;
    s->costas_state.initialized = 1;
    s->costas_state.alpha = 0.0f;
    s->costas_state.beta = 0.0f;
    s->costas_state.max_freq = 1.0f;
    s->costas_state.min_freq = -1.0f;

    op25_costas_loop_cc(s);

    const float target = 0.85f * 0.85f;
    for (int k = 0; k < 4; k++) {
        float I = buf[(size_t)k * 2];
        float Q = buf[(size_t)k * 2 + 1];
        float mag = sqrtf(I * I + Q * Q);
        if (fabsf(mag - target) > 0.0001f) {
            DSD_FPRINTF(stderr, "COSTAS NORM: sample %d magnitude %f expected %f\n", k, mag, target);
            dsd_neo_aligned_free(s);
            return 1;
        }
    }

    float ang1 = atan2f(buf[3], buf[2]);
    if (fabsf(ang1 - 1.5708f) > 0.1f) {
        DSD_FPRINTF(stderr, "COSTAS NORM: sample 1 phase changed unexpectedly (ang=%f)\n", ang1);
        dsd_neo_aligned_free(s);
        return 1;
    }

    dsd_neo_aligned_free(s);
    return 0;
}

/*
 * Test: the loop's first update sets OP25's parameters, whatever the state held before it: GNU Radio control_loop gains
 * at loop bandwidth 0.008 and damping sqrt(2)/2, and the frequency held to +-1.0 rad/symbol (issue #1060). An
 * off-diagonal phasor gives a nonzero error, and the loop moves by those gains.
 */
static int
test_costas_first_update_sets_op25_parameters(void) {
    const float angle = 0.6f; /* 34 degrees: 11 below the diagonal */
    static float buf[2];
    buf[0] = cosf(angle);
    buf[1] = sinf(angle);
    demod_state* s = alloc_state();
    if (!s) {
        DSD_FPRINTF(stderr, "alloc failed\n");
        return 1;
    }
    s->lowpassed = buf;
    s->lp_len = 2;
    s->cqpsk_enable = 1;
    s->costas_state.alpha = 0.04f;
    s->costas_state.beta = 0.0002f;
    s->costas_state.max_freq = 0.628f;
    s->costas_state.min_freq = -0.628f;

    op25_costas_loop_cc(s);

    const double loop_bw = 0.008;
    const double damping = std::sqrt(2.0) / 2.0;
    const double denom = 1.0 + 2.0 * damping * loop_bw + loop_bw * loop_bw;
    const double alpha = 4.0 * damping * loop_bw / denom;
    const double beta = 4.0 * loop_bw * loop_bw / denom;
    const dsd_costas_loop_state_t* c = &s->costas_state;
    const double error = (double)c->error;
    const double want_freq = beta * error;
    const double want_phase = want_freq + alpha * error;
    int rc = 0;
    /* Each check passes only on a finite value inside its tolerance: a NaN fails. */
    const float* const fields[] = {&c->alpha, &c->beta, &c->max_freq, &c->min_freq, &c->error, &c->freq, &c->phase};
    int finite = 1;
    for (const float* f : fields) {
        finite &= stored_float_is_finite(f);
    }
    if (!c->initialized || !finite || !(std::fabs((double)c->alpha - alpha) <= 1e-7)
        || !(std::fabs((double)c->beta - beta) <= 1e-9) || !(std::fabs((double)c->max_freq - 1.0) <= 1e-9)
        || !(std::fabs((double)c->min_freq + 1.0) <= 1e-9) || !(std::fabs(error) > 1e-3)
        || !(std::fabs((double)c->freq - want_freq) <= 1e-9) || !(std::fabs((double)c->phase - want_phase) <= 1e-7)) {
        DSD_FPRINTF(stderr,
                    "COSTAS INIT: initialized=%d alpha=%.9g beta=%.9g limits=(%g,%g) error=%.9g freq=%.9g phase=%.9g "
                    "want alpha %.9g beta %.9g (-1,1) freq %.9g phase %.9g\n",
                    c->initialized, c->alpha, c->beta, c->min_freq, c->max_freq, c->error, c->freq, c->phase, alpha,
                    beta, want_freq, want_phase);
        rc = 1;
    }
    dsd_neo_aligned_free(s);
    return rc;
}

/*
 * Test: deep fades are not boosted or allowed to train the Costas loop.
 */
static int
test_costas_deep_fade_does_not_boost_or_train(void) {
    static float buf[4]; /* 2 complex samples */
    buf[0] = 0.03f;
    buf[1] = 0.01f;
    buf[2] = 0.028f;
    buf[3] = 0.010f;

    demod_state* s = alloc_state();
    if (!s) {
        DSD_FPRINTF(stderr, "alloc failed\n");
        return 1;
    }
    s->lowpassed = buf;
    s->lp_len = 4;
    s->cqpsk_enable = 1;
    s->costas_state.initialized = 1;
    s->costas_state.alpha = 0.04f;
    s->costas_state.beta = 0.0002f;
    s->costas_state.max_freq = 1.0f;
    s->costas_state.min_freq = -1.0f;
    s->costas_state.error_smooth = 0.5f;

    op25_costas_loop_cc(s);

    for (int k = 0; k < 2; k++) {
        float I = buf[(size_t)k * 2];
        float Q = buf[(size_t)k * 2 + 1];
        float mag = sqrtf(I * I + Q * Q);
        if (mag > 0.05f) {
            DSD_FPRINTF(stderr, "COSTAS FADE: sample %d magnitude %f was boosted\n", k, mag);
            dsd_neo_aligned_free(s);
            return 1;
        }
    }

    if (fabsf(s->costas_state.phase) > 1.0e-7f || fabsf(s->costas_state.freq) > 1.0e-7f
        || fabsf(s->costas_state.error_smooth) > 1.0e-7f) {
        DSD_FPRINTF(stderr, "COSTAS FADE: loop trained on deep fade phase=%f freq=%f smooth=%f\n",
                    s->costas_state.phase, s->costas_state.freq, s->costas_state.error_smooth);
        dsd_neo_aligned_free(s);
        return 1;
    }
    if (s->costas_err_avg_q14 != 0 || s->costas_err_raw_avg_q14 != 0 || s->costas_conf_avg_q14 != 0
        || s->costas_zero_conf_pct != 100) {
        DSD_FPRINTF(stderr, "COSTAS FADE: metrics smooth=%d raw=%d conf=%d zero=%d\n", s->costas_err_avg_q14,
                    s->costas_err_raw_avg_q14, s->costas_conf_avg_q14, s->costas_zero_conf_pct);
        dsd_neo_aligned_free(s);
        return 1;
    }

    dsd_neo_aligned_free(s);
    return 0;
}

static float
run_single_costas_update(float mag, float* out_freq) {
    const float angle = 0.30f;
    static float buf[2];
    buf[0] = mag * cosf(angle);
    buf[1] = mag * sinf(angle);

    demod_state* s = alloc_state();
    if (!s) {
        return 0.0f;
    }
    s->lowpassed = buf;
    s->lp_len = 2;
    s->cqpsk_enable = 1;
    s->costas_state.initialized = 1;
    s->costas_state.alpha = 0.04f;
    s->costas_state.beta = 0.0002f;
    s->costas_state.max_freq = 1.0f;
    s->costas_state.min_freq = -1.0f;

    op25_costas_loop_cc(s);

    float phase = s->costas_state.phase;
    if (out_freq) {
        *out_freq = s->costas_state.freq;
    }
    dsd_neo_aligned_free(s);
    return phase;
}

/*
 * Test: marginal phasors still update Costas, but less than full-confidence samples.
 */
static int
test_costas_marginal_confidence_scales_loop_update(void) {
    float full_freq = 0.0f;
    float marginal_freq = 0.0f;
    float full_phase = run_single_costas_update(0.70f, &full_freq);
    float marginal_phase = run_single_costas_update(0.20f, &marginal_freq);

    if (!(fabsf(full_phase) > 0.001f && fabsf(full_freq) > 0.000001f)) {
        DSD_FPRINTF(stderr, "COSTAS CONF: full-confidence sample did not train phase=%f freq=%f\n", full_phase,
                    full_freq);
        return 1;
    }
    if (!(fabsf(marginal_phase) > 0.0001f && fabsf(marginal_freq) > 0.0f)) {
        DSD_FPRINTF(stderr, "COSTAS CONF: marginal sample did not train phase=%f freq=%f\n", marginal_phase,
                    marginal_freq);
        return 1;
    }
    if (!(fabsf(marginal_phase) < fabsf(full_phase) && fabsf(marginal_freq) < fabsf(full_freq))) {
        DSD_FPRINTF(stderr,
                    "COSTAS CONF: marginal update not smaller full phase=%f freq=%f marginal phase=%f freq=%f\n",
                    full_phase, full_freq, marginal_phase, marginal_freq);
        return 1;
    }

    return 0;
}

/*
 * Test: Costas smooths a sudden discriminator step before updating phase/freq.
 */
static int
test_costas_smooths_error_step(void) {
    const float angle = 0.30f;
    const float mag = 0.70f;
    static float buf[2];
    buf[0] = mag * cosf(angle);
    buf[1] = mag * sinf(angle);

    demod_state* s = alloc_state();
    if (!s) {
        DSD_FPRINTF(stderr, "alloc failed\n");
        return 1;
    }
    s->lowpassed = buf;
    s->lp_len = 2;
    s->cqpsk_enable = 1;
    s->costas_state.initialized = 1;
    s->costas_state.alpha = 0.04f;
    s->costas_state.beta = 0.0002f;
    s->costas_state.max_freq = 1.0f;
    s->costas_state.min_freq = -1.0f;
    s->costas_state.error_smooth = 0.0f;

    op25_costas_loop_cc(s);

    const float target = 0.85f * 0.85f;
    const float raw_error = target * (sinf(angle) - cosf(angle));
    const float expected_error = raw_error * 0.25f;
    const float expected_freq = s->costas_state.beta * expected_error;
    const float expected_phase = expected_freq + s->costas_state.alpha * expected_error;

    if (fabsf(s->costas_state.error_smooth - expected_error) > 1.0e-5f
        || fabsf(s->costas_state.error - expected_error) > 1.0e-5f
        || fabsf(s->costas_state.freq - expected_freq) > 1.0e-6f
        || fabsf(s->costas_state.phase - expected_phase) > 1.0e-5f) {
        DSD_FPRINTF(stderr, "COSTAS SMOOTH: err=%f smooth=%f freq=%f phase=%f expected err=%f freq=%f phase=%f\n",
                    s->costas_state.error, s->costas_state.error_smooth, s->costas_state.freq, s->costas_state.phase,
                    expected_error, expected_freq, expected_phase);
        dsd_neo_aligned_free(s);
        return 1;
    }
    int expected_raw_q14 = (int)lrintf(fabsf(raw_error) * 16384.0f);
    int expected_smooth_q14 = (int)lrintf(fabsf(expected_error) * 16384.0f);
    if (abs(s->costas_err_raw_avg_q14 - expected_raw_q14) > 1 || abs(s->costas_err_avg_q14 - expected_smooth_q14) > 1
        || s->costas_conf_avg_q14 != 16384 || s->costas_zero_conf_pct != 0) {
        DSD_FPRINTF(stderr, "COSTAS SMOOTH: metrics smooth=%d raw=%d conf=%d zero=%d expected smooth=%d raw=%d\n",
                    s->costas_err_avg_q14, s->costas_err_raw_avg_q14, s->costas_conf_avg_q14, s->costas_zero_conf_pct,
                    expected_smooth_q14, expected_raw_q14);
        dsd_neo_aligned_free(s);
        return 1;
    }

    dsd_neo_aligned_free(s);
    return 0;
}

/*
 * Test: abrupt discriminator kicks reduce the Costas smoothing gain.
 */
static int
test_costas_adapts_smoothing_for_phase_kick(void) {
    const float angle = 0.30f;
    const float mag = 0.70f;
    const float seed_error = 0.05f;
    static float buf[2];
    buf[0] = mag * cosf(angle);
    buf[1] = mag * sinf(angle);

    demod_state* s = alloc_state();
    if (!s) {
        DSD_FPRINTF(stderr, "alloc failed\n");
        return 1;
    }
    s->lowpassed = buf;
    s->lp_len = 2;
    s->cqpsk_enable = 1;
    s->costas_state.initialized = 1;
    s->costas_state.alpha = 0.04f;
    s->costas_state.beta = 0.0002f;
    s->costas_state.max_freq = 1.0f;
    s->costas_state.min_freq = -1.0f;
    s->costas_state.error_smooth = seed_error;

    op25_costas_loop_cc(s);

    const float target = 0.85f * 0.85f;
    const float raw_error = target * (sinf(angle) - cosf(angle));
    const float fixed_error = seed_error + 0.25f * (raw_error - seed_error);
    const float expected_error = seed_error + 0.10f * (raw_error - seed_error);
    const float expected_freq = s->costas_state.beta * expected_error;
    const float expected_phase = expected_freq + s->costas_state.alpha * expected_error;

    if (fabsf(s->costas_state.error_smooth - expected_error) > 1.0e-5f
        || fabsf(s->costas_state.error - expected_error) > 1.0e-5f
        || fabsf(s->costas_state.freq - expected_freq) > 1.0e-6f
        || fabsf(s->costas_state.phase - expected_phase) > 1.0e-5f
        || fabsf(s->costas_state.error_smooth - fixed_error) < 0.01f) {
        DSD_FPRINTF(stderr,
                    "COSTAS ADAPT: err=%f smooth=%f freq=%f phase=%f expected err=%f freq=%f phase=%f fixed=%f\n",
                    s->costas_state.error, s->costas_state.error_smooth, s->costas_state.freq, s->costas_state.phase,
                    expected_error, expected_freq, expected_phase, fixed_error);
        dsd_neo_aligned_free(s);
        return 1;
    }

    dsd_neo_aligned_free(s);
    return 0;
}

/*
 * Test: TED state is properly initialized by the combined block.
 */
static int
test_ted_initialization(void) {
    const int sps = 5;
    const int pairs = 100;
    float* buf = (float*)malloc((size_t)pairs * 2 * sizeof(float));
    if (!buf) {
        DSD_FPRINTF(stderr, "alloc failed\n");
        return 1;
    }

    for (int k = 0; k < pairs; k++) {
        buf[(size_t)k * 2 + 0] = 0.5f;
        buf[(size_t)k * 2 + 1] = 0.5f;
    }

    demod_state* s = alloc_state();
    if (!s) {
        DSD_FPRINTF(stderr, "state alloc failed\n");
        free(buf);
        return 1;
    }
    s->cqpsk_enable = 1;
    s->lowpassed = buf;
    s->lp_len = pairs * 2;
    s->ted_sps = sps;
    s->ted_gain = 0.025f;
    s->cqpsk_diff_prev_r = 1.0f;
    s->cqpsk_diff_prev_j = 0.0f;

    /* TED state should be zero-initialized */
    if (s->ted_state.omega != 0.0f) {
        DSD_FPRINTF(stderr, "TED: omega should start at 0 before call\n");
        free(buf);
        dsd_neo_aligned_free(s);
        return 1;
    }

    op25_gardner_cc(s);

    /* After call, TED state should be initialized */
    if (s->ted_state.omega < 1.0f) {
        DSD_FPRINTF(stderr, "TED: omega not initialized after call (omega=%f)\n", s->ted_state.omega);
        free(buf);
        dsd_neo_aligned_free(s);
        return 1;
    }

    if (s->ted_state.twice_sps < 2) {
        DSD_FPRINTF(stderr, "TED: twice_sps not initialized (twice_sps=%d)\n", s->ted_state.twice_sps);
        free(buf);
        dsd_neo_aligned_free(s);
        return 1;
    }

    free(buf);
    dsd_neo_aligned_free(s);
    return 0;
}

/*
 * Test: OP25 Gardner omega clamp is absolute, not scaled by SPS.
 *
 * P25P2 at 48 kHz runs at 8 samples/symbol. OP25 clips the timing period to
 * omega_mid +/- 0.002 samples. Scaling that window by SPS lets the loop hunt
 * several times wider and smears marginal TDMA constellations.
 */
static int
test_gardner_omega_absolute_clamp_p25p2(void) {
    const int sps = 8;
    const int pairs = 512 * sps;
    float* buf = (float*)malloc((size_t)pairs * 2 * sizeof(float));
    if (!buf) {
        DSD_FPRINTF(stderr, "alloc failed\n");
        return 1;
    }

    for (int k = 0; k < pairs; k++) {
        int sym = k / sps;
        float sign_i = (sym & 1) ? -1.0f : 1.0f;
        float sign_q = (sym & 2) ? -1.0f : 1.0f;
        float frac = (float)(k % sps) / (float)sps;
        buf[(size_t)k * 2 + 0] = sign_i * (0.3f + 0.7f * frac);
        buf[(size_t)k * 2 + 1] = sign_q * (0.9f - 0.5f * frac);
    }

    demod_state* s = alloc_state();
    if (!s) {
        DSD_FPRINTF(stderr, "state alloc failed\n");
        free(buf);
        return 1;
    }
    s->cqpsk_enable = 1;
    s->lowpassed = buf;
    s->lp_len = pairs * 2;
    s->ted_sps = sps;
    s->ted_gain = 1.0f; /* force the clamp to engage if the error is nonzero */

    op25_gardner_cc(s);

    float omega_delta = fabsf(s->ted_state.omega - (float)sps);
    if (omega_delta > 0.0021f) {
        DSD_FPRINTF(stderr, "GARDNER: omega delta %f exceeds OP25 absolute clamp\n", omega_delta);
        free(buf);
        dsd_neo_aligned_free(s);
        return 1;
    }

    free(buf);
    dsd_neo_aligned_free(s);
    return 0;
}

static int
expect_p25p2_tracking_gain_after_lock(const char* label, float ted_gain, int ted_gain_is_set, float expected_gain) {
    dsd_test_unsetenv("DSD_NEO_TED_GAIN");
    dsd_neo_config_init();

    const int sps = 8;
    const int pairs = 64 * sps;
    float* buf = (float*)malloc((size_t)pairs * 2 * sizeof(float));
    if (!buf) {
        DSD_FPRINTF(stderr, "alloc failed\n");
        return 1;
    }

    for (int k = 0; k < pairs; k++) {
        buf[(size_t)k * 2 + 0] = 0.6f;
        buf[(size_t)k * 2 + 1] = 0.2f;
    }

    demod_state* s = alloc_state();
    if (!s) {
        DSD_FPRINTF(stderr, "state alloc failed\n");
        free(buf);
        return 1;
    }
    s->cqpsk_enable = 1;
    s->lowpassed = buf;
    s->lp_len = pairs * 2;
    s->rate_out = 48000;
    s->complex_rate = 48000;
    s->ted_sps = sps;
    s->ted_gain = ted_gain;
    s->ted_gain_is_set = ted_gain_is_set;
    s->ted_state.lock_count = 240;
    s->ted_state.lock_accum = 24.0f;

    op25_gardner_cc(s);

    if (fabsf(s->ted_effective_gain - expected_gain) > 0.0001f) {
        DSD_FPRINTF(stderr, "%s: got effective TED gain %.6f want %.6f\n", label, s->ted_effective_gain, expected_gain);
        free(buf);
        dsd_neo_aligned_free(s);
        return 1;
    }

    free(buf);
    dsd_neo_aligned_free(s);
    return 0;
}

/*
 * Test: P25P2 uses a lower effective Gardner gain after initial acquisition
 * when TED gain is still the automatic default.
 */
static int
test_p25p2_tracking_gain_reduces_after_lock(void) {
    return expect_p25p2_tracking_gain_after_lock("P25P2 automatic gain", 0.025f, 0, 0.018f);
}

/*
 * Test: Runtime/UI TED gain changes remain hard overrides after P25P2 lock.
 */
static int
test_p25p2_tracking_gain_honors_runtime_override_after_lock(void) {
    return expect_p25p2_tracking_gain_after_lock("P25P2 runtime TED gain", 0.031f, 1, 0.031f);
}

/*
 * Test: the TETRA chain's Gardner keeps its own gain, 0.07, when none was set, and a set one when one was; it is not
 * lowered once locked (a block's decision).
 */
static int
expect_tetra_chain_gain(const char* label, float ted_gain, int ted_gain_is_set, float expected_gain) {
    dsd_test_unsetenv("DSD_NEO_TED_GAIN");
    dsd_neo_config_init();
    const int sps = 4;
    const int pairs = 64 * sps;
    std::vector<float> buf((size_t)pairs * 2U);
    for (int k = 0; k < pairs; k++) {
        buf[(size_t)k * 2U] = 0.6f;
        buf[((size_t)k * 2U) + 1U] = 0.2f;
    }
    demod_state* s = alloc_state();
    if (!s) {
        DSD_FPRINTF(stderr, "state alloc failed\n");
        return 1;
    }
    s->cqpsk_enable = 1;
    s->tetra_chain = 1;
    s->lowpassed = buf.data();
    s->lp_len = pairs * 2;
    s->rate_out = 72000;
    s->complex_rate = 72000;
    s->ted_sps = sps;
    s->ted_gain = ted_gain;
    s->ted_gain_is_set = ted_gain_is_set;
    s->ted_state.lock_count = 240;
    s->ted_state.lock_accum = 24.0f; /* locked: off the chain the gain would drop to 0.018 */
    op25_gardner_cc(s);
    const float got = s->ted_effective_gain;
    dsd_neo_aligned_free(s);
    if (fabsf(got - expected_gain) > 0.0001f) {
        DSD_FPRINTF(stderr, "%s: got effective TED gain %.6f want %.6f\n", label, got, expected_gain);
        return 1;
    }
    return 0;
}

static int
test_tetra_chain_gardner_gain(void) {
    int rc = 0;
    rc |= expect_tetra_chain_gain("TETRA chain default gain", 0.025f, 0, 0.07f);
    rc |= expect_tetra_chain_gain("TETRA chain set gain", 0.031f, 1, 0.031f);
    return rc;
}

/* Whether the decoder has proven P25 for the timing loop (demod_state::p25_timing_proof): no proof, a proof on the
 * current tuning generation, or one of a generation a tune has since left (stale). */
namespace {
enum gardner_p25_proof { P25_PROOF_NONE = 0, P25_PROOF_CURRENT = 1, P25_PROOF_STALE = 2 };

struct gardner_gain_case {
    const char* label;
    int symbol_rate;
    int sps;
    int lock_count;
    float lock_accum;
    float ted_gain;
    int ted_gain_is_set;
    const char* env_gain; /* DSD_NEO_TED_GAIN, or NULL */
    int tetra_chain;
    gardner_p25_proof proof;
    float want;
};
} // namespace

static void
gardner_set_p25_proof(demod_state* s, gardner_p25_proof proof) {
    if (proof == P25_PROOF_NONE) {
        s->p25_timing_proof.store(0U);
        return;
    }
    s->p25_timing_proof.store(dsd_trunk_tuning_generation() + 1U);
    if (proof == P25_PROOF_STALE) {
        dsd_trunk_tuning_generation_advance(); /* a tune completed since the proof */
    }
}

/* One 64-symbol block of a constant through op25_gardner_cc() under @p c; returns whether the effective gain is the
 * one @p c wants. */
static int
expect_gardner_gain(const gardner_gain_case& c) {
    if (c.env_gain) {
        dsd_test_setenv("DSD_NEO_TED_GAIN", c.env_gain, 1);
    } else {
        dsd_test_unsetenv("DSD_NEO_TED_GAIN");
    }
    dsd_neo_config_init();
    const int pairs = 64 * c.sps;
    std::vector<float> buf((size_t)pairs * 2U);
    for (int k = 0; k < pairs; k++) {
        buf[(size_t)k * 2U] = 0.6f;
        buf[((size_t)k * 2U) + 1U] = 0.2f;
    }
    demod_state* s = alloc_state();
    if (!s) {
        DSD_FPRINTF(stderr, "state alloc failed\n");
        return 1;
    }
    s->cqpsk_enable = 1;
    s->tetra_chain = c.tetra_chain;
    s->lowpassed = buf.data();
    s->lp_len = pairs * 2;
    s->complex_rate = c.symbol_rate * c.sps;
    s->rate_out = s->complex_rate;
    s->ted_sps = c.sps;
    s->ted_gain = c.ted_gain;
    s->ted_gain_is_set = c.ted_gain_is_set;
    s->ted_state.lock_count = c.lock_count;
    s->ted_state.lock_accum = c.lock_accum;
    gardner_set_p25_proof(s, c.proof);
    op25_gardner_cc(s);
    const float got = s->ted_effective_gain;
    dsd_neo_aligned_free(s);
    dsd_test_unsetenv("DSD_NEO_TED_GAIN");
    dsd_neo_config_init();
    if (fabsf(got - c.want) > 0.0001f) {
        DSD_FPRINTF(stderr, "%s: got effective TED gain %.6f want %.6f\n", c.label, got, c.want);
        return 1;
    }
    return 0;
}

/*
 * Test: once locked (240 processed symbols whose lock metric averages 0.05 or more) the Gardner steps to 0.01 at 4800
 * and 6000 sym/s while the decoder has proven P25 on the current tune. Without that proof, or with a stale one (another
 * tuning generation), it keeps the gains it had before the proof existed: 0.025 at 4800, 0.018 at 6000 once locked.
 * Acquisition (before the lock condition) keeps 0.025 with the proof. A set gain (the demod's
 * alone: DSD_NEO_TED_GAIN reaches it through the options, at the start) holds with it, and so does every TETRA gain: the chain's 0.07 and a fallback stream's 0.018 at 18000 sym/s (TETRA never
 * proves P25, but a proof left over must not reach it).
 */
static int
test_gardner_p25_proven_lock_gain(void) {
    static const gardner_gain_case cases[] = {
        {"P25p1 proven, locked", 4800, 10, 240, 24.0f, 0.025f, 0, NULL, 0, P25_PROOF_CURRENT, 0.01f},
        {"P25p2 proven, locked", 6000, 8, 240, 24.0f, 0.025f, 0, NULL, 0, P25_PROOF_CURRENT, 0.01f},
        {"P25p1 proven, locked, 24 kHz", 4800, 5, 4000, 400.0f, 0.025f, 0, NULL, 0, P25_PROOF_CURRENT, 0.01f},
        {"P25p2 proven, locked, 24 kHz", 6000, 4, 4000, 400.0f, 0.025f, 0, NULL, 0, P25_PROOF_CURRENT, 0.01f},
        {"P25p1 unproven, locked", 4800, 10, 240, 24.0f, 0.025f, 0, NULL, 0, P25_PROOF_NONE, 0.025f},
        {"P25p2 unproven, locked", 6000, 8, 240, 24.0f, 0.025f, 0, NULL, 0, P25_PROOF_NONE, 0.018f},
        {"P25p1 stale proof, locked", 4800, 10, 240, 24.0f, 0.025f, 0, NULL, 0, P25_PROOF_STALE, 0.025f},
        {"P25p2 stale proof, locked", 6000, 8, 240, 24.0f, 0.025f, 0, NULL, 0, P25_PROOF_STALE, 0.018f},
        {"P25p1 proven, 239 symbols", 4800, 10, 239, 239.0f, 0.025f, 0, NULL, 0, P25_PROOF_CURRENT, 0.025f},
        {"P25p2 proven, 239 symbols", 6000, 8, 239, 239.0f, 0.025f, 0, NULL, 0, P25_PROOF_CURRENT, 0.025f},
        {"P25p1 proven, metric below 0.05", 4800, 10, 1000, 49.0f, 0.025f, 0, NULL, 0, P25_PROOF_CURRENT, 0.025f},
        {"P25p2 proven, metric below 0.05", 6000, 8, 1000, 49.0f, 0.025f, 0, NULL, 0, P25_PROOF_CURRENT, 0.025f},
        {"P25p1 proven, set gain", 4800, 10, 240, 24.0f, 0.031f, 1, NULL, 0, P25_PROOF_CURRENT, 0.031f},
        {"P25p2 proven, set gain", 6000, 8, 240, 24.0f, 0.031f, 1, NULL, 0, P25_PROOF_CURRENT, 0.031f},
        {"P25p2 proven, a variable the start did not take", 6000, 8, 240, 24.0f, 0.025f, 0, "0.04", 0,
         P25_PROOF_CURRENT, 0.01f},
        {"TETRA chain proven", 18000, 4, 240, 24.0f, 0.025f, 0, NULL, 1, P25_PROOF_CURRENT, 0.07f},
        {"TETRA chain proven, set gain", 18000, 4, 240, 24.0f, 0.031f, 1, NULL, 1, P25_PROOF_CURRENT, 0.031f},
        {"TETRA fallback proven", 18000, 4, 240, 24.0f, 0.025f, 0, NULL, 0, P25_PROOF_CURRENT, 0.018f},
        {"TETRA fallback proven, 3 sps", 18000, 3, 240, 24.0f, 0.025f, 0, NULL, 0, P25_PROOF_CURRENT, 0.018f},
    };
    int rc = 0;
    for (const gardner_gain_case& c : cases) {
        rc |= expect_gardner_gain(c);
    }
    return rc;
}

/* Diagonal QPSK symbols at @p sps samples each, linearly interpolated between symbol centres. */
static std::vector<float>
gardner_qpsk_stream(int sps, int n_syms) {
    std::vector<float> sym_r((size_t)n_syms + 1U);
    std::vector<float> sym_j((size_t)n_syms + 1U);
    uint32_t lcg = 0x13579BDFu;
    for (int k = 0; k <= n_syms; k++) {
        lcg = lcg * 1664525u + 1013904223u;
        sym_r[(size_t)k] = (lcg & 0x10000u) ? 0.7f : -0.7f;
        sym_j[(size_t)k] = (lcg & 0x20000u) ? 0.7f : -0.7f;
    }
    std::vector<float> iq((size_t)n_syms * (size_t)sps * 2U);
    for (int n = 0; n < n_syms * sps; n++) {
        const int k = n / sps;
        const float f = (float)(n % sps) / (float)sps;
        iq[(size_t)n * 2U] = (1.0f - f) * sym_r[(size_t)k] + f * sym_r[(size_t)k + 1];
        iq[((size_t)n * 2U) + 1U] = (1.0f - f) * sym_j[(size_t)k] + f * sym_j[(size_t)k + 1];
    }
    return iq;
}

/*
 * Test: the proof is read once per block, at its start, like the lock: a stream of 50-symbol blocks acquires at 0.025,
 * steps to 0.01 at the first block that starts locked with the proof, goes back to the unproven gain at the first block
 * after the decoder withdraws the proof, to 0.01 again after it proves P25 anew, and back once a tune leaves the proof
 * stale. Each block's gain is the one the lock and the proof at its start decide.
 */
/* The decoder's doing before block @p b: it withdraws the proof before block 9 (a profile change, say), proves P25
 * again before block 11 (a TSBK that passed its CRC), and a tune completes before block 13, leaving the proof stale. Returns
 * whether the proof holds for block @p b. */
static int
gardner_p25_proof_at_block(demod_state* s, int b) {
    if (b == 9) {
        gardner_set_p25_proof(s, P25_PROOF_NONE);
    } else if (b == 11) {
        gardner_set_p25_proof(s, P25_PROOF_CURRENT);
    } else if (b == 13) {
        dsd_trunk_tuning_generation_advance();
    }
    return (b < 9 || (b >= 11 && b < 13)) ? 1 : 0;
}

/* Whether the lock condition holds at the start of the next block. */
static int
gardner_block_starts_locked(const demod_state* s) {
    const int count = s->ted_state.lock_count;
    return count >= 240 && s->ted_state.lock_accum / (float)count >= 0.05f;
}

static int
gardner_p25_proof_blocks(int symbol_rate, int sps, float unproven_locked) {
    dsd_test_unsetenv("DSD_NEO_TED_GAIN");
    dsd_neo_config_init();
    const int block_syms = 50;
    const int blocks = 16;
    const std::vector<float> stream = gardner_qpsk_stream(sps, block_syms * blocks);
    demod_state* s = alloc_state();
    if (!s) {
        DSD_FPRINTF(stderr, "state alloc failed\n");
        return 1;
    }
    s->cqpsk_enable = 1;
    s->complex_rate = symbol_rate * sps;
    s->rate_out = s->complex_rate;
    s->ted_sps = sps;
    s->ted_gain = 0.025f;
    gardner_set_p25_proof(s, P25_PROOF_CURRENT);
    std::vector<float> work((size_t)block_syms * (size_t)sps * 2U);
    int rc = 0;
    int proven_blocks = 0;
    int acquiring_blocks = 0;
    for (int b = 0; b < blocks; b++) {
        const int proven = gardner_p25_proof_at_block(s, b);
        const int locked = gardner_block_starts_locked(s);
        const float want = !locked ? 0.025f : (proven ? 0.01f : unproven_locked);
        DSD_MEMCPY(work.data(), stream.data() + (size_t)b * work.size(), work.size() * sizeof(float));
        s->lowpassed = work.data();
        s->lp_len = (int)work.size();
        op25_gardner_cc(s);
        if (fabsf(s->ted_effective_gain - want) > 0.0001f) {
            DSD_FPRINTF(stderr, "GARDNER P25 PROOF %d sym/s block %d: gain %.6f want %.6f (locked %d proven %d)\n",
                        symbol_rate, b, s->ted_effective_gain, want, locked, proven);
            rc = 1;
        }
        proven_blocks += locked && proven;
        acquiring_blocks += !locked;
    }
    dsd_neo_aligned_free(s);
    /* Not vacuous: the stream acquired, then locked with the proof before it was withdrawn and after it came back. */
    if (acquiring_blocks == 0 || proven_blocks < 3) {
        DSD_FPRINTF(stderr, "GARDNER P25 PROOF %d sym/s: %d acquiring and %d proven locked blocks\n", symbol_rate,
                    acquiring_blocks, proven_blocks);
        rc = 1;
    }
    return rc;
}

static int
test_gardner_p25_proof_per_block(void) {
    int rc = 0;
    rc |= gardner_p25_proof_blocks(4800, 5, 0.025f);
    rc |= gardner_p25_proof_blocks(6000, 4, 0.018f);
    return rc;
}

/*
 * Test: on the TETRA chain a Costas phase driven past its +-pi/2 rail steps a quarter turn back, to the same lock of the
 * quarter-turn detector, and the loop settles there; it is not pinned at the rail with its frequency wound up. The
 * symbols carry a differential rotation that ramps from 0 to 100 degrees, as a fast carrier pull-in sweeps it, and then
 * holds. Off the chain the clamp is unchanged.
 */
static int
costas_after_ramp(int tetra_chain, float* phase, float* freq, double* rms_err_deg) {
    const int ramp = 3000;
    const int hold = 6000;
    const int total = ramp + hold;
    std::vector<float> buf((size_t)total * 2U);
    uint32_t lcg = 0x1234u;
    for (int n = 0; n < total; n++) {
        lcg = lcg * 1664525u + 1013904223u;
        const double quad = (double)((lcg >> 16) & 3u);
        const double rot = (100.0 * M_PI / 180.0) * (n < ramp ? (double)n / (double)ramp : 1.0);
        const double a = M_PI / 4.0 + quad * M_PI / 2.0 + rot;
        buf[(size_t)n * 2U] = (float)(0.85 * cos(a));
        buf[((size_t)n * 2U) + 1U] = (float)(0.85 * sin(a));
    }
    demod_state* s = alloc_state();
    if (!s) {
        DSD_FPRINTF(stderr, "state alloc failed\n");
        return 1;
    }
    s->cqpsk_enable = 1;
    s->tetra_chain = tetra_chain;
    const int block = 500;
    double err2 = 0.0;
    int counted = 0;
    for (int b = 0; b < total; b += block) {
        s->lowpassed = buf.data() + (size_t)b * 2U;
        s->lp_len = block * 2;
        op25_costas_loop_cc(s);
        for (int k = 0; k < block && b >= total - 2000; k++) {
            /* The output's distance from the nearest diagonal, over the last 2000 symbols. */
            const float* o = s->lowpassed + (size_t)k * 2U;
            const double ang = atan2((double)o[1], (double)o[0]);
            double e = fmod(ang - M_PI / 4.0, M_PI / 2.0);
            e = e > M_PI / 4.0 ? e - M_PI / 2.0 : (e < -M_PI / 4.0 ? e + M_PI / 2.0 : e);
            err2 += e * e;
            counted++;
        }
    }
    *phase = s->costas_state.phase;
    *freq = s->costas_state.freq;
    *rms_err_deg = counted > 0 ? sqrt(err2 / counted) * 180.0 / M_PI : 1e9;
    dsd_neo_aligned_free(s);
    return 0;
}

static int
test_tetra_chain_costas_steps_off_rail(void) {
    float phase = 0.0f;
    float freq = 0.0f;
    double err = 0.0;
    if (costas_after_ramp(1, &phase, &freq, &err) != 0) {
        return 1;
    }
    DSD_FPRINTF(stdout, "COSTAS TETRA rail: phase %.3f rad, freq %.5f rad/sym, rms error %.2f deg\n", phase, freq, err);
    int rc = 0;
    /* Settled a quarter turn back: 100 - 90 = 10 degrees. */
    if (fabsf(phase - (float)(10.0 * M_PI / 180.0)) > 0.05f || fabsf(freq) > 0.002f || err > 5.0) {
        DSD_FPRINTF(stderr, "COSTAS TETRA rail: phase %f freq %f rms %.2f deg\n", phase, freq, err);
        rc = 1;
    }
    float p25_phase = 0.0f;
    float p25_freq = 0.0f;
    double p25_err = 0.0;
    if (costas_after_ramp(0, &p25_phase, &p25_freq, &p25_err) != 0) {
        return 1;
    }
    DSD_FPRINTF(stdout, "COSTAS off the TETRA chain: phase %.3f rad, freq %.5f rad/sym, rms error %.2f deg\n",
                p25_phase, p25_freq, p25_err);
    if (fabsf(p25_phase - (float)(M_PI / 2.0)) > 0.001f) {
        DSD_FPRINTF(stderr, "COSTAS off the TETRA chain: phase %f, want the pi/2 clamp\n", p25_phase);
        rc = 1;
    }
    return rc;
}

/*
 * Test: diff phasor guard paths leave state untouched when there is no full
 * complex sample to process.
 */
static int
test_diff_phasor_short_block_preserves_state(void) {
    op25_diff_phasor_cc(NULL);

    static float buf[2] = {0.25f, -0.5f};
    demod_state* s = alloc_state();
    if (!s) {
        DSD_FPRINTF(stderr, "alloc failed\n");
        return 1;
    }
    s->lowpassed = buf;
    s->lp_len = 1;
    s->cqpsk_diff_prev_r = 0.4f;
    s->cqpsk_diff_prev_j = -0.7f;

    op25_diff_phasor_cc(s);

    if (buf[0] != 0.25f || buf[1] != -0.5f || s->cqpsk_diff_prev_r != 0.4f || s->cqpsk_diff_prev_j != -0.7f) {
        DSD_FPRINTF(stderr, "DIFF GUARD: short block changed buf=(%f,%f) prev=(%f,%f)\n", buf[0], buf[1],
                    s->cqpsk_diff_prev_r, s->cqpsk_diff_prev_j);
        dsd_neo_aligned_free(s);
        return 1;
    }

    dsd_neo_aligned_free(s);
    return 0;
}

/*
 * Test: unsafe Costas loop state is clamped before and after a symbol update.
 */
static int
test_costas_clamps_initial_phase_and_frequency(void) {
    static float buf[4] = {0.7f, 0.0f, 0.0f, -0.7f};
    demod_state* s = alloc_state();
    if (!s) {
        DSD_FPRINTF(stderr, "alloc failed\n");
        return 1;
    }
    s->lowpassed = buf;
    s->lp_len = 4;
    s->cqpsk_enable = 1;
    s->costas_state.initialized = 1;
    s->costas_state.phase = 10.0f;
    s->costas_state.freq = 2.0f;
    s->costas_state.alpha = 0.0f;
    s->costas_state.beta = 0.0f;
    s->costas_state.max_freq = 1.0f;
    s->costas_state.min_freq = -1.0f;

    op25_costas_loop_cc(s);

    if (fabsf(s->costas_state.phase - (float)(M_PI / 2.0)) > 0.001f || s->costas_state.freq != 1.0f
        || !std::isfinite(buf[0]) || !std::isfinite(buf[1])) {
        DSD_FPRINTF(stderr, "COSTAS CLAMP: high clamp phase=%f freq=%f out=(%f,%f)\n", s->costas_state.phase,
                    s->costas_state.freq, buf[0], buf[1]);
        dsd_neo_aligned_free(s);
        return 1;
    }

    buf[0] = 0.7f;
    buf[1] = 0.0f;
    s->lp_len = 2;
    s->costas_state.phase = -10.0f;
    s->costas_state.freq = -2.0f;

    op25_costas_loop_cc(s);

    if (fabsf(s->costas_state.phase + (float)(M_PI / 2.0)) > 0.001f || s->costas_state.freq != -1.0f) {
        DSD_FPRINTF(stderr, "COSTAS CLAMP: low clamp phase=%f freq=%f\n", s->costas_state.phase, s->costas_state.freq);
        dsd_neo_aligned_free(s);
        return 1;
    }

    dsd_neo_aligned_free(s);
    return 0;
}

/*
 * Test: non-finite detector magnitudes do not train the loop and are reported
 * as zero-confidence samples.
 */
static int
test_costas_nonfinite_sample_is_rejected(void) {
    static float buf[2] = {INFINITY, 0.5f};
    demod_state* s = alloc_state();
    if (!s) {
        DSD_FPRINTF(stderr, "alloc failed\n");
        return 1;
    }
    s->lowpassed = buf;
    s->lp_len = 2;
    s->cqpsk_enable = 1;
    s->costas_state.initialized = 1;
    s->costas_state.phase = 0.2f;
    s->costas_state.freq = 0.1f;
    s->costas_state.alpha = 0.04f;
    s->costas_state.beta = 0.0002f;
    s->costas_state.max_freq = 1.0f;
    s->costas_state.min_freq = -1.0f;

    op25_costas_loop_cc(s);

    if (buf[0] != 0.0f || buf[1] != 0.0f || s->costas_state.error != 0.0f || s->costas_state.error_smooth != 0.0f
        || s->costas_conf_avg_q14 != 0 || s->costas_zero_conf_pct != 100) {
        DSD_FPRINTF(stderr, "COSTAS NONFINITE: out=(%f,%f) err=%f smooth=%f conf=%d zero=%d\n", buf[0], buf[1],
                    s->costas_state.error, s->costas_state.error_smooth, s->costas_conf_avg_q14,
                    s->costas_zero_conf_pct);
        dsd_neo_aligned_free(s);
        return 1;
    }

    dsd_neo_aligned_free(s);
    return 0;
}

static demod_state*
costas_guard_state(float* buf, int pairs) {
    demod_state* s = alloc_state();
    if (s) {
        s->lowpassed = buf;
        s->lp_len = pairs * 2;
        s->cqpsk_enable = 1;
        s->costas_state.initialized = 1;
        s->costas_state.phase = 0.2f;
        s->costas_state.freq = 0.01f;
        s->costas_state.alpha = 0.04f;
        s->costas_state.beta = 0.0002f;
        s->costas_state.max_freq = 1.0f;
        s->costas_state.min_freq = -1.0f;
    }
    return s;
}

static int
costas_guard_states_match(const char* label, const demod_state* got, const demod_state* want) {
    const dsd_costas_loop_state_t* g = &got->costas_state;
    const dsd_costas_loop_state_t* w = &want->costas_state;
    if (!stored_float_is_finite(&g->phase) || !stored_float_is_finite(&g->freq) || !stored_float_is_finite(&g->error)
        || !stored_float_is_finite(&g->error_smooth)) {
        DSD_FPRINTF(stderr, "COSTAS GUARD %s: loop state is not finite\n", label);
        return 1;
    }
    if (!(fabsf(g->phase - w->phase) <= 0.0f) || !(fabsf(g->freq - w->freq) <= 0.0f)
        || !(fabsf(g->error - w->error) <= 0.0f) || !(fabsf(g->error_smooth - w->error_smooth) <= 0.0f)
        || got->costas_err_avg_q14 != want->costas_err_avg_q14
        || got->costas_err_raw_avg_q14 != want->costas_err_raw_avg_q14
        || got->costas_conf_avg_q14 != want->costas_conf_avg_q14
        || got->costas_zero_conf_pct != want->costas_zero_conf_pct) {
        DSD_FPRINTF(
            stderr, "COSTAS GUARD %s: phase %f/%f freq %f/%f err %f/%f smooth %f/%f metrics %d/%d %d/%d %d/%d %d/%d\n",
            label, (double)g->phase, (double)w->phase, (double)g->freq, (double)w->freq, (double)g->error,
            (double)w->error, (double)g->error_smooth, (double)w->error_smooth, got->costas_err_avg_q14,
            want->costas_err_avg_q14, got->costas_err_raw_avg_q14, want->costas_err_raw_avg_q14,
            got->costas_conf_avg_q14, want->costas_conf_avg_q14, got->costas_zero_conf_pct, want->costas_zero_conf_pct);
        return 1;
    }
    return 0;
}

/*
 * Test: a Costas sample with a NaN, an infinite or a 2^60-or-larger component,
 * amid good ones, goes out as 0 and moves the loop exactly as a zero sample
 * would (no training, error smoothing restarted), and the largest float below
 * 2^60 is still normalized.
 */
static int
test_costas_out_of_range_samples_act_as_zero(void) {
    enum { kPairs = 7 };

    static const float good[kPairs * 2] = {0.6f, 0.6f, 0.0f, 0.5f, 0.5f, 0.0f, 0.0f,
                                           0.5f, 0.5f, 0.0f, 0.5f, 0.0f, 0.6f, -0.6f};
    static float buf[kPairs * 2];
    static float ref[kPairs * 2];
    DSD_MEMCPY(buf, good, sizeof(buf));
    DSD_MEMCPY(ref, good, sizeof(ref));
    /* Pairs 1 to 4, (NaN, 0.5), (0.5, -Inf), (2^60, 0.5) and (0.5, 1e30), are out of range; pair 5,
     * (0.5, -(2^60 - ulp)), is in. The reference zeroes pairs 1 to 4. */
    store_float_bits(&buf[2], kBitsQuietNan);
    store_float_bits(&buf[5], kBitsNegInf);
    store_float_bits(&buf[6], kBitsTwoPow60);
    store_float_bits(&buf[9], kBitsOneE30);
    store_float_bits(&buf[11], kBitsBelowTwoPow60 | 0x80000000u);
    store_float_bits(&ref[11], kBitsBelowTwoPow60 | 0x80000000u);
    for (int k = 2; k < 10; k++) {
        ref[k] = 0.0f;
    }

    demod_state* s = costas_guard_state(buf, kPairs);
    demod_state* r = costas_guard_state(ref, kPairs);
    if (!s || !r) {
        DSD_FPRINTF(stderr, "alloc failed\n");
        dsd_neo_aligned_free(s);
        dsd_neo_aligned_free(r);
        return 1;
    }
    op25_costas_loop_cc(s);
    op25_costas_loop_cc(r);

    int rc = costas_guard_states_match("mixed block", s, r);
    if (!stored_floats_are_finite(buf, sizeof(buf) / sizeof(buf[0]))) {
        DSD_FPRINTF(stderr, "COSTAS GUARD: output is not finite\n");
        rc = 1;
    }
    for (int k = 2; k < 10 && rc == 0; k++) {
        if (fabsf(buf[k]) > 0.0f) {
            DSD_FPRINTF(stderr, "COSTAS GUARD: rejected output [%d] = %f, want 0\n", k, (double)buf[k]);
            rc = 1;
        }
    }
    for (int k = 0; k < kPairs * 2 && rc == 0; k++) {
        if (!(fabsf(buf[k] - ref[k]) <= 0.0f)) {
            DSD_FPRINTF(stderr, "COSTAS GUARD: output [%d] = %f, zero-sample reference %f\n", k, (double)buf[k],
                        (double)ref[k]);
            rc = 1;
        }
    }
    const float mag5 = sqrtf(buf[10] * buf[10] + buf[11] * buf[11]);
    if (rc == 0 && !(fabsf(mag5 - 0.85f * 0.85f) <= 1.0e-4f)) {
        DSD_FPRINTF(stderr, "COSTAS GUARD: in-range pair 5 magnitude %f, want %f\n", (double)mag5, 0.85 * 0.85);
        rc = 1;
    }
    if (rc == 0 && s->costas_zero_conf_pct != 57) { /* 4 of 7 */
        DSD_FPRINTF(stderr, "COSTAS GUARD: zero-confidence %d%%, want 57%%\n", s->costas_zero_conf_pct);
        rc = 1;
    }

    dsd_neo_aligned_free(s);
    dsd_neo_aligned_free(r);
    return rc;
}

/*
 * Test: a non-finite persisted Costas phase or smoothed error restarts at 0,
 * exactly as a loop whose state holds 0 there.
 */
static int
test_costas_nonfinite_state_restarts_at_zero(void) {
    static const uint32_t phase_bits[2] = {kBitsQuietNan, kBitsNegInf};
    static const uint32_t smooth_bits[2] = {kBitsPosInf, kBitsQuietNan};
    int rc = 0;
    for (int v = 0; v < 2 && rc == 0; v++) {
        static float buf[4];
        static float ref[4];
        static const float in[4] = {0.5f, 0.45f, -0.4f, 0.55f};
        DSD_MEMCPY(buf, in, sizeof(buf));
        DSD_MEMCPY(ref, in, sizeof(ref));
        demod_state* s = costas_guard_state(buf, 2);
        demod_state* r = costas_guard_state(ref, 2);
        if (!s || !r) {
            DSD_FPRINTF(stderr, "alloc failed\n");
            dsd_neo_aligned_free(s);
            dsd_neo_aligned_free(r);
            return 1;
        }
        store_float_bits(&s->costas_state.phase, phase_bits[v]);
        store_float_bits(&s->costas_state.error_smooth, smooth_bits[v]);
        r->costas_state.phase = 0.0f;
        r->costas_state.error_smooth = 0.0f;
        op25_costas_loop_cc(s);
        op25_costas_loop_cc(r);
        rc = costas_guard_states_match(v == 0 ? "NaN phase, Inf smooth" : "-Inf phase, NaN smooth", s, r);
        for (int k = 0; k < 4 && rc == 0; k++) {
            if (!stored_float_is_finite(&buf[k]) || !(fabsf(buf[k] - ref[k]) <= 0.0f)) {
                DSD_FPRINTF(stderr, "COSTAS GUARD: state variant %d output [%d] = %f, want %f\n", v, k, (double)buf[k],
                            (double)ref[k]);
                rc = 1;
            }
        }
        dsd_neo_aligned_free(s);
        dsd_neo_aligned_free(r);
    }
    return rc;
}

/*
 * Test: Gardner refuses SPS values that would overrun the fixed MMSE delay
 * line and reports no output symbols.
 */
static int
test_gardner_oversized_sps_disables_output(void) {
    static float buf[32];
    for (int i = 0; i < 32; i++) {
        buf[i] = (i & 1) ? -0.2f : 0.6f;
    }

    demod_state* s = alloc_state();
    if (!s) {
        DSD_FPRINTF(stderr, "alloc failed\n");
        return 1;
    }
    s->cqpsk_enable = 1;
    s->lowpassed = buf;
    s->lp_len = 32;
    s->ted_sps = 200;

    op25_gardner_cc(s);

    if (s->lp_len != 0 || s->ted_state.twice_sps != 0 || s->ted_state.omega_mid != 200.0f) {
        DSD_FPRINTF(stderr, "GARDNER OVERSIZE: lp_len=%d twice_sps=%d omega_mid=%f\n", s->lp_len,
                    s->ted_state.twice_sps, s->ted_state.omega_mid);
        dsd_neo_aligned_free(s);
        return 1;
    }

    dsd_neo_aligned_free(s);
    return 0;
}

/*
 * Test: Gardner timing recovery carries its state across blocks of any size
 * (issue #572).
 *
 * A stream in one call and the same stream cut into 1-, 2- and 3-pair blocks
 * must give the same symbols and leave the same loop state: a short block's
 * samples go through the delay line and mu like any others, and a symbol the
 * last block owed comes out of the next one. Warm runs give the detector the
 * first kGardnerWarmPairs in one block and cut the rest; cold runs cut the
 * stream from a fresh detector, whose first 1-pair block must initialise it,
 * and which must emit nothing before a symbol's samples have arrived.
 *
 * Each block is fed from an exact-size heap buffer, from hb_workbuf and from
 * timing_buf. timing_buf is where the channel filter leaves a block after an
 * odd half-band pass count (the 1.536 Msps RTL chain's five), and the
 * detector must not write a symbol over a sample it has not read yet.
 *
 * The loop is scalar and runs the same operations in the same order however
 * the stream is cut, so it is bit-exact across splits: the tolerance is 0.
 */
static const int kGardnerSps = 5;
static const int kGardnerStreamPairs = 1000;
static const int kGardnerWarmPairs = 400;
static const float kGardnerSplitTol = 0.0f;

namespace {
enum gardner_feed { GARDNER_FEED_HEAP = 0, GARDNER_FEED_HB_WORKBUF = 1, GARDNER_FEED_TIMING_BUF = 2 };
} // namespace

static const char*
gardner_feed_name(int feed) {
    switch (feed) {
        case GARDNER_FEED_HEAP: return "heap";
        case GARDNER_FEED_HB_WORKBUF: return "hb_workbuf";
        default: return "timing_buf";
    }
}

/* Diagonal QPSK symbols, linearly interpolated, sampled on a clock 0.04% slow with a fractional start so mu and omega
 * both move. */
static std::vector<float>
gardner_split_stream(void) {
    const int n_syms = kGardnerStreamPairs / kGardnerSps + 3;
    std::vector<float> sym_r((size_t)n_syms);
    std::vector<float> sym_j((size_t)n_syms);
    uint32_t lcg = 0x2468ACE1u;
    for (int k = 0; k < n_syms; k++) {
        lcg = lcg * 1664525u + 1013904223u;
        sym_r[(size_t)k] = (lcg & 0x10000u) ? 0.7f : -0.7f;
        sym_j[(size_t)k] = (lcg & 0x20000u) ? 0.7f : -0.7f;
    }
    std::vector<float> iq((size_t)kGardnerStreamPairs * 2);
    for (int n = 0; n < kGardnerStreamPairs; n++) {
        const double t = ((double)n + 0.37) * 1.0004 / (double)kGardnerSps;
        const int k = (int)floor(t);
        const float f = (float)(t - (double)k);
        iq[(size_t)n * 2] = (1.0f - f) * sym_r[(size_t)k] + f * sym_r[(size_t)k + 1];
        iq[(size_t)n * 2 + 1] = (1.0f - f) * sym_j[(size_t)k] + f * sym_j[(size_t)k + 1];
    }
    return iq;
}

static demod_state*
gardner_split_state(void) {
    demod_state* s = alloc_state();
    if (s) {
        s->cqpsk_enable = 1;
        s->ted_sps = kGardnerSps;
        /* P25p1 with no P25 proof: below 5500 sym/s the gain then holds at 0.025 whatever the lock, so the cut cannot
           move it. With a proof it steps once locked, at the first block that starts locked
           (test_gardner_p25_proof_per_block()), and where the stream is cut decides which block that is. */
        s->rate_out = 4800 * kGardnerSps;
        s->complex_rate = 4800 * kGardnerSps;
        s->ted_gain = 0.025f;
        s->p25_timing_proof.store(0U);
    }
    return s;
}

/* One block through op25_gardner_cc() from the given feed; appends its symbols and returns how many it made. */
static int
gardner_feed_block(demod_state* s, const float* iq, int pairs, int feed, std::vector<float>* syms) {
    std::vector<float> heap;
    float* in = NULL;
    if (feed == GARDNER_FEED_HEAP) {
        heap.assign(iq, iq + (size_t)pairs * 2);
        in = heap.data();
    } else {
        in = (feed == GARDNER_FEED_HB_WORKBUF) ? s->hb_workbuf : s->timing_buf;
        DSD_MEMCPY(in, iq, (size_t)pairs * 2 * sizeof(float));
    }
    s->lowpassed = in;
    s->lp_len = pairs * 2;
    op25_gardner_cc(s);
    if (s->lp_len > 0) {
        syms->insert(syms->end(), s->lowpassed, s->lowpassed + s->lp_len);
    }
    return s->lp_len / 2;
}

static int
gardner_split_matches(const char* label, const std::vector<float>& want, const ted_state_t* want_ted,
                      const std::vector<float>& got, const ted_state_t* got_ted) {
    if (got.size() != want.size()) {
        DSD_FPRINTF(stderr, "GARDNER SPLIT %s: %zu symbols, want %zu\n", label, got.size() / 2, want.size() / 2);
        return 1;
    }
    float max_dev = 0.0f;
    for (size_t k = 0; k < want.size(); k++) {
        const float dev = fabsf(got[k] - want[k]);
        if (!(dev <= max_dev)) {
            max_dev = dev;
        }
    }
    const float mu_dev = fabsf(got_ted->mu - want_ted->mu);
    const float omega_dev = fabsf(got_ted->omega - want_ted->omega);
    const float last_dev = fabsf(got_ted->last_r - want_ted->last_r) + fabsf(got_ted->last_j - want_ted->last_j);
    const float lock_dev = fabsf(got_ted->lock_accum - want_ted->lock_accum);
    printf("GARDNER SPLIT %s: %zu symbols, max dev %g\n", label, want.size() / 2, (double)max_dev);
    if (!(max_dev <= kGardnerSplitTol) || !(mu_dev <= kGardnerSplitTol) || !(omega_dev <= kGardnerSplitTol)
        || !(last_dev <= kGardnerSplitTol) || !(lock_dev <= kGardnerSplitTol) || got_ted->dl_index != want_ted->dl_index
        || got_ted->lock_count != want_ted->lock_count) {
        DSD_FPRINTF(
            stderr,
            "GARDNER SPLIT %s: max dev %g, state mu %g/%g omega %g/%g last dev %g lock %g/%g (%d/%d) dl %d/%d\n", label,
            (double)max_dev, (double)got_ted->mu, (double)want_ted->mu, (double)got_ted->omega, (double)want_ted->omega,
            (double)last_dev, (double)got_ted->lock_accum, (double)want_ted->lock_accum, got_ted->lock_count,
            want_ted->lock_count, got_ted->dl_index, want_ted->dl_index);
        return 1;
    }
    return 0;
}

/* Cold, 1-pair blocks: the first block initialises the detector and takes its sample, and no block emits before a
 * symbol's samples are in (mu starts at sps, so the first symbol comes with the sps-th sample). */
static int
gardner_cold_start_ok(const char* label, const demod_state* s, int block, int made) {
    const ted_state_t* ted = &s->ted_state;
    if (block == 0
        && (ted->twice_sps < 2 || ted->sps != kGardnerSps || fabsf(ted->omega_mid - (float)kGardnerSps) > 1e-6f
            || fabsf(ted->mu - (float)(kGardnerSps - 1)) > 1e-6f)) {
        DSD_FPRINTF(stderr, "GARDNER SPLIT %s: first block left twice_sps=%d sps=%d omega_mid=%f mu=%f\n", label,
                    ted->twice_sps, ted->sps, (double)ted->omega_mid, (double)ted->mu);
        return 1;
    }
    if (block < kGardnerSps - 1 && made != 0) {
        DSD_FPRINTF(stderr, "GARDNER SPLIT %s: block %d made %d symbols before a symbol's samples were in\n", label,
                    block, made);
        return 1;
    }
    return 0;
}

static int
test_gardner_short_blocks_match_whole_stream(void) {
    dsd_test_unsetenv("DSD_NEO_TED_GAIN");
    dsd_neo_config_init();

    const std::vector<float> stream = gardner_split_stream();

    struct split_pattern {
        const char* name;
        int sizes[9];
        int count;
    };

    static const split_pattern patterns[] = {
        {"1-pair", {1}, 1},
        {"2-pair", {2}, 1},
        {"3-pair", {3}, 1},
        {"1/3/2 mix", {1, 3, 2, 2, 1, 3, 3, 1, 2}, 9},
    };

    /* The reference: the whole stream in one call. */
    demod_state* ref = gardner_split_state();
    if (!ref) {
        DSD_FPRINTF(stderr, "state alloc failed\n");
        return 1;
    }
    std::vector<float> want;
    gardner_feed_block(ref, stream.data(), kGardnerStreamPairs, GARDNER_FEED_HEAP, &want);
    const ted_state_t want_ted = ref->ted_state;
    free(ref);
    if (want.size() < static_cast<size_t>(2) * 150U) {
        DSD_FPRINTF(stderr, "GARDNER SPLIT: whole stream made only %zu symbols\n", want.size() / 2);
        return 1;
    }

    int failures = 0;
    for (int warm = 1; warm >= 0; warm--) {
        for (const split_pattern& p : patterns) {
            for (int feed = GARDNER_FEED_HEAP; feed <= GARDNER_FEED_TIMING_BUF; feed++) {
                char label[96];
                DSD_SNPRINTF(label, sizeof(label), "%s %s from %s", warm ? "warm" : "cold", p.name,
                             gardner_feed_name(feed));
                demod_state* s = gardner_split_state();
                if (!s) {
                    DSD_FPRINTF(stderr, "state alloc failed\n");
                    return 1;
                }
                std::vector<float> got;
                int off = 0;
                if (warm) {
                    gardner_feed_block(s, stream.data(), kGardnerWarmPairs, feed, &got);
                    off = kGardnerWarmPairs;
                }
                int cold_bad = 0;
                for (int block = 0; off < kGardnerStreamPairs; block++) {
                    int pairs = p.sizes[block % p.count];
                    if (pairs > kGardnerStreamPairs - off) {
                        pairs = kGardnerStreamPairs - off;
                    }
                    const int made = gardner_feed_block(s, stream.data() + (size_t)off * 2, pairs, feed, &got);
                    if (!warm && p.sizes[0] == 1 && p.count == 1 && !cold_bad) {
                        cold_bad = gardner_cold_start_ok(label, s, block, made);
                    }
                    off += pairs;
                }
                failures += cold_bad;
                failures += gardner_split_matches(label, want, &want_ted, got, &s->ted_state);
                dsd_neo_aligned_free(s);
            }
        }
    }
    return failures ? 1 : 0;
}

/*
 * Test: Gardner takes a NaN, an infinite or a 2^60-or-larger sample
 * component as 0: the symbols and the timing state match those of the same
 * stream with those components zeroed, and stay finite.
 */
static int
test_gardner_out_of_range_samples_enter_as_zero(void) {
    dsd_test_unsetenv("DSD_NEO_TED_GAIN");
    dsd_neo_config_init();

    std::vector<float> stream = gardner_split_stream();
    std::vector<float> zeroed = stream;

    static const struct {
        int index; /* float index into the interleaved stream */
        uint32_t bits;
    } kBad[] = {
        {200, kBitsQuietNan}, {203, kBitsPosInf},   {500, kBitsNegInf},
        {501, kBitsQuietNan}, {802, kBitsTwoPow60}, {1201, kBitsOneE30 | 0x80000000u},
    };

    for (const auto& bad : kBad) {
        store_float_bits(&stream[(size_t)bad.index], bad.bits);
        zeroed[(size_t)bad.index] = 0.0f;
    }

    demod_state* s = gardner_split_state();
    demod_state* r = gardner_split_state();
    if (!s || !r) {
        DSD_FPRINTF(stderr, "state alloc failed\n");
        dsd_neo_aligned_free(s);
        dsd_neo_aligned_free(r);
        return 1;
    }
    std::vector<float> got;
    std::vector<float> want;
    gardner_feed_block(s, stream.data(), kGardnerStreamPairs, GARDNER_FEED_HEAP, &got);
    gardner_feed_block(r, zeroed.data(), kGardnerStreamPairs, GARDNER_FEED_HEAP, &want);

    int rc = 0;
    const ted_state_t* ted = &s->ted_state;
    if (got.empty() || !stored_floats_are_finite(got.data(), got.size()) || !stored_float_is_finite(&ted->mu)
        || !stored_float_is_finite(&ted->omega) || !stored_float_is_finite(&ted->last_r)
        || !stored_float_is_finite(&ted->last_j) || !stored_float_is_finite(&ted->lock_accum)) {
        DSD_FPRINTF(stderr, "GARDNER GUARD: %zu symbols or the timing state not finite\n", got.size() / 2);
        rc = 1;
    }
    if (rc == 0) {
        rc = gardner_split_matches("out-of-range samples", want, &r->ted_state, got, ted);
    }
    dsd_neo_aligned_free(s);
    dsd_neo_aligned_free(r);
    return rc;
}

/*
 * Test: FLL band-edge block initializes lazily and processes an IQ block in
 * place while preserving a bounded loop state.
 */
static int
test_fll_band_edge_processes_block(void) {
    const int pairs = 64;
    static float buf[pairs * 2];
    for (int k = 0; k < pairs; k++) {
        const float phase = 0.11f * (float)k;
        buf[(size_t)k * 2] = cosf(phase);
        buf[(size_t)k * 2 + 1] = sinf(phase);
    }

    demod_state* s = alloc_state();
    if (!s) {
        DSD_FPRINTF(stderr, "alloc failed\n");
        return 1;
    }
    s->cqpsk_enable = 1;
    s->lowpassed = buf;
    s->lp_len = pairs * 2;
    s->ted_sps = 5;
    s->rate_out = 24000;
    s->complex_rate = 24000;

    op25_fll_band_edge_cc(s);

    dsd_fll_band_edge_state_t* f = &s->fll_band_edge_state;
    const int expected_delay = pairs % f->n_taps;
    if (!f->initialized || f->sps != 5 || f->n_taps != 11 || f->delay_idx != expected_delay || !std::isfinite(f->phase)
        || !std::isfinite(f->freq) || f->freq < f->min_freq || f->freq > f->max_freq) {
        DSD_FPRINTF(stderr, "FLL PROCESS: initialized=%d sps=%d taps=%d delay=%d/%d phase=%f freq=%f min=%f max=%f\n",
                    f->initialized, f->sps, f->n_taps, f->delay_idx, expected_delay, f->phase, f->freq, f->min_freq,
                    f->max_freq);
        dsd_neo_aligned_free(s);
        return 1;
    }
    if (f->delay_r[0] == 0.0f && f->delay_i[0] == 0.0f) {
        DSD_FPRINTF(stderr, "FLL PROCESS: delay line was not populated\n");
        dsd_neo_aligned_free(s);
        return 1;
    }

    dsd_neo_aligned_free(s);
    return 0;
}

/*
 * Test: an initialized FLL whose tap count or delay index is outside the range the
 * mirrored delay line is indexed with is designed afresh rather than run.
 *
 * Every writer keeps 3 <= n_taps <= FLL_BAND_EDGE_MAX_TAPS and 0 <= delay_idx < n_taps,
 * so these states are corrupt. The first two cases come first because the block is
 * short enough that running them unchecked still stays inside the delay arrays (the
 * third would write before delay_r); what tells checked from unchecked is whether the
 * filter was redesigned (11 taps at sps 5) and the index wrapped within it.
 */
static int
test_fll_band_edge_redesigns_inconsistent_delay_line(void) {
    const int pairs = 16;
    static float buf[pairs * 2];

    struct {
        const char* name;
        int n_taps;
        int delay_idx;
    } const cases[] = {
        {"delay index at the tap count", 11, 11},
        {"no taps", 0, 0},
        {"negative delay index", 11, -1},
        {"tap count above the delay line", 49, 0},
    };

    for (const auto& c : cases) {
        for (int k = 0; k < pairs; k++) {
            const float phase = 0.11f * (float)k;
            buf[(size_t)k * 2] = cosf(phase);
            buf[(size_t)k * 2 + 1] = sinf(phase);
        }
        demod_state* s = alloc_state();
        if (!s) {
            DSD_FPRINTF(stderr, "alloc failed\n");
            return 1;
        }
        s->cqpsk_enable = 1;
        s->lowpassed = buf;
        s->lp_len = pairs * 2;
        s->ted_sps = 5;
        s->rate_out = 24000;
        s->complex_rate = 24000;

        op25_fll_band_edge_cc(s);
        dsd_fll_band_edge_state_t* f = &s->fll_band_edge_state;
        f->n_taps = c.n_taps;
        f->delay_idx = c.delay_idx;
        op25_fll_band_edge_cc(s);

        if (f->n_taps != 11 || f->delay_idx != pairs % 11 || !std::isfinite(f->freq)) {
            DSD_FPRINTF(stderr, "FLL INCONSISTENT (%s): taps=%d delay=%d (want 11 and %d) freq=%f\n", c.name, f->n_taps,
                        f->delay_idx, pairs % 11, f->freq);
            dsd_neo_aligned_free(s);
            return 1;
        }
        dsd_neo_aligned_free(s);
    }
    return 0;
}

/*
 * Test: the CQPSK RMS AGC averages with OP25's alpha 0.45 on every chain but TETRA, which uses 0.1.
 */
static int
test_cqpsk_agc_alpha_by_chain(void) {
    const float p25 = dsd_cqpsk_agc_alpha(0);
    const float tetra = dsd_cqpsk_agc_alpha(1);
    if (std::fabs(p25 - 0.45f) > 1e-9f || std::fabs(tetra - 0.1f) > 1e-9f) {
        DSD_FPRINTF(stderr, "CQPSK AGC alpha: P25 %.9f (want 0.45) TETRA %.9f (want 0.1)\n", p25, tetra);
        return 1;
    }
    return 0;
}

int
main(void) {
    if (test_basic_passthrough() != 0) {
        return 1;
    }
    if (test_cfo_tracking() != 0) {
        return 1;
    }
    if (test_disabled_when_not_cqpsk() != 0) {
        return 1;
    }
    if (test_diff_phasor_correctness() != 0) {
        return 1;
    }
    if (test_costas_normalizes_reliable_magnitude() != 0) {
        return 1;
    }
    if (test_costas_first_update_sets_op25_parameters() != 0) {
        return 1;
    }
    if (test_costas_deep_fade_does_not_boost_or_train() != 0) {
        return 1;
    }
    if (test_costas_marginal_confidence_scales_loop_update() != 0) {
        return 1;
    }
    if (test_costas_smooths_error_step() != 0) {
        return 1;
    }
    if (test_costas_adapts_smoothing_for_phase_kick() != 0) {
        return 1;
    }
    if (test_ted_initialization() != 0) {
        return 1;
    }
    if (test_gardner_omega_absolute_clamp_p25p2() != 0) {
        return 1;
    }
    if (test_p25p2_tracking_gain_reduces_after_lock() != 0) {
        return 1;
    }
    if (test_p25p2_tracking_gain_honors_runtime_override_after_lock() != 0) {
        return 1;
    }
    if (test_tetra_chain_gardner_gain() != 0) {
        return 1;
    }
    if (test_gardner_p25_proven_lock_gain() != 0) {
        return 1;
    }
    if (test_gardner_p25_proof_per_block() != 0) {
        return 1;
    }
    if (test_tetra_chain_costas_steps_off_rail() != 0) {
        return 1;
    }
    if (test_diff_phasor_short_block_preserves_state() != 0) {
        return 1;
    }
    if (test_costas_clamps_initial_phase_and_frequency() != 0) {
        return 1;
    }
    if (test_costas_nonfinite_sample_is_rejected() != 0) {
        return 1;
    }
    if (test_costas_out_of_range_samples_act_as_zero() != 0) {
        return 1;
    }
    if (test_costas_nonfinite_state_restarts_at_zero() != 0) {
        return 1;
    }
    if (test_gardner_oversized_sps_disables_output() != 0) {
        return 1;
    }
    if (test_fll_band_edge_processes_block() != 0) {
        return 1;
    }
    if (test_fll_band_edge_redesigns_inconsistent_delay_line() != 0) {
        return 1;
    }
    if (test_gardner_short_blocks_match_whole_stream() != 0) {
        return 1;
    }
    if (test_gardner_out_of_range_samples_enter_as_zero() != 0) {
        return 1;
    }
    if (test_cqpsk_agc_alpha_by_chain() != 0) {
        return 1;
    }
    return 0;
}
