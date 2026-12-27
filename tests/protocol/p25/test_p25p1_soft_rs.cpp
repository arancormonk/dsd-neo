// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <cstdio>
#include <cstring>
#include <dsd-neo/protocol/p25/p25p1_check_hdu.h>
#include <dsd-neo/protocol/p25/p25p1_check_ldu.h>
#include <dsd-neo/protocol/p25/p25p1_soft.h>
#include <stdint.h>
#include "dsd-neo/core/safe_api.h"

static void
set_symbol(char* symbols, int index, int value) {
    for (int bit = 0; bit < 6; bit++) {
        symbols[(index * 6) + bit] = (char)((value >> (5 - bit)) & 1);
    }
}

static int
get_symbol(const char* symbols, int index) {
    int value = 0;
    for (int bit = 0; bit < 6; bit++) {
        value = (value << 1) | (symbols[(index * 6) + bit] & 1);
    }
    return value;
}

static void
fill_data(char* symbols, int count, int seed) {
    for (int i = 0; i < count; i++) {
        set_symbol(symbols, i, ((seed + (i * 7)) & 0x3F));
    }
}

static void
load_symbols(char* symbols, const uint8_t* values, int count) {
    for (int i = 0; i < count; i++) {
        set_symbol(symbols, i, values[i]);
    }
}

static const uint8_t k_rs36_seed3_parity[16] = {0x1F, 0x01, 0x38, 0x24, 0x0C, 0x2B, 0x29, 0x35,
                                                0x1C, 0x11, 0x2D, 0x0A, 0x11, 0x3D, 0x12, 0x32};
static const uint8_t k_rs36_seed29_parity[16] = {0x19, 0x3C, 0x0A, 0x2A, 0x33, 0x2F, 0x23, 0x23,
                                                 0x08, 0x0C, 0x0F, 0x16, 0x12, 0x04, 0x17, 0x01};
static const uint8_t k_rs36_seed47_parity[16] = {0x3B, 0x2A, 0x19, 0x34, 0x2B, 0x34, 0x24, 0x34,
                                                 0x32, 0x1A, 0x1F, 0x10, 0x3D, 0x12, 0x29, 0x07};
static const uint8_t k_rs24_12_seed11_parity[12] = {0x05, 0x08, 0x00, 0x2B, 0x10, 0x32,
                                                    0x1F, 0x0D, 0x03, 0x2F, 0x27, 0x22};
static const uint8_t k_rs24_12_seed41_parity[12] = {0x25, 0x20, 0x23, 0x16, 0x17, 0x33,
                                                    0x0B, 0x33, 0x27, 0x33, 0x32, 0x2D};
static const uint8_t k_rs24_12_seed37_parity[12] = {0x10, 0x28, 0x1D, 0x00, 0x3A, 0x31,
                                                    0x21, 0x28, 0x29, 0x1F, 0x09, 0x2F};
static const uint8_t k_rs24_16_seed23_parity[8] = {0x25, 0x2A, 0x2C, 0x09, 0x0A, 0x0F, 0x06, 0x29};
static const uint8_t k_rs24_16_seed53_parity[8] = {0x1E, 0x17, 0x10, 0x05, 0x01, 0x22, 0x1B, 0x06};
static const uint8_t k_rs24_16_seed61_parity[8] = {0x29, 0x16, 0x35, 0x13, 0x2D, 0x33, 0x30, 0x0C};
static const uint8_t k_rs24_16_seed17_parity[8] = {0x24, 0x12, 0x1E, 0x0B, 0x1A, 0x07, 0x3B, 0x20};

static void
corrupt_symbol(char* symbols, int index, int mask) {
    set_symbol(symbols, index, get_symbol(symbols, index) ^ (mask & 0x3F));
}

static int
expect_eq_int(const char* name, int got, int expected) {
    if (got != expected) {
        DSD_FPRINTF(stderr, "%s: expected %d, got %d\n", name, expected, got);
        return 1;
    }
    return 0;
}

