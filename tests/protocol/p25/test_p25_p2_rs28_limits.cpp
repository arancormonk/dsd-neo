// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2025 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * P25 Phase 2 RS(63,35) correction limits on known codewords.
 *
 * The codewords below come from an independent codec (ezpwd-reed-solomon's RS<63,35>), so a mistake shared by
 * this project's encoder and decoder shows here. The shortened data symbols are zero (FACCH 0..8, SACCH 0..4, ESS
 * 0..18). Symbol errors are injected into the sent symbols to test the correction capacity through the canonical
 * decoders with only the punctured parity erased: FACCH is RS(45,26,20) and corrects t=9, SACCH is RS(52,30,23) and
 * corrects t=11, the ESS is RS(44,16,29) with nothing punctured and corrects t=14.
 */

#include <exception>
#include <stdint.h>
#include <stdio.h>
#include <vector>
#include "dsd-neo/core/safe_api.h"

extern "C" {
int p25p2_rs_ess(int payload[96], int parity[168], const int* erasures, int n_erasures);
int p25p2_rs_facch(int payload[156], int parity[114], const int* erasures, int n_erasures);
int p25p2_rs_sacch(int payload[180], int parity[132], const int* erasures, int n_erasures);
}

static const int FACCH_FIXED_ERASURES[9] = {54, 55, 56, 57, 58, 59, 60, 61, 62};
static const int SACCH_FIXED_ERASURES[6] = {57, 58, 59, 60, 61, 62};

namespace {

struct AcchShape {
    const char* name;
    int pad;                      // shortened symbols, RS index 0..pad-1
    int n_parity;                 // sent parity symbols, RS index 35..35+n_parity-1
    uint8_t codeword[63];         // data 0..34, parity 35..62
    uint8_t nonzero_pad_word[63]; // the same data with one shortened symbol nonzero
};

} // namespace

static const AcchShape FACCH = {
    "FACCH",
    9,
    19,
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x12, 0x1B, 0x24, 0x2D, 0x36, 0x3F, 0x08,
     0x11, 0x1A, 0x23, 0x2C, 0x35, 0x3E, 0x07, 0x10, 0x19, 0x22, 0x2B, 0x34, 0x3D, 0x06, 0x0F, 0x18,
     0x21, 0x2A, 0x33, 0x1B, 0x13, 0x21, 0x09, 0x2C, 0x28, 0x0A, 0x05, 0x07, 0x26, 0x00, 0x21, 0x1B,
     0x3D, 0x1B, 0x10, 0x37, 0x26, 0x24, 0x15, 0x2D, 0x1C, 0x11, 0x03, 0x1F, 0x21, 0x03, 0x15},
    {0x2A, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x12, 0x1B, 0x24, 0x2D, 0x36, 0x3F, 0x08,
     0x11, 0x1A, 0x23, 0x2C, 0x35, 0x3E, 0x07, 0x10, 0x19, 0x22, 0x2B, 0x34, 0x3D, 0x06, 0x0F, 0x18,
     0x21, 0x2A, 0x33, 0x39, 0x22, 0x22, 0x2E, 0x37, 0x25, 0x2A, 0x13, 0x1C, 0x17, 0x08, 0x32, 0x2B,
     0x06, 0x18, 0x24, 0x17, 0x09, 0x3B, 0x33, 0x04, 0x28, 0x1C, 0x3D, 0x15, 0x0A, 0x35, 0x2C}};
static const AcchShape SACCH = {
    "SACCH",
    5,
    22,
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x2E, 0x37, 0x00, 0x09, 0x12, 0x1B, 0x24, 0x2D, 0x36, 0x3F, 0x08,
     0x11, 0x1A, 0x23, 0x2C, 0x35, 0x3E, 0x07, 0x10, 0x19, 0x22, 0x2B, 0x34, 0x3D, 0x06, 0x0F, 0x18,
     0x21, 0x2A, 0x33, 0x38, 0x1F, 0x23, 0x0B, 0x32, 0x34, 0x0E, 0x26, 0x0D, 0x3D, 0x03, 0x10, 0x18,
     0x16, 0x21, 0x32, 0x3C, 0x2E, 0x0D, 0x21, 0x2A, 0x24, 0x23, 0x2A, 0x1A, 0x28, 0x32, 0x21},
    {0x2A, 0x00, 0x00, 0x00, 0x00, 0x2E, 0x37, 0x00, 0x09, 0x12, 0x1B, 0x24, 0x2D, 0x36, 0x3F, 0x08,
     0x11, 0x1A, 0x23, 0x2C, 0x35, 0x3E, 0x07, 0x10, 0x19, 0x22, 0x2B, 0x34, 0x3D, 0x06, 0x0F, 0x18,
     0x21, 0x2A, 0x33, 0x1A, 0x2E, 0x20, 0x2C, 0x29, 0x39, 0x2E, 0x30, 0x16, 0x0C, 0x0B, 0x03, 0x28,
     0x2D, 0x22, 0x06, 0x1C, 0x01, 0x12, 0x07, 0x03, 0x10, 0x2E, 0x14, 0x10, 0x03, 0x04, 0x18}};
