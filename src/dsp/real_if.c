// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Real IF to complex baseband (issue #947). See <dsd-neo/dsp/real_if.h>.
 */

#include <dsd-neo/dsp/real_if.h>
#include <dsd-neo/runtime/mem.h>

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

#include "dsd-neo/core/safe_api.h"

/* Above this period the mixer computes its factor per frame instead of reading a table. */
#define REAL_IF_TABLE_MAX   4096U

/* The response check's grid: no coarser than 5 Hz, and at least this many points over 0..fs/2. */
#define REAL_IF_GRID_HZ     5.0
#define REAL_IF_GRID_POINTS 8192.0

static const double kRealIfPi = 3.14159265358979323846;

struct dsd_real_if {
    dsd_real_if_params params;
    float* taps;     /* N real taps, symmetric */
    float* hist;     /* 2N complex samples (I, Q): each written at slot pos and pos + N */
    float* lo_table; /* P mixer factors (I, Q), or NULL when the factor is computed per frame */
    uint64_t next_frame;
    uint64_t period;   /* P = fs / gcd(fs, f_IF) */
    uint64_t n_mod_p;  /* next_frame mod P */
    uint64_t lo_index; /* k = (n_mod_p * f_IF) mod fs */
    size_t pos;        /* the slot the next frame is written to: N - 1 - (next_frame mod N) */
    size_t ntaps;
    float q_sign; /* -1 conjugates the output (an inverted IF) */
};

static uint32_t
real_if_gcd(uint32_t a, uint32_t b) {
    while (b != 0U) {
        const uint32_t r = a % b;
        a = b;
        b = r;
    }
    return a;
}

/* The zeroth-order modified Bessel function of the first kind, by its power series. */
static double
real_if_bessel_i0(double x) {
    const double half = x / 2.0;
    double term = 1.0;
    double sum = 1.0;
    for (int k = 1; k < 64; k++) {
        term *= half / (double)k;
        const double sq = term * term;
        sum += sq;
        if (sq < sum * 1e-17) {
            break;
        }
    }
    return sum;
}

/* Kaiser's beta for a stopband attenuation of a_db. */
static double
real_if_kaiser_beta(double a_db) {
    if (a_db > 50.0) {
        return 0.1102 * (a_db - 8.7);
    }
    if (a_db >= 21.0) {
        return 0.5842 * pow(a_db - 21.0, 0.4) + 0.07886 * (a_db - 21.0);
    }
    return 0.0;
}

/* Tap i of an n-tap Kaiser-windowed sinc with cutoff fc (a fraction of fs), before the DC normalisation. */
static double
real_if_tap_value(size_t i, size_t n, double fc, double beta, double i0_beta) {
    const double centre = (double)(n - 1U) / 2.0;
    const double x = (double)i - centre;
    double sinc = 2.0 * fc;
    if (i != (n - 1U) / 2U) {
        sinc = sin(2.0 * kRealIfPi * fc * x) / (kRealIfPi * x);
    }
    const double r = x / centre;
    const double arg = 1.0 - r * r;
    const double w = real_if_bessel_i0(beta * sqrt(arg > 0.0 ? arg : 0.0)) / i0_beta;
    return sinc * w;
}

/* Design n taps (odd) with DC gain 1. Each mirrored pair is computed once, so the float taps stay symmetric. */
static void
real_if_design_taps(float* taps, size_t n, double fc, double beta) {
    const double i0_beta = real_if_bessel_i0(beta);
    const size_t half = (n - 1U) / 2U;
    double sum = 0.0;
    for (size_t i = 0; i < n; i++) {
        sum += real_if_tap_value(i, n, fc, beta, i0_beta);
    }
    for (size_t i = 0; i <= half; i++) {
        const float v = (float)(real_if_tap_value(i, n, fc, beta, i0_beta) / sum);
        taps[i] = v;
        taps[n - 1U - i] = v;
    }
}

/* The amplitude response of the symmetric float taps at omega (radians per frame), in double. */
static double
real_if_amplitude(const float* taps, size_t n, double omega) {
    const size_t c = (n - 1U) / 2U;
    const double cw = cos(omega);
    double acc = (double)taps[c];
    double prev = 1.0; /* cos(0 omega) */
    double cur = cw;   /* cos(1 omega) */
    for (size_t k = 1; k <= c; k++) {
        acc += 2.0 * (double)taps[c + k] * cur;
        const double next = 2.0 * cw * cur - prev;
        prev = cur;
        cur = next;
    }
    return acc;
}

/* Whether |H| stays within [lo, hi] at every grid point from f_lo to f_hi (Hz), both ends included. */
static int
real_if_band_within(const float* taps, size_t n, double fs, double f_lo, double f_hi, double lo, double hi) {
    const double step = fmin(REAL_IF_GRID_HZ, fs / 2.0 / REAL_IF_GRID_POINTS);
    const double span = f_hi - f_lo;
    const size_t points = (size_t)ceil(span / step) + 1U;
    for (size_t j = 0; j < points; j++) {
        const double f = points > 1U ? f_lo + span * (double)j / (double)(points - 1U) : f_lo;
        const double a = fabs(real_if_amplitude(taps, n, 2.0 * kRealIfPi * f / fs));
        if (a < lo || a > hi) {
            return 0;
        }
    }
    return 1;
}