static int
test_ranked_erasure_mapping(void) {
    uint8_t data_reliab[20];
    uint8_t parity_reliab[16];
    int erasures[16];

    DSD_MEMSET(data_reliab, 255, sizeof(data_reliab));
    DSD_MEMSET(parity_reliab, 255, sizeof(parity_reliab));
    parity_reliab[3] = 10;
    data_reliab[4] = 20;

    int n = p25p1_build_rs_ranked_erasures(data_reliab, 20, parity_reliab, 16, 2, erasures, 16);
    int rc = 0;
    rc |= expect_eq_int("hdu erasure count", n, 2);
    rc |= expect_eq_int("hdu parity position", erasures[0], 3);
    rc |= expect_eq_int("hdu data position", erasures[1], 20);

    DSD_MEMSET(data_reliab, 255, sizeof(data_reliab));
    DSD_MEMSET(parity_reliab, 255, sizeof(parity_reliab));
    parity_reliab[7] = 8;
    data_reliab[9] = 9;
    n = p25p1_build_rs_ranked_erasures(data_reliab, 16, parity_reliab, 8, 2, erasures, 8);
    rc |= expect_eq_int("ldu2 erasure count", n, 2);
    rc |= expect_eq_int("ldu2 parity position", erasures[0], 7);
    rc |= expect_eq_int("ldu2 data position", erasures[1], 17);

    DSD_MEMSET(data_reliab, 255, sizeof(data_reliab));
    DSD_MEMSET(parity_reliab, 255, sizeof(parity_reliab));
    parity_reliab[8] = 80;
    data_reliab[5] = 90;
    n = p25p1_build_rs_ranked_erasures(data_reliab, 12, parity_reliab, 12, 2, erasures, 12);
    rc |= expect_eq_int("high confidence ranked count", n, 2);
    rc |= expect_eq_int("high confidence weakest parity", erasures[0], 8);
    rc |= expect_eq_int("high confidence weakest data", erasures[1], 17);
    return rc;
}

static int
test_hdu_soft_rs(void) {
    char data[20 * 6];
    char parity[16 * 6];
    char expected[20 * 6];
    int erasures[10];

    fill_data(data, 20, 3);
    load_symbols(parity, k_rs36_seed3_parity, 16);
    DSD_MEMCPY(expected, data, sizeof(data));

    for (int i = 0; i < 10; i++) {
        corrupt_symbol(data, i, 0x21 + i);
        erasures[i] = 16 + i;
    }

    char hard_data[20 * 6];
    DSD_MEMCPY(hard_data, data, sizeof(data));
    if (check_and_fix_redsolomon_36_20_17(hard_data, parity) == 0) {
        DSD_FPRINTF(stderr, "hdu hard RS unexpectedly corrected 10 symbol errors\n");
        return 1;
    }
    if (check_and_fix_redsolomon_36_20_17_soft(data, parity, erasures, 10) != 0) {
        DSD_FPRINTF(stderr, "hdu soft RS failed\n");
        return 1;
    }
    if (std::memcmp(data, expected, sizeof(data)) != 0) {
        DSD_FPRINTF(stderr, "hdu soft RS data mismatch\n");
        return 1;
    }
    return 0;
}

static int
test_hdu_soft_rs_mixed_errors_and_erasures(void) {
    char data[20 * 6];
    char parity[16 * 6];
    char expected[20 * 6];
    int erasures[10];

    fill_data(data, 20, 29);
    load_symbols(parity, k_rs36_seed29_parity, 16);
    DSD_MEMCPY(expected, data, sizeof(data));

    corrupt_symbol(data, 0, 0x07);
    corrupt_symbol(data, 1, 0x19);
    for (int i = 0; i < 10; i++) {
        corrupt_symbol(data, i + 2, 0x21 + i);
        erasures[i] = 16 + i + 2;
    }

    char hard_data[20 * 6];
    DSD_MEMCPY(hard_data, data, sizeof(data));
    if (check_and_fix_redsolomon_36_20_17(hard_data, parity) == 0) {
        DSD_FPRINTF(stderr, "hdu hard RS unexpectedly corrected mixed 12 symbol errors\n");
        return 1;
    }
    if (check_and_fix_redsolomon_36_20_17_soft(data, parity, erasures, 10) != 0) {
        DSD_FPRINTF(stderr, "hdu mixed errors+erasures soft RS failed\n");
        return 1;
    }
    if (std::memcmp(data, expected, sizeof(data)) != 0) {
        DSD_FPRINTF(stderr, "hdu mixed errors+erasures data mismatch\n");
        return 1;
    }
    return 0;
}