static const AcchShape ESS = {
    "ESS",
    19,
    28,
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
     0x00, 0x00, 0x00, 0x2C, 0x35, 0x3E, 0x07, 0x10, 0x19, 0x22, 0x2B, 0x34, 0x3D, 0x06, 0x0F, 0x18,
     0x21, 0x2A, 0x33, 0x24, 0x3C, 0x37, 0x3A, 0x1A, 0x2C, 0x2A, 0x2F, 0x14, 0x34, 0x39, 0x32, 0x19,
     0x0D, 0x04, 0x25, 0x34, 0x04, 0x04, 0x1F, 0x12, 0x20, 0x1C, 0x1A, 0x1C, 0x0F, 0x2B, 0x0E},
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
     0x00, 0x00, 0x2A, 0x2C, 0x35, 0x3E, 0x07, 0x10, 0x19, 0x22, 0x2B, 0x34, 0x3D, 0x06, 0x0F, 0x18,
     0x21, 0x2A, 0x33, 0x35, 0x03, 0x39, 0x3C, 0x02, 0x05, 0x01, 0x06, 0x02, 0x05, 0x37, 0x29, 0x18,
     0x1E, 0x33, 0x13, 0x31, 0x1B, 0x06, 0x16, 0x07, 0x0A, 0x0E, 0x22, 0x07, 0x37, 0x1C, 0x3F}};

static void
sym_to_bits6(uint8_t s, int* out6) {
    for (int i = 0; i < 6; i++) {
        out6[i] = (int)((s >> (5 - i)) & 1);
    }
}

static int
expect_eq(const char* tag, int got, int want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "%s: got %d want %d\n", tag, got, want);
        return 1;
    }
    return 0;
}

static int
expect_lt(const char* tag, int got, int maxv) {
    if (got >= maxv) {
        DSD_FPRINTF(stderr, "%s: got %d >= %d\n", tag, got, maxv);
        return 1;
    }
    return 0;
}

static std::vector<uint8_t>
word_of(const uint8_t* symbols) {
    return std::vector<uint8_t>(symbols, symbols + 63);
}

/* Flip all six bits of `count` distinct sent symbols, spread over payload and parity (7 shares no factor with 45, 52 or 44). */
static std::vector<uint8_t>
with_errors(const AcchShape& shape, const std::vector<uint8_t>& cw, int count) {
    std::vector<uint8_t> rx = cw;
    int sent = 35 + shape.n_parity - shape.pad;
    for (int i = 0; i < count; i++) {
        rx[(size_t)shape.pad + (size_t)((i * 7) % sent)] ^= 0x3F;
    }
    return rx;
}

/* Decode the sent symbols of `rx`; the punctured parity is not passed on, as on air. */
static int
decode(const AcchShape& shape, const std::vector<uint8_t>& rx, int payload[180]) {
    int parity_bits[168] = {0};
    int payload_offset = 0;
    int parity_offset = 0;
    for (int i = shape.pad; i < 35; i++) {
        sym_to_bits6(rx[(size_t)i], &payload[payload_offset]);
        payload_offset += 6;
    }
    for (int i = 35; i < 35 + shape.n_parity; i++) {
        sym_to_bits6(rx[(size_t)i], &parity_bits[parity_offset]);
        parity_offset += 6;
    }
    if (shape.pad == ESS.pad) {
        return p25p2_rs_ess(payload, parity_bits, nullptr, 0);
    }
    if (shape.pad == FACCH.pad) {
        return p25p2_rs_facch(payload, parity_bits, FACCH_FIXED_ERASURES, 9);
    }
    return p25p2_rs_sacch(payload, parity_bits, SACCH_FIXED_ERASURES, 6);
}

static int
expect_payload(const char* tag, const AcchShape& shape, const int payload[180], const std::vector<uint8_t>& cw) {
    for (int symbol = shape.pad; symbol < 35; symbol++) {
        int expected[6];
        sym_to_bits6(cw[(size_t)symbol], expected);
        for (int bit = 0; bit < 6; bit++) {
            if (payload[((symbol - shape.pad) * 6) + bit] != expected[bit]) {
                DSD_FPRINTF(stderr, "%s: mismatch at symbol %d bit %d\n", tag, symbol, bit);
                return 1;
            }
        }
    }
    return 0;
}

static int
check_shape(const AcchShape& shape, int t) {
    int rc = 0;
    char tag[64];
    std::vector<uint8_t> cw = word_of(shape.codeword);

    // A clean nonzero vector catches shortened-codeword index and bit-order regressions.
    {
        int payload[180] = {0};
        DSD_SNPRINTF(tag, sizeof(tag), "%s clean nonzero codeword", shape.name);
        rc |= expect_eq(tag, decode(shape, cw, payload), 0);
        rc |= expect_payload(tag, shape, payload, cw);
    }

    // t symbol errors are all corrected.
    {
        int payload[180] = {0};
        DSD_SNPRINTF(tag, sizeof(tag), "%s t=%d", shape.name, t);
        rc |= expect_eq(tag, decode(shape, with_errors(shape, cw, t), payload), t);
        rc |= expect_payload(tag, shape, payload, cw);
    }

    // t+1 symbol errors fail.
    {
        int payload[180] = {0};
        DSD_SNPRINTF(tag, sizeof(tag), "%s t+1=%d fails", shape.name, t + 1);
        rc |= expect_lt(tag, decode(shape, with_errors(shape, cw, t + 1), payload), 0);
    }

    // A codeword of the unshortened code with a nonzero shortened symbol: one error the decode can reach, but only
    // in a symbol known to be zero, so it fails.
    {
        int payload[180] = {0};
        DSD_SNPRINTF(tag, sizeof(tag), "%s pad violation rejected", shape.name);
        rc |= expect_lt(tag, decode(shape, word_of(shape.nonzero_pad_word), payload), 0);
    }
    return rc;
}

int
main(void) try {
    int rc = 0;
    rc |= check_shape(FACCH, 9);
    rc |= check_shape(SACCH, 11);
    rc |= check_shape(ESS, 14);
    return rc;
} catch (const std::exception& e) {

    DSD_FPRINTF(stderr, "Unhandled exception: %s\n", e.what());
    return 1;
} catch (...) {
    DSD_FPRINTF(stderr, "Unhandled exception\n");
    return 1;
}