/* Grow the filter from the Kaiser estimate until the float taps meet the stopband and the ripple on the dense grid. */
static dsd_real_if_status
real_if_design(dsd_real_if* conv) {
    const uint32_t rate = conv->params.sample_rate_hz;
    const uint32_t if_hz = conv->params.if_hz;
    const double fs = (double)rate;
    const double m = dsd_real_if_margin_hz(rate, if_hz);
    const double t = dsd_real_if_transition_hz(rate, if_hz);
    const double fc = (m - t / 2.0) / fs;
    const double beta = real_if_kaiser_beta(DSD_REAL_IF_STOPBAND_DB + 5.0);
    const double stop_max = pow(10.0, -DSD_REAL_IF_STOPBAND_DB / 20.0);
    const double pass_lo = pow(10.0, -DSD_REAL_IF_RIPPLE_DB / 20.0);
    const double pass_hi = pow(10.0, DSD_REAL_IF_RIPPLE_DB / 20.0);
    for (int n = dsd_real_if_estimated_taps(rate, if_hz); n <= DSD_REAL_IF_MAX_TAPS; n += 2) {
        const size_t taps = (size_t)n;
        real_if_design_taps(conv->taps, taps, fc, beta);
        if (real_if_band_within(conv->taps, taps, fs, m, fs / 2.0, 0.0, stop_max)
            && real_if_band_within(conv->taps, taps, fs, 0.0, m - t, pass_lo, pass_hi)) {
            conv->ntaps = taps;
            return DSD_REAL_IF_OK;
        }
    }
    return DSD_REAL_IF_ERR_DESIGN;
}

/* The mixer factor 2 e^(-j 2 pi k / fs), conjugated by q_sign. Quarter turns are exact (no trig). */
static void
real_if_lo_factor(uint64_t k, uint64_t fs, float q_sign, float* out_i, float* out_q) {
    if ((4U * k) % fs == 0U) {
        static const float kQuarterI[4] = {2.0f, 0.0f, -2.0f, 0.0f};
        static const float kQuarterQ[4] = {0.0f, -2.0f, 0.0f, 2.0f};
        const size_t quarter = (size_t)((4U * k) / fs);
        *out_i = kQuarterI[quarter];
        *out_q = kQuarterQ[quarter] * q_sign;
        return;
    }
    const double theta = 2.0 * kRealIfPi * (double)k / (double)fs;
    *out_i = (float)(2.0 * cos(theta));
    *out_q = (float)(-2.0 * sin(theta)) * q_sign;
}

static dsd_real_if_status
real_if_alloc(dsd_real_if* conv) {
    conv->taps = (float*)dsd_neo_aligned_malloc(sizeof(float) * (size_t)DSD_REAL_IF_MAX_TAPS);
    if (!conv->taps) {
        return DSD_REAL_IF_ERR_NOMEM;
    }
    if (conv->period <= REAL_IF_TABLE_MAX) {
        const size_t p = (size_t)conv->period;
        conv->lo_table = (float*)dsd_neo_aligned_malloc(sizeof(float) * 2U * p);
        if (!conv->lo_table) {
            return DSD_REAL_IF_ERR_NOMEM;
        }
        const uint64_t fs = conv->params.sample_rate_hz;
        for (size_t j = 0; j < p; j++) {
            const uint64_t k = ((uint64_t)j * conv->params.if_hz) % fs;
            real_if_lo_factor(k, fs, conv->q_sign, &conv->lo_table[2U * j], &conv->lo_table[2U * j + 1U]);
        }
    }
    return DSD_REAL_IF_OK;
}

dsd_real_if*
dsd_real_if_create(const dsd_real_if_params* params, dsd_real_if_status* out_status) {
    dsd_real_if_status status = DSD_REAL_IF_ERR_ARGS;
    dsd_real_if* conv = NULL;
    if (params) {
        status = dsd_real_if_check(params->sample_rate_hz, params->if_hz);
    }
    if (status == DSD_REAL_IF_OK && params->lane != DSD_REAL_IF_LANE_MIX && params->lane != DSD_REAL_IF_LANE_LEFT
        && params->lane != DSD_REAL_IF_LANE_RIGHT) {
        status = DSD_REAL_IF_ERR_ARGS;
    }
    if (status == DSD_REAL_IF_OK) {
        conv = (dsd_real_if*)calloc(1U, sizeof(*conv));
        status = conv ? DSD_REAL_IF_OK : DSD_REAL_IF_ERR_NOMEM;
    }
    if (status == DSD_REAL_IF_OK) {
        conv->params = *params;
        conv->q_sign = params->inverted ? -1.0f : 1.0f;
        conv->period = params->sample_rate_hz / real_if_gcd(params->sample_rate_hz, params->if_hz);
        status = real_if_alloc(conv);
    }
    if (status == DSD_REAL_IF_OK) {
        status = real_if_design(conv);
    }
    if (status == DSD_REAL_IF_OK) {
        conv->hist = (float*)dsd_neo_aligned_malloc(sizeof(float) * 4U * conv->ntaps);
        status = conv->hist ? DSD_REAL_IF_OK : DSD_REAL_IF_ERR_NOMEM;
    }
    if (status != DSD_REAL_IF_OK) {
        dsd_real_if_destroy(conv);
        conv = NULL;
    } else {
        dsd_real_if_reset(conv, 0U);
    }
    if (out_status) {
        *out_status = status;
    }
    return conv;
}