static int
test_hdu_golay24_6_decode(void) {
    char hex[6];
    char parity[12];
    char expected[6];

    set_symbol(hex, 0, 0x2A);
    DSD_MEMCPY(expected, hex, sizeof(hex));
    static const char parity_reference[12] = {0, 0, 1, 0, 0, 0, 1, 1, 0, 1, 0, 1};
    DSD_MEMCPY(parity, parity_reference, sizeof(parity));

    char data_fix[6];
    char parity_fix[12];
    DSD_MEMCPY(data_fix, hex, sizeof(data_fix));
    DSD_MEMCPY(parity_fix, parity, sizeof(parity_fix));
    data_fix[0] ^= 1;
    data_fix[5] ^= 1;
    parity_fix[3] ^= 1;

    int fixed = 0;
    if (check_and_fix_golay_24_6(data_fix, parity_fix, &fixed) != 0) {
        DSD_FPRINTF(stderr, "hdu Golay(24,6) failed to correct three errors\n");
        return 1;
    }
    if (std::memcmp(data_fix, expected, sizeof(data_fix)) != 0 || fixed <= 0) {
        DSD_FPRINTF(stderr, "hdu Golay(24,6) corrected data mismatch fixed=%d\n", fixed);
        return 1;
    }

    DSD_MEMCPY(data_fix, hex, sizeof(data_fix));
    DSD_MEMCPY(parity_fix, parity, sizeof(parity_fix));
    data_fix[0] ^= 1;
    data_fix[1] ^= 1;
    data_fix[2] ^= 1;
    parity_fix[0] ^= 1;
    fixed = 0;
    if (check_and_fix_golay_24_6(data_fix, parity_fix, &fixed) == 0) {
        DSD_FPRINTF(stderr, "hdu Golay(24,6) unexpectedly corrected four errors\n");
        return 1;
    }
    return 0;
}

static int
test_hdu_ranked_reliability_above_threshold(void) {
    char data[20 * 6];
    char parity[16 * 6];
    char expected[20 * 6];
    uint8_t data_reliab[20];
    uint8_t parity_reliab[16];

    fill_data(data, 20, 47);
    load_symbols(parity, k_rs36_seed47_parity, 16);
    DSD_MEMCPY(expected, data, sizeof(data));

    DSD_MEMSET(data_reliab, 200, sizeof(data_reliab));
    DSD_MEMSET(parity_reliab, 200, sizeof(parity_reliab));
    for (int i = 0; i < 10; i++) {
        corrupt_symbol(data, i, 0x11 + i);
        data_reliab[i] = 100;
    }

    if (p25p1_rs_36_20_17_soft_reliability(NULL, parity, data_reliab, parity_reliab) != 1
        || p25p1_rs_36_20_17_soft_reliability(data, NULL, data_reliab, parity_reliab) != 1
        || p25p1_rs_36_20_17_soft_reliability(data, parity, NULL, parity_reliab) != 1
        || p25p1_rs_36_20_17_soft_reliability(data, parity, data_reliab, NULL) != 1) {
        DSD_FPRINTF(stderr, "hdu ranked reliability NULL guard failed\n");
        return 1;
    }

    char hard_data[20 * 6];
    DSD_MEMCPY(hard_data, data, sizeof(data));
    if (check_and_fix_redsolomon_36_20_17(hard_data, parity) == 0) {
        DSD_FPRINTF(stderr, "hdu hard RS unexpectedly corrected 10 weak high-confidence errors\n");
        return 1;
    }
    if (p25p1_rs_36_20_17_soft_reliability(data, parity, data_reliab, parity_reliab) != 0) {
        DSD_FPRINTF(stderr, "hdu ranked reliability soft RS failed\n");
        return 1;
    }
    if (std::memcmp(data, expected, sizeof(data)) != 0) {
        DSD_FPRINTF(stderr, "hdu ranked reliability data mismatch\n");
        return 1;
    }
    return 0;
}

static int
test_ldu1_soft_rs(void) {
    char data[12 * 6];
    char parity[12 * 6];
    char expected[12 * 6];
    int erasures[7];

    fill_data(data, 12, 11);
    load_symbols(parity, k_rs24_12_seed11_parity, 12);
    DSD_MEMCPY(expected, data, sizeof(data));

    for (int i = 0; i < 7; i++) {
        corrupt_symbol(data, i, 0x13 + i);
        erasures[i] = 12 + i;
    }

    char hard_data[12 * 6];
    DSD_MEMCPY(hard_data, data, sizeof(data));
    if (check_and_fix_reedsolomon_24_12_13(hard_data, parity) == 0) {
        DSD_FPRINTF(stderr, "ldu1 hard RS unexpectedly corrected 7 symbol errors\n");
        return 1;
    }
    if (check_and_fix_reedsolomon_24_12_13_soft(data, parity, erasures, 7) != 0) {
        DSD_FPRINTF(stderr, "ldu1 soft RS failed\n");
        return 1;
    }
    if (std::memcmp(data, expected, sizeof(data)) != 0) {
        DSD_FPRINTF(stderr, "ldu1 soft RS data mismatch\n");
        return 1;
    }
    return 0;
}

