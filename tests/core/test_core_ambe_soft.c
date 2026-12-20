// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* The helpers that carry a voice frame's per-bit confidences beside its hard bits (<dsd-neo/core/ambe_soft.h>),
 * against the frame order as TIA-102.BABA-1 Annex H lists it, written out here by code word and bit rather than read
 * from the map under test. */

#include <assert.h>
#include <dsd-neo/core/ambe_interleave.h>
#include <dsd-neo/core/ambe_soft.h>
#include <dsd-neo/core/dibit.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/vocoder.h>
#include <limits.h>
#include <stdint.h>
#include <string.h>

/* Annex H: symbol, then (code word, bit) of its Bit 1 and of its Bit 0. */
typedef struct {
    uint8_t high_word, high_bit, low_word, low_bit;
} annex_h_symbol;

/* The annex's columns, read down: on even symbols Bit 1 runs c0 23..6 and Bit 0 runs c0 5..0, then c1 22..11; on odd
 * symbols Bit 1 runs c1 10..0, then c2 10..4, and Bit 0 runs c2 3..0, then c3 13..0. */
static void
annex_h(annex_h_symbol out[DSD_AMBE_2450_DIBITS]) {
    int c0 = 23;      /* Bit 1 of every even symbol */
    int c0_low = 5;   /* Bit 0 of even symbols 0..10 */
    int c1_low = 22;  /* Bit 0 of even symbols 12..34 */
    int odd_high = 0; /* how many odd symbols were laid: c1 10..0, then c2 10..4 */
    int c2_low = 3;   /* Bit 0 of odd symbols 1..7 */
    int c3_low = 13;  /* Bit 0 of odd symbols 9..35 */
    for (int s = 0; s < DSD_AMBE_2450_DIBITS; s++) {
        if ((s & 1) == 0) {
            out[s].high_word = 0;
            out[s].high_bit = (uint8_t)c0--;
            if (s <= 10) {
                out[s].low_word = 0;
                out[s].low_bit = (uint8_t)c0_low--;
            } else {
                out[s].low_word = 1;
                out[s].low_bit = (uint8_t)c1_low--;
            }
        } else {
            if (odd_high < 11) {
                out[s].high_word = 1;
                out[s].high_bit = (uint8_t)(10 - odd_high);
            } else {
                out[s].high_word = 2;
                out[s].high_bit = (uint8_t)(10 - (odd_high - 11));
            }
            odd_high++;
            if (s <= 7) {
                out[s].low_word = 2;
                out[s].low_bit = (uint8_t)c2_low--;
            } else {
                out[s].low_word = 3;
                out[s].low_bit = (uint8_t)c3_low--;
            }
        }
    }
}

static void
test_llr_confidence(void) {
    assert(dsd_soft_llr_confidence(0) == 0U);
    assert(dsd_soft_llr_confidence(1) == 1U);
    assert(dsd_soft_llr_confidence(-1) == 1U);
    assert(dsd_soft_llr_confidence(255) == 255U);
    assert(dsd_soft_llr_confidence(-255) == 255U);
    assert(dsd_soft_llr_confidence(256) == 255U);
    assert(dsd_soft_llr_confidence(INT16_MAX) == 255U);
    assert(dsd_soft_llr_confidence(INT16_MIN) == 255U);
}

static void
test_dibit_bit_confidences(void) {
    uint8_t conf[2] = {7U, 7U};
    dsd_dibit_bit_confidences(NULL, conf);
    assert(conf[0] == 255U && conf[1] == 255U);

    /* The two bits keep their own values, whatever the dibit's one shared reliability says. */
    const dsd_dibit_soft_t uneven = {.reliability = 17U, .llr = {-200, 31}};
    dsd_dibit_bit_confidences(&uneven, conf);
    assert(conf[0] == 200U && conf[1] == 31U);

    /* A measured zero is an erasure, not a missing measurement. */
    const dsd_dibit_soft_t erased = {.reliability = 0U, .llr = {0, 0}};
    dsd_dibit_bit_confidences(&erased, conf);
    assert(conf[0] == 0U && conf[1] == 0U);

    const dsd_dibit_soft_t extreme = {.reliability = 255U, .llr = {INT16_MIN, INT16_MAX}};
    dsd_dibit_bit_confidences(&extreme, conf);
    assert(conf[0] == 255U && conf[1] == 255U);
}

