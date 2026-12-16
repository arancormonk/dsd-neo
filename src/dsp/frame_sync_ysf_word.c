// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "frame_sync_ysf_word.h"

#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/dsp/symbol_levels.h>
#include <dsd-neo/dsp/sync_calibration.h>
#include <dsd-neo/platform/fp_opaque.h>
#include <math.h>
#include <stddef.h>
#include <stdint.h>

/* Whether @p value is finite, in a form fast-math release builds cannot fold away (fp_opaque.h). */
static int
ysf_word_finite(double value) {
    const double opaque = dsd_fp_opaque_d(value);
    uint64_t bits = 0;
    DSD_MEMCPY(&bits, &opaque, sizeof(bits));
    return (bits & 0x7FF0000000000000ULL) != 0x7FF0000000000000ULL;
}

/* The level of a word's dibit character, 0 for anything else. */
static double
ysf_word_level(char dibit) {
    if (dibit < '0' || dibit > '3') {
        return 0.0;
    }
    return (double)dsd_symbol_level_from_dibit((uint8_t)(dibit - '0'));
}

uint32_t
dsd_ysf_word_sign_bits(const char* signs, int count) {
    uint32_t bits = 0U;
    for (int i = 0; signs != NULL && i < count; i++) {
        bits = (bits << 1) | (uint32_t)((((unsigned)(unsigned char)signs[i] - (unsigned)'0') & 2U) == 0U);
    }
    return bits;
}

/* The residual of the fit over @p values[first..19]. */
static double
ysf_word_residual(const char* dibits, const float* values, int first, double centre, double gain) {
    double sum_sq = 0.0;
    for (int i = first; i < DSD_YSF_WORD_SYMBOLS; i++) {
        const double residual = (double)values[i] - centre - (gain * ysf_word_level(dibits[i]));
        sum_sq += residual * residual;
    }
    return sqrt(sum_sq / (double)(DSD_YSF_WORD_SYMBOLS - first));
}

int
dsd_ysf_word_fit_levels(const char* dibits, const float* values, int first, dsd_ysf_word_fit* out) {
    if (dibits == NULL || values == NULL || out == NULL || first < 0 || first > DSD_YSF_WORD_SYMBOLS - 2) {
        return 0;
    }
    double sum_x = 0.0;
    double sum_y = 0.0;
    double sum_xx = 0.0;
    double sum_xy = 0.0;
    for (int i = first; i < DSD_YSF_WORD_SYMBOLS; i++) {
        if (dibits[i] < '0' || dibits[i] > '3' || !ysf_word_finite((double)values[i])) {
            return 0;
        }
        const double x = ysf_word_level(dibits[i]);
        const double y = (double)values[i];
        sum_x += x;
        sum_y += y;
        sum_xx += x * x;
        sum_xy += x * y;
    }
    const double n = (double)(DSD_YSF_WORD_SYMBOLS - first);
    const double spread = (n * sum_xx) - (sum_x * sum_x);
    if (!(spread > 1e-9)) {
        return 0;
    }
    const double gain = ((n * sum_xy) - (sum_x * sum_y)) / spread;
    const double centre = (sum_y - (gain * sum_x)) / n;
    if (!ysf_word_finite(gain) || !ysf_word_finite(centre) || !(6.0 * gain >= (double)DSD_WARM_START_MIN_SPAN)) {
        return 0;
    }
    const double misfit = ysf_word_residual(dibits, values, first, centre, gain) / gain;
    if (!ysf_word_finite(misfit)) {
        return 0;
    }
    out->centre = centre;
    out->gain = gain;
    out->misfit = misfit;
    return 1;
}

/* The level a value slices to against @p fit: thresholds at the centre and the centre +- 2 gain. */
static double
ysf_word_slice(const dsd_ysf_word_fit* fit, float value) {
    const double units = ((double)value - fit->centre) / fit->gain;
    if (units >= 2.0) {
        return 3.0;
    }
    if (units >= 0.0) {
        return 1.0;
    }
    return units >= -2.0 ? -1.0 : -3.0;
}

int
dsd_ysf_word_matches(const char* dibits, const float* values) {
    if (dibits == NULL || values == NULL) {
        return 0;
    }
    for (int i = 0; i < DSD_YSF_WORD_SYMBOLS; i++) {
        /* The hunt's sign rule: a symbol above 0 is positive (frame_sync_symbol_to_dibit()). */
        if ((ysf_word_level(dibits[i]) > 0.0) != (values[i] > 0.0f)) {
            return 0;
        }
    }
    dsd_ysf_word_fit fit;
    if (!dsd_ysf_word_fit_levels(dibits, values, 1, &fit)) {
        return 0;
    }
    for (int i = 1; i < DSD_YSF_WORD_SYMBOLS; i++) {
        if (fabs(ysf_word_slice(&fit, values[i]) - ysf_word_level(dibits[i])) > 0.5) {
            return 0;
        }
    }
    return 1;
}

int
dsd_ysf_word_reread_calibrates(const char* dibits, const float* hunt, const float* reread) {
    dsd_ysf_word_fit reread_fit;
    if (!dsd_ysf_word_fit_levels(dibits, reread, 1, &reread_fit) || !dsd_ysf_word_matches(dibits, reread)) {
        return 0;
    }
    dsd_ysf_word_fit hunt_fit;
    if (!dsd_ysf_word_fit_levels(dibits, hunt, 0, &hunt_fit)) {
        /* The hunt's reading places no levels at all: main's path, whose warm start declines it and keeps the rails. */
        return 0;
    }
    return hunt_fit.misfit > DSD_YSF_HUNT_MISFIT && reread_fit.misfit < 0.5 * hunt_fit.misfit;
}

void
dsd_ysf_word_outer_levels(const dsd_ysf_word_fit* fit, float* out_neg, float* out_pos) {
    *out_neg = (float)(fit->centre - (3.0 * fit->gain));
    *out_pos = (float)(fit->centre + (3.0 * fit->gain));
}