static int
test_ldu1_soft_rs_mixed_errors_and_erasures(void) {
    char data[12 * 6];
    char parity[12 * 6];
    char expected[12 * 6];
    int erasures[7];

    fill_data(data, 12, 41);
    load_symbols(parity, k_rs24_12_seed41_parity, 12);
    DSD_MEMCPY(expected, data, sizeof(data));

    corrupt_symbol(data, 0, 0x05);
    corrupt_symbol(data, 1, 0x26);
    for (int i = 0; i < 7; i++) {
        corrupt_symbol(data, i + 2, 0x11 + i);
        erasures[i] = 12 + i + 2;
    }

    char hard_data[12 * 6];
    DSD_MEMCPY(hard_data, data, sizeof(data));
    if (check_and_fix_reedsolomon_24_12_13(hard_data, parity) == 0) {
        DSD_FPRINTF(stderr, "ldu1 hard RS unexpectedly corrected mixed 9 symbol errors\n");
        return 1;
    }
    if (check_and_fix_reedsolomon_24_12_13_soft(data, parity, erasures, 7) != 0) {
        DSD_FPRINTF(stderr, "ldu1 mixed errors+erasures soft RS failed\n");
        return 1;
    }
    if (std::memcmp(data, expected, sizeof(data)) != 0) {
        DSD_FPRINTF(stderr, "ldu1 mixed errors+erasures data mismatch\n");
        return 1;
    }
    return 0;
}

static int
test_ldu1_ranked_reliability_above_threshold(void) {
    char data[12 * 6];
    char parity[12 * 6];
    char expected[12 * 6];
    uint8_t data_reliab[12];
    uint8_t parity_reliab[12];

    fill_data(data, 12, 37);
    load_symbols(parity, k_rs24_12_seed37_parity, 12);
    DSD_MEMCPY(expected, data, sizeof(data));

    DSD_MEMSET(data_reliab, 200, sizeof(data_reliab));
    DSD_MEMSET(parity_reliab, 200, sizeof(parity_reliab));
    for (int i = 0; i < 7; i++) {
        corrupt_symbol(data, i, 0x17 + i);
        data_reliab[i] = 100;
    }

    if (p25p1_rs_24_12_13_soft_reliability(NULL, parity, data_reliab, parity_reliab) != 1
        || p25p1_rs_24_12_13_soft_reliability(data, NULL, data_reliab, parity_reliab) != 1
        || p25p1_rs_24_12_13_soft_reliability(data, parity, NULL, parity_reliab) != 1
        || p25p1_rs_24_12_13_soft_reliability(data, parity, data_reliab, NULL) != 1) {
        DSD_FPRINTF(stderr, "ldu1 ranked reliability NULL guard failed\n");
        return 1;
    }

    char hard_data[12 * 6];
    DSD_MEMCPY(hard_data, data, sizeof(data));
    if (check_and_fix_reedsolomon_24_12_13(hard_data, parity) == 0) {
        DSD_FPRINTF(stderr, "ldu1 hard RS unexpectedly corrected 7 weak high-confidence errors\n");
        return 1;
    }
    if (p25p1_rs_24_12_13_soft_reliability(data, parity, data_reliab, parity_reliab) != 0) {
        DSD_FPRINTF(stderr, "ldu1 ranked reliability soft RS failed\n");
        return 1;
    }
    if (std::memcmp(data, expected, sizeof(data)) != 0) {
        DSD_FPRINTF(stderr, "ldu1 ranked reliability data mismatch\n");
        return 1;
    }
    return 0;
}