static void
test_put_dibit_follows_annex_h(void) {
    annex_h_symbol order[DSD_AMBE_2450_DIBITS];
    annex_h(order);

    for (int dibit = 0; dibit < 4; dibit++) {
        char fr[4][24];
        uint8_t conf[4][24];
        DSD_MEMSET(fr, 0x55, sizeof fr);
        DSD_MEMSET(conf, 0xAA, sizeof conf);
        for (int s = 0; s < DSD_AMBE_2450_DIBITS; s++) {
            /* A value of its own for every bit of the frame: 1..36 on high bits, 101..136 on low ones. */
            dsd_ambe_2450_put_dibit(fr, conf, s, dibit, (uint8_t)(1 + s), (uint8_t)(101 + s));
        }
        unsigned int written = 0U;
        for (int s = 0; s < DSD_AMBE_2450_DIBITS; s++) {
            const annex_h_symbol* o = &order[s];
            assert(fr[o->high_word][o->high_bit] == (char)(dibit >> 1));
            assert(fr[o->low_word][o->low_bit] == (char)(dibit & 1));
            assert(conf[o->high_word][o->high_bit] == (uint8_t)(1 + s));
            assert(conf[o->low_word][o->low_bit] == (uint8_t)(101 + s));
        }
        for (int row = 0; row < 4; row++) {
            for (int col = 0; col < 24; col++) {
                if (conf[row][col] != 0xAAU) {
                    written++;
                } else {
                    assert(fr[row][col] == 0x55); /* the 24 cells no dibit reaches are left alone */
                }
            }
        }
        assert(written == 72U);
    }
}

static void
test_put_dibit_ignores_indices_outside_the_frame(void) {
    char fr[4][24];
    uint8_t conf[4][24];
    char fr_before[4][24];
    uint8_t conf_before[4][24];
    DSD_MEMSET(fr, 0, sizeof fr);
    DSD_MEMSET(conf, 9, sizeof conf);
    DSD_MEMCPY(fr_before, fr, sizeof fr);
    DSD_MEMCPY(conf_before, conf, sizeof conf);
    dsd_ambe_2450_put_dibit(fr, conf, -1, 3, 200U, 200U);
    dsd_ambe_2450_put_dibit(fr, conf, DSD_AMBE_2450_DIBITS, 3, 200U, 200U);
    dsd_ambe_2450_put_dibit(fr, conf, INT_MAX, 3, 200U, 200U);
    assert(memcmp(fr, fr_before, sizeof fr) == 0);
    assert(memcmp(conf, conf_before, sizeof conf) == 0);
}

static void
test_join_soft_carries_every_cell(void) {
    char fr[4][24];
    uint8_t conf[4][24];
    dsd_vocoder_soft_bit soft[4][24];
    DSD_MEMSET(soft, 0xFF, sizeof soft);
    for (int row = 0; row < 4; row++) {
        for (int col = 0; col < 24; col++) {
            fr[row][col] = (char)((row + col) & 1);
            conf[row][col] = (uint8_t)((row * 24) + col); /* 0 on the first cell, each cell its own value */
        }
    }
    dsd_ambe_2450_join_soft(fr, conf, soft);
    for (int row = 0; row < 4; row++) {
        for (int col = 0; col < 24; col++) {
            assert(soft[row][col].bit == (uint8_t)((row + col) & 1));
            assert(soft[row][col].reliability == (uint8_t)((row * 24) + col));
        }
    }
    /* A bit a descrambler flipped keeps the confidence it was received with. */
    fr[1][5] = (char)(fr[1][5] ^ 1);
    dsd_ambe_2450_join_soft(fr, conf, soft);
    assert(soft[1][5].bit == (uint8_t)(((1 + 5) & 1) ^ 1));
    assert(soft[1][5].reliability == (uint8_t)(24 + 5));
}

int
main(void) {
    test_llr_confidence();
    test_dibit_bit_confidences();
    test_put_dibit_follows_annex_h();
    test_put_dibit_ignores_indices_outside_the_frame();
    test_join_soft_carries_every_cell();
    return 0;
}
