// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief A voice frame's per-bit confidences, carried beside its hard bits from the dibit reader to the vocoder.
 *
 * A reader of AMBE 3600x2450 voice keeps two frames of the same shape: the hard bits (`char fr[4][24]`), which the
 * frame's descramblers, late-entry copies and debug prints go on using, and the confidence of each bit
 * (`uint8_t conf[4][24]`). A descrambler that changes a bit leaves its confidence where it is, so the two are joined
 * only when the frame goes to processMbeFrameSoft().
 */

#ifndef DSD_NEO_INCLUDE_DSD_NEO_CORE_AMBE_SOFT_H_
#define DSD_NEO_INCLUDE_DSD_NEO_CORE_AMBE_SOFT_H_

#include <dsd-neo/core/ambe_interleave.h>
#include <dsd-neo/core/dibit.h>
#include <dsd-neo/core/vocoder.h>

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** The weight a bit carries when nothing measured it: a hard decision's, as getDibitSoft() gives one. */
#define DSD_SOFT_CONFIDENCE_HARD 255U

/** A bit's confidence (0 none, 255 full) from its LLR: the magnitude, 255 from there up. */
static inline uint8_t
dsd_soft_llr_confidence(int16_t llr) {
    const int magnitude = llr < 0 ? -(int)llr : (int)llr;
    return (uint8_t)(magnitude > 255 ? 255 : magnitude);
}

/**
 * The confidences of a dibit's two bits, @p conf[0] its high bit's (the sign of the level) and @p conf[1] its low
 * bit's (inner or outer). A NULL @p soft is a dibit with no measurement behind it, and both bits weigh
 * DSD_SOFT_CONFIDENCE_HARD; a measured 0 stays 0 (an erasure).
 */
static inline void
dsd_dibit_bit_confidences(const dsd_dibit_soft_t* soft, uint8_t conf[2]) {
    if (soft == NULL) {
        conf[0] = (uint8_t)DSD_SOFT_CONFIDENCE_HARD;
        conf[1] = (uint8_t)DSD_SOFT_CONFIDENCE_HARD;
        return;
    }
    conf[0] = dsd_soft_llr_confidence(soft->llr[0]);
    conf[1] = dsd_soft_llr_confidence(soft->llr[1]);
}

/**
 * Stores dibit @p index (0..35, in the order received) of an AMBE 3600x2450 frame: its two bits in @p fr and their
 * confidences, @p conf_high and @p conf_low, in the same cells of @p conf. An index outside the frame stores nothing.
 */
static inline void
dsd_ambe_2450_put_dibit(char fr[4][24], uint8_t conf[4][24], int index, int dibit, uint8_t conf_high,
                        uint8_t conf_low) {
    if (index < 0 || index >= DSD_AMBE_2450_DIBITS) {
        return;
    }
    const dsd_ambe_2450_dibit_map_entry* map = &dsd_ambe_2450_dibit_map[index];
    fr[map->high_row][map->high_col] = (char)(1 & (dibit >> 1));
    fr[map->low_row][map->low_col] = (char)(1 & dibit);
    conf[map->high_row][map->high_col] = conf_high;
    conf[map->low_row][map->low_col] = conf_low;
}

/**
 * Joins a frame's hard bits and their confidences into the frame processMbeFrameSoft() takes, all 96 cells: the 24
 * the interleave never reaches go as the caller left them, which is bit 0 at confidence 0 for frames cleared before
 * they were filled.
 */
static inline void
dsd_ambe_2450_join_soft(char fr[4][24], uint8_t conf[4][24], dsd_vocoder_soft_bit out[4][24]) {
    for (int row = 0; row < 4; row++) {
        for (int col = 0; col < 24; col++) {
            out[row][col].bit = (uint8_t)(fr[row][col] & 1);
            out[row][col].reliability = conf[row][col];
        }
    }
}

#ifdef __cplusplus
}
#endif
#endif /* DSD_NEO_INCLUDE_DSD_NEO_CORE_AMBE_SOFT_H_ */