static int
test_ldu2_soft_rs(void) {
    char data[16 * 6];
    char parity[8 * 6];
    char expected[16 * 6];
    int erasures[5];

    fill_data(data, 16, 23);
    load_symbols(parity, k_rs24_16_seed23_parity, 8);
    DSD_MEMCPY(expected, data, sizeof(data));

    for (int i = 0; i < 5; i++) {
        corrupt_symbol(data, i, 0x0D + i);
        erasures[i] = 8 + i;
    }

    char hard_data[16 * 6];
    DSD_MEMCPY(hard_data, data, sizeof(data));
    if (check_and_fix_reedsolomon_24_16_9(hard_data, parity) == 0) {
        DSD_FPRINTF(stderr, "ldu2 hard RS unexpectedly corrected 5 symbol errors\n");
        return 1;
    }
    if (check_and_fix_reedsolomon_24_16_9_soft(data, parity, erasures, 5) != 0) {
        DSD_FPRINTF(stderr, "ldu2 soft RS failed\n");
        return 1;
    }
    if (std::memcmp(data, expected, sizeof(data)) != 0) {
        DSD_FPRINTF(stderr, "ldu2 soft RS data mismatch\n");
        return 1;
    }
    return 0;
}

static int
test_ldu2_soft_rs_mixed_errors_and_erasures(void) {
    char data[16 * 6];
    char parity[8 * 6];
    char expected[16 * 6];
    int erasures[5];

    fill_data(data, 16, 53);
    load_symbols(parity, k_rs24_16_seed53_parity, 8);
    DSD_MEMCPY(expected, data, sizeof(data));

    corrupt_symbol(data, 0, 0x3A);
    for (int i = 0; i < 5; i++) {
        corrupt_symbol(data, i + 1, 0x09 + i);
        erasures[i] = 8 + i + 1;
    }

    char hard_data[16 * 6];
    DSD_MEMCPY(hard_data, data, sizeof(data));
    if (check_and_fix_reedsolomon_24_16_9(hard_data, parity) == 0) {
        DSD_FPRINTF(stderr, "ldu2 hard RS unexpectedly corrected mixed 6 symbol errors\n");
        return 1;
    }
    if (check_and_fix_reedsolomon_24_16_9_soft(data, parity, erasures, 5) != 0) {
        DSD_FPRINTF(stderr, "ldu2 mixed errors+erasures soft RS failed\n");
        return 1;
    }
    if (std::memcmp(data, expected, sizeof(data)) != 0) {
        DSD_FPRINTF(stderr, "ldu2 mixed errors+erasures data mismatch\n");
        return 1;
    }
    return 0;
}

static int
test_ldu2_ranked_reliability_above_threshold(void) {
    char data[16 * 6];
    char parity[8 * 6];
    char expected[16 * 6];
    uint8_t data_reliab[16];
    uint8_t parity_reliab[8];

    fill_data(data, 16, 61);
    load_symbols(parity, k_rs24_16_seed61_parity, 8);
    DSD_MEMCPY(expected, data, sizeof(data));

    DSD_MEMSET(data_reliab, 200, sizeof(data_reliab));
    DSD_MEMSET(parity_reliab, 200, sizeof(parity_reliab));
    for (int i = 0; i < 5; i++) {
        corrupt_symbol(data, i, 0x15 + i);
        data_reliab[i] = 100;
    }

    char hard_data[16 * 6];
    DSD_MEMCPY(hard_data, data, sizeof(data));
    if (check_and_fix_reedsolomon_24_16_9(hard_data, parity) == 0) {
        DSD_FPRINTF(stderr, "ldu2 hard RS unexpectedly corrected 5 weak high-confidence errors\n");
        return 1;
    }
    if (p25p1_rs_24_16_9_soft_reliability(data, parity, data_reliab, parity_reliab) != 0) {
        DSD_FPRINTF(stderr, "ldu2 ranked reliability soft RS failed\n");
        return 1;
    }
    if (std::memcmp(data, expected, sizeof(data)) != 0) {
        DSD_FPRINTF(stderr, "ldu2 ranked reliability data mismatch\n");
        return 1;
    }
    return 0;
}

static int
test_ldu2_ranked_reliability_null_guards(void) {
    char data[16 * 6];
    char parity[8 * 6];
    uint8_t data_reliab[16];
    uint8_t parity_reliab[8];

    fill_data(data, 16, 17);
    load_symbols(parity, k_rs24_16_seed17_parity, 8);

    DSD_MEMSET(data_reliab, 200, sizeof(data_reliab));
    DSD_MEMSET(parity_reliab, 200, sizeof(parity_reliab));

    if (p25p1_rs_24_16_9_soft_reliability(NULL, parity, data_reliab, parity_reliab) != 1
        || p25p1_rs_24_16_9_soft_reliability(data, NULL, data_reliab, parity_reliab) != 1
        || p25p1_rs_24_16_9_soft_reliability(data, parity, NULL, parity_reliab) != 1
        || p25p1_rs_24_16_9_soft_reliability(data, parity, data_reliab, NULL) != 1) {
        DSD_FPRINTF(stderr, "ldu2 ranked reliability NULL guard failed\n");
        return 1;
    }
    return 0;
}