void
dsd_real_if_destroy(dsd_real_if* conv) {
    if (!conv) {
        return;
    }
    dsd_neo_aligned_free(conv->taps);
    dsd_neo_aligned_free(conv->hist);
    dsd_neo_aligned_free(conv->lo_table);
    free(conv);
}

const dsd_real_if_params*
dsd_real_if_get_params(const dsd_real_if* conv) {
    return conv ? &conv->params : NULL;
}

int
dsd_real_if_taps(const dsd_real_if* conv) {
    return conv ? (int)conv->ntaps : 0;
}

uint32_t
dsd_real_if_preroll_frames(const dsd_real_if* conv) {
    return conv ? (uint32_t)(conv->ntaps - 1U) : 0U;
}

void
dsd_real_if_reset(dsd_real_if* conv, uint64_t frame) {
    if (!conv || conv->ntaps == 0U || conv->period == 0U || conv->params.sample_rate_hz == 0U) {
        return;
    }
    conv->next_frame = frame;
    conv->n_mod_p = frame % conv->period;
    /* n mod P < 2^32 and f_IF < 2^31, so the product fits in 64 bits. */
    conv->lo_index = (conv->n_mod_p * conv->params.if_hz) % conv->params.sample_rate_hz;
    /* The slot follows the absolute frame, so a seek lays the history out at the same addresses as a continuous run. */
    conv->pos = (conv->ntaps - 1U) - (size_t)(frame % conv->ntaps);
    DSD_MEMSET(conv->hist, 0, sizeof(float) * 4U * conv->ntaps);
}

uint64_t
dsd_real_if_next_frame(const dsd_real_if* conv) {
    return conv ? conv->next_frame : 0U;
}

const float*
dsd_real_if_filter_taps(const dsd_real_if* conv) {
    return conv ? conv->taps : NULL;
}

static float
real_if_lane_sample(dsd_real_if_lane lane, float left, float right) {
    switch (lane) {
        case DSD_REAL_IF_LANE_LEFT: return left;
        case DSD_REAL_IF_LANE_RIGHT: return right;
        case DSD_REAL_IF_LANE_MIX:
        default: break;
    }
    return (left + right) * 0.5f;
}

/* Push one mixed sample into the history and write the filter's output for it to out[0] (I) and out[1] (Q). */
static void
real_if_fir_step(dsd_real_if* conv, float in_i, float in_q, float* out) {
    const size_t n = conv->ntaps;
    const size_t p = conv->pos;
    float* hist = conv->hist;
    hist[2U * p] = in_i;
    hist[2U * p + 1U] = in_q;
    hist[2U * (p + n)] = in_i;
    hist[2U * (p + n) + 1U] = in_q;
    const float* win = &hist[2U * p];
    const float* taps = conv->taps;
    float acc_i = 0.0f;
    float acc_q = 0.0f;
    for (size_t i = 0; i < n; i++) {
        acc_i += taps[i] * win[2U * i];
        acc_q += taps[i] * win[2U * i + 1U];
    }
    out[0] = acc_i;
    out[1] = acc_q;
}

static void
real_if_advance(dsd_real_if* conv) {
    conv->next_frame++;
    conv->n_mod_p++;
    conv->lo_index += conv->params.if_hz;
    if (conv->lo_index >= conv->params.sample_rate_hz) {
        conv->lo_index -= conv->params.sample_rate_hz;
    }
    if (conv->n_mod_p >= conv->period) {
        conv->n_mod_p = 0U;
        conv->lo_index = 0U;
    }
    conv->pos = conv->pos == 0U ? conv->ntaps - 1U : conv->pos - 1U;
}

size_t
dsd_real_if_process(dsd_real_if* conv, const float* in_lanes, size_t frames, float* out_iq) {
    if (!conv || !in_lanes || !out_iq) {
        return 0U;
    }
    const dsd_real_if_lane lane = conv->params.lane;
    for (size_t f = 0; f < frames; f++) {
        const float x = real_if_lane_sample(lane, in_lanes[2U * f], in_lanes[2U * f + 1U]);
        float lo_i = 0.0f;
        float lo_q = 0.0f;
        if (conv->lo_table) {
            lo_i = conv->lo_table[2U * conv->n_mod_p];
            lo_q = conv->lo_table[2U * conv->n_mod_p + 1U];
        } else {
            real_if_lo_factor(conv->lo_index, conv->params.sample_rate_hz, conv->q_sign, &lo_i, &lo_q);
        }
        real_if_fir_step(conv, x * lo_i, x * lo_q, &out_iq[2U * f]);
        real_if_advance(conv);
    }
    return frames;
}
