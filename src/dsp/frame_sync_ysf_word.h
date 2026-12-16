// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The YSF frame sync's word-level checks behind the tolerant match and the warm-start choice (issue #1056).
 *
 * Pure functions over the 20 symbols of a YSF word: the hunt's reading (its symbol history) or the re-read the symbol
 * anchor takes on the raw history (dsd_symbol_reread_ysf_word()). Words are given as dibit characters, oldest first,
 * '0' +1, '1' +3, '2' -1, '3' -3 (FUSION_SYNC_DIBITS, INV_FUSION_SYNC_DIBITS).
 */

#ifndef DSD_NEO_SRC_DSP_FRAME_SYNC_YSF_WORD_H_
#define DSD_NEO_SRC_DSP_FRAME_SYNC_YSF_WORD_H_

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Symbols in the YSF frame sync. */
#define DSD_YSF_WORD_SYMBOLS             20
/** The most signs a word the hunt read may have wrong and still be re-read for the tolerant match. */
#define DSD_YSF_TOLERANT_MAX_SIGN_ERRORS 3
/** The hunt's reading misfits its word past this (least-squares residual over the level unit: half the spacing between
    adjacent levels) before a re-read may calibrate the slicer instead. */
#define DSD_YSF_HUNT_MISFIT              1.0

/** A least-squares fit of a word's symbols to its levels: symbol = centre + gain x level (level -3, -1, +1, +3). */
typedef struct {
    double centre;
    double gain;   /**< one level unit; the outer levels lie 6 gain apart */
    double misfit; /**< root-mean-square residual over gain */
} dsd_ysf_word_fit;

/** FUSION_SYNC's signs as bits, the oldest symbol highest, 1 for a positive symbol: what the hunt's rolling sign
    register (frame_sync_runtime_ctx::sign_bits) holds when its last 20 symbols are the word. */
#define DSD_YSF_WORD_SIGN_BITS 0x7B5ADU
#define DSD_YSF_WORD_SIGN_MASK 0xFFFFFU

/** @brief A sign string ('1' or '0' positive, '3' or '2' negative, oldest first) of @p count symbols as bits, the oldest
    highest. */
uint32_t dsd_ysf_word_sign_bits(const char* signs, int count);

/** Whether the low 20 bits of @p x hold one to DSD_YSF_TOLERANT_MAX_SIGN_ERRORS set bits (three at most). */
static inline int
dsd_ysf_word_few_bits(uint32_t x) {
    const uint32_t one = x & (x - 1U);
    const uint32_t two = one & (one - 1U);
    return x != 0U && (two & (two - 1U)) == 0U;
}

/**
 * @brief Whether the hunt's last 20 signs (@p window_bits, as the rolling register holds them) are the YSF word with
 * one to three signs wrong: 1 for the upright word, -1 for the inverted one, 0 for neither (an exact word included).
 * A few bit operations, once a hunted symbol.
 */
static inline int
dsd_ysf_word_near_miss(uint32_t window_bits) {
    const uint32_t upright = (window_bits ^ DSD_YSF_WORD_SIGN_BITS) & DSD_YSF_WORD_SIGN_MASK;
    if (dsd_ysf_word_few_bits(upright)) {
        return 1;
    }
    return dsd_ysf_word_few_bits(upright ^ DSD_YSF_WORD_SIGN_MASK) ? -1 : 0;
}

/**
 * @brief Fit @p values[first..19] to the levels of @p dibits.
 * @return 1 when the fit is usable: every value read finite, the outer levels at least DSD_WARM_START_MIN_SPAN apart
 * the right way round; 0 otherwise.
 */
int dsd_ysf_word_fit_levels(const char* dibits, const float* values, int first, dsd_ysf_word_fit* out);

/**
 * @brief Whether @p values read the word @p dibits in full: every one of the 20 signs against 0 (the hunt's rule), and
 * from the second symbol every four-level dibit against the levels those 19 fit (thresholds at the centre and the
 * centre +- 2 gain). The first symbol is the transmission's first after no carrier when the word opens it, and reads at
 * an inner level's size on clean signals: its sign only.
 */
int dsd_ysf_word_matches(const char* dibits, const float* values);

/**
 * @brief Whether the re-read @p reread, rather than the hunt's reading @p hunt, should warm the slicer for a word the
 * hunt matched exactly: only when the hunt's reading misfits the word's levels past DSD_YSF_HUNT_MISFIT (its 20-symbol
 * fit, the one the warm start would apply), the re-read's 19-symbol fit misfits under half as much, and the re-read
 * reads the word in full (dsd_ysf_word_matches()). Either fit unusable: no.
 */
int dsd_ysf_word_reread_calibrates(const char* dibits, const float* hunt, const float* reread);

/** @brief The outer levels of @p fit: centre -+ 3 gain. */
void dsd_ysf_word_outer_levels(const dsd_ysf_word_fit* fit, float* out_neg, float* out_pos);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_SRC_DSP_FRAME_SYNC_YSF_WORD_H_ */