/* ---- What the hard decode and the soft retry must refuse ---- */

namespace {

typedef int (*RsHardDecode)(char* data, const char* parity);
typedef int (*RsErasureDecode)(char* data, const char* parity, const int* erasures, int n_erasures);
typedef int (*RsReliabilityDecode)(char* data, const char* parity, const uint8_t* data_reliab,
                                   const uint8_t* parity_reliab);

/* One Phase 1 code: an RS(63) code whose positions n_parity + n_data..62 are zero and never sent. */
struct P1Code {
    const char* name;
    int n_data;
    int n_parity;
    int correctable; // errors a hard decode corrects, half the parity symbols
    int soft_cap;    // the most symbols the soft retry may erase
    RsHardDecode hard;
    RsErasureDecode erase;
    RsReliabilityDecode soft;
    int seed; // of the clean word: fill_data() with this seed, and its parity
    const uint8_t* parity;
    int max_random_accepts; // of kRandomWords random words, several times what the soft cap's bound predicts
};

const int kRandomWords = 2000;

const P1Code kP1Codes[] = {
    {"HDU", 20, 16, 8, 7, check_and_fix_redsolomon_36_20_17, check_and_fix_redsolomon_36_20_17_soft,
     p25p1_rs_36_20_17_soft_reliability, 47, k_rs36_seed47_parity, 4},
    {"LDU1/TDULC", 12, 12, 6, 5, check_and_fix_reedsolomon_24_12_13, check_and_fix_reedsolomon_24_12_13_soft,
     p25p1_rs_24_12_13_soft_reliability, 37, k_rs24_12_seed37_parity, 5},
    {"LDU2", 16, 8, 4, 2, check_and_fix_reedsolomon_24_16_9, check_and_fix_reedsolomon_24_16_9_soft,
     p25p1_rs_24_16_9_soft_reliability, 61, k_rs24_16_seed61_parity, 32},
};

/* A received word in the decoders' position order (parity first, then data), with each symbol's reliability. */
struct P1Word {
    int symbols[36];
    uint8_t reliab[36];
};

struct P1Bits {
    char data[20 * 6];
    char parity[16 * 6];
    uint8_t data_reliab[20];
    uint8_t parity_reliab[16];
};

} // namespace

static P1Bits
p1_bits(const P1Code& code, const P1Word& word) {
    P1Bits bits = {};
    for (int i = 0; i < code.n_parity; i++) {
        set_symbol(bits.parity, i, word.symbols[i]);
        bits.parity_reliab[i] = word.reliab[i];
    }
    for (int i = 0; i < code.n_data; i++) {
        set_symbol(bits.data, i, word.symbols[code.n_parity + i]);
        bits.data_reliab[i] = word.reliab[code.n_parity + i];
    }
    return bits;
}

static P1Word
p1_clean_word(const P1Code& code) {
    P1Word word = {};
    char data[20 * 6] = {0};
    fill_data(data, code.n_data, code.seed);
    for (int i = 0; i < code.n_parity + code.n_data; i++) {
        word.symbols[i] = i < code.n_parity ? code.parity[i] : get_symbol(data, i - code.n_parity);
        word.reliab[i] = 200;
    }
    return word;
}

/* The hard decode, the decode with each erasure count the retry tries, and the retry itself refuse @p word and leave its
   data as received. The retry works on a copy, so only the decode under it shows a write on refusal. */
static int
expect_refused(const P1Code& code, const P1Word& word, const char* what) {
    int rc = 0;
    const P1Bits sent = p1_bits(code, word);
    P1Bits hard = sent;
    if (code.hard(hard.data, hard.parity) == 0) {
        DSD_FPRINTF(stderr, "%s: hard decode accepted %s\n", code.name, what);
        rc = 1;
    }
    int erasures[16];
    const int n_ranked = p25p1_build_rs_ranked_erasures(sent.data_reliab, code.n_data, sent.parity_reliab,
                                                        code.n_parity, code.soft_cap, erasures, code.soft_cap);
    for (int n = 1; n <= n_ranked; n++) {
        P1Bits erased = sent;
        if (code.erase(erased.data, erased.parity, erasures, n) == 0
            || std::memcmp(erased.data, sent.data, sizeof(sent.data)) != 0) {
            DSD_FPRINTF(stderr, "%s: a decode with %d erasures accepted or changed %s\n", code.name, n, what);
            rc = 1;
        }
    }
    P1Bits soft = sent;
    if (code.soft(soft.data, soft.parity, soft.data_reliab, soft.parity_reliab) == 0) {
        DSD_FPRINTF(stderr, "%s: soft retry accepted %s\n", code.name, what);
        rc = 1;
    }
    if (std::memcmp(hard.data, sent.data, sizeof(sent.data)) != 0
        || std::memcmp(soft.data, sent.data, sizeof(sent.data)) != 0) {
        DSD_FPRINTF(stderr, "%s: a refused decode changed the data of %s\n", code.name, what);
        rc = 1;
    }
    return rc;
}

static int
gf64_mul(int a, int b) {
    int product = 0;
    for (int bit = 0; bit < 6; bit++) {
        if (((b >> bit) & 1) != 0) {
            product ^= a << bit;
        }
    }
    for (int bit = 10; bit >= 6; bit--) { // modulo x^6 + x + 1
        if (((product >> bit) & 1) != 0) {
            product ^= 0x43 << (bit - 6);
        }
    }
    return product;
}

/* A codeword of the RS(63) code that is not one of the shortened code: its generator polynomial, whose top coefficient
   (1) lands on the first never-sent position. As received, that position is the zero every decoder assumes. */
static P1Word
p1_never_sent_word(const P1Code& code) {
    int generator[17] = {1};
    int root = 1;
    for (int degree = 0; degree < code.n_parity; degree++) {
        root = gf64_mul(root, 2);
        for (int i = degree + 1; i > 0; i--) {
            generator[i] = generator[i - 1] ^ gf64_mul(generator[i], root);
        }
        generator[0] = gf64_mul(generator[0], root);
    }
    P1Word word = {};
    for (int i = 0; i < code.n_parity + code.n_data; i++) {
        word.reliab[i] = 200;
    }
    for (int i = 0; i < code.n_parity; i++) {
        word.symbols[code.n_data + i] = generator[i];
    }
    return word;
}

/* A decode that "corrects" a symbol the transmitter never sends found no word of the shortened code. */
static int
test_never_sent_correction_refused(void) {
    int rc = 0;
    for (const P1Code& code : kP1Codes) {
        // That RS(63) codeword with a wrong data symbol too, both within a hard decode's reach.
        P1Word reachable = p1_never_sent_word(code);
        reachable.symbols[code.n_parity] ^= 0x15;
        rc |= expect_refused(code, reachable, "a never-sent correction");

        // Past the hard decode: the never-sent error and as many sent ones as a hard decode corrects, two of them the
        // weakest symbols, so a retry that erases both is back within the code's distance.
        P1Word word = p1_never_sent_word(code);
        for (int i = 0; i < code.correctable; i++) {
            const int position = code.n_parity - 2 + i; // the parity's last two and the first data symbols
            word.symbols[position] ^= 0x15 + i;
            word.reliab[position] = i < 2 ? (uint8_t)(100 + i) : (uint8_t)200;
        }
        rc |= expect_refused(code, word, "a never-sent correction within the soft retry's reach");
    }
    return rc;
}

/* An LDU2 whose voice stops partway: the site fills the rest of the frame with one repeating dibit pattern, the
   encryption sync's hex words too, and every symbol is received well. No codeword is near them. */
static int
test_filled_ldu2_refused(void) {
    static const uint8_t data[16] = {052, 002, 002, 002, 052, 002, 002, 052, 002, 022, 022, 022, 000, 000, 000, 000};
    static const uint8_t parity[8] = {052, 002, 002, 002, 052, 002, 002, 002};
    static const uint8_t data_reliab[16] = {201, 205, 214, 201, 225, 219, 224, 207,
                                            239, 241, 239, 226, 202, 206, 202, 195};
    static const uint8_t parity_reliab[8] = {185, 189, 188, 182, 190, 195, 201, 195};
    const P1Code& ldu2 = kP1Codes[2];
    P1Word word = {};
    for (int i = 0; i < 8; i++) {
        word.symbols[i] = parity[i];
        word.reliab[i] = parity_reliab[i];
    }
    for (int i = 0; i < 16; i++) {
        word.symbols[8 + i] = data[i];
        word.reliab[8 + i] = data_reliab[i];
    }
    return expect_refused(ldu2, word, "the fill of a cut-off LDU2");
}

/* The most errors a perfect ranking recovers: the cap's erasures all on wrong symbols, and half of the check symbols
   left over in errors the ranking missed. One more is refused. */
static int
test_soft_cap_boundary(void) {
    int rc = 0;
    for (const P1Code& code : kP1Codes) {
        const P1Word clean = p1_clean_word(code);
        const P1Bits want = p1_bits(code, clean);
        const int recoverable = code.soft_cap + ((code.n_parity - code.soft_cap) / 2);
        P1Word word = clean;
        for (int i = 0; i <= recoverable; i++) {
            if (i == recoverable) {
                P1Bits hard = p1_bits(code, word);
                if (code.hard(hard.data, hard.parity) == 0) {
                    DSD_FPRINTF(stderr, "%s: hard decode accepted %d errors\n", code.name, recoverable);
                    rc = 1;
                }
                P1Bits soft = p1_bits(code, word);
                if (code.soft(soft.data, soft.parity, soft.data_reliab, soft.parity_reliab) != 0
                    || std::memcmp(soft.data, want.data, sizeof(want.data)) != 0) {
                    DSD_FPRINTF(stderr, "%s: soft retry lost a word with %d errors\n", code.name, recoverable);
                    rc = 1;
                }
            }
            const int position = code.n_parity - 2 + i; // across the parity and the data
            word.symbols[position] ^= 0x11 + i;
            word.reliab[position] = (uint8_t)(100 + i);
        }
        rc |= expect_refused(code, word, "one error more than the soft retry recovers");
    }
    return rc;
}

/* Random words, every symbol weak: the retry's whole ladder passes only the few its erasure cap allows for. */
static int
test_random_words_refused(void) {
    int rc = 0;
    uint32_t lfsr = 0x5EED1234U;
    for (const P1Code& code : kP1Codes) {
        int accepted = 0;
        for (int trial = 0; trial < kRandomWords; trial++) {
            P1Word word = {};
            for (int i = 0; i < code.n_parity + code.n_data; i++) {
                for (int step = 0; step < 6; step++) {
                    lfsr = (lfsr >> 1) ^ ((lfsr & 1U) != 0U ? 0xA3000000U : 0U);
                    word.symbols[i] = ((word.symbols[i] << 1) | (int)(lfsr & 1U)) & 0x3F;
                }
                word.reliab[i] = (uint8_t)(1 + ((lfsr >> 8) % 60U));
            }
            P1Bits bits = p1_bits(code, word);
            if (code.soft(bits.data, bits.parity, bits.data_reliab, bits.parity_reliab) == 0) {
                accepted++;
            }
        }
        if (accepted > code.max_random_accepts) {
            DSD_FPRINTF(stderr, "%s: soft retry accepted %d of %d random words, want at most %d\n", code.name, accepted,
                        kRandomWords, code.max_random_accepts);
            rc = 1;
        }
    }
    return rc;
}

int
main(void) {
    int rc = 0;
    rc |= test_ranked_erasure_mapping();
    rc |= test_hdu_soft_rs();
    rc |= test_hdu_soft_rs_mixed_errors_and_erasures();
    rc |= test_hdu_golay24_6_decode();
    rc |= test_hdu_ranked_reliability_above_threshold();
    rc |= test_ldu1_soft_rs();
    rc |= test_ldu1_soft_rs_mixed_errors_and_erasures();
    rc |= test_ldu1_ranked_reliability_above_threshold();
    rc |= test_ldu2_soft_rs();
    rc |= test_ldu2_soft_rs_mixed_errors_and_erasures();
    rc |= test_ldu2_ranked_reliability_above_threshold();
    rc |= test_ldu2_ranked_reliability_null_guards();
    rc |= test_never_sent_correction_refused();
    rc |= test_filled_ldu2_refused();
    rc |= test_soft_cap_boundary();
    rc |= test_random_words_refused();
    if (rc == 0) {
        DSD_FPRINTF(stderr, "PASSED: P25P1 soft RS tests passed\n");
    }
    return rc;
}
