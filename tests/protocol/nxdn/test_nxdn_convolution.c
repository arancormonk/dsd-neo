// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * Regression vectors for the NXDN Viterbi hard/soft convolution decoder, checked against a reference decoder for the
 * same code written separately below.
 */

#include <dsd-neo/protocol/nxdn/nxdn_convolution.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "dsd-neo/core/safe_api.h"

static int
expect_byte(const char* tag, size_t index, uint8_t got, uint8_t want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "%s[%zu]: got 0x%02X want 0x%02X\n", tag, index, got, want);
        return 1;
    }
    return 0;
}

static int
expect_buffer(const char* tag, const uint8_t* got, const uint8_t* want, size_t len) {
    int rc = 0;
    for (size_t i = 0U; i < len; i++) {
        rc |= expect_byte(tag, i, got[i], want[i]);
    }
    return rc;
}

/*
 * Reference decoder for the same code: rate 1/2, constraint length 5, generators 1 + D^3 + D^4 and 1 + D + D^2 + D^4.
 * A state holds the last four input bits, the newest in bit 0. An output bit is sent as 0 or 2; it costs the weight of
 * its position times the distance of the observation from it, an observation above 2 reading as 2. Costs are kept
 * exact (64-bit, never normalized). Of two equally costly paths into a state the survivor comes from the predecessor
 * whose oldest bit is 1. The traceback starts at state 0 and gives, for each step, the oldest bit of the survivor's
 * predecessor, the last step in the last output bit (MSB first).
 */
#define REF_MAX_STEPS 512U

typedef struct {
    uint64_t cost[16];
    uint8_t from_upper[REF_MAX_STEPS][16];
    size_t steps;
} ref_viterbi;

static ref_viterbi g_ref;

static unsigned
ref_parity(unsigned v) {
    unsigned p = 0U;
    while (v != 0U) {
        p ^= v & 1U;
        v >>= 1U;
    }
    return p;
}

static uint64_t
ref_bit_cost(unsigned sent_bit, uint8_t observed, uint8_t weight) {
    const int obs = observed > 2U ? 2 : (int)observed;
    const int sent = sent_bit != 0U ? 2 : 0;
    const int dist = sent > obs ? sent - obs : obs - sent;
    return (uint64_t)dist * weight;
}

static void
ref_reset(void) {
    DSD_MEMSET(&g_ref, 0, sizeof(g_ref));
}

static void
ref_begin_block(void) {
    g_ref.steps = 0U;
}

static void
ref_step(uint8_t s0, uint8_t s1, uint8_t w0, uint8_t w1) {
    uint64_t next[16];
    for (unsigned state = 0U; state < 16U; state++) {
        uint64_t via[2];
        for (unsigned upper = 0U; upper < 2U; upper++) {
            const unsigned pred = (upper << 3U) | (state >> 1U);
            const unsigned reg = (pred << 1U) | (state & 1U);
            via[upper] = g_ref.cost[pred] + ref_bit_cost(ref_parity(reg & 0x19U), s0, w0)
                         + ref_bit_cost(ref_parity(reg & 0x17U), s1, w1);
        }
        const unsigned upper = via[1] <= via[0] ? 1U : 0U;
        g_ref.from_upper[g_ref.steps][state] = (uint8_t)upper;
        next[state] = via[upper];
    }
    DSD_MEMCPY(g_ref.cost, next, sizeof(next));
    g_ref.steps++;
}

static void
ref_traceback(uint8_t* out, unsigned int nbits) {
    unsigned state = 0U;
    for (unsigned int k = 0U; k < nbits; k++) {
        const unsigned bit = g_ref.from_upper[g_ref.steps - 1U - k][state];
        const unsigned pos = nbits - 1U - k;
        if (bit != 0U) {
            out[pos / 8U] = (uint8_t)(out[pos / 8U] | (0x80U >> (pos % 8U)));
        } else {
            out[pos / 8U] = (uint8_t)(out[pos / 8U] & ~(0x80U >> (pos % 8U)));
        }
        state = (bit << 3U) | (state >> 1U);
    }
}

static void
ref_decode_soft_symbols(const uint8_t* symbols, const uint8_t* reliabilities, size_t pair_count, unsigned int out_bits,
                        uint8_t* out, size_t out_len) {
    DSD_MEMSET(out, 0, out_len);
    ref_reset();
    for (size_t i = 0U; i < pair_count; i++) {
        ref_step(symbols[i * 2U], symbols[(i * 2U) + 1U], reliabilities[i * 2U], reliabilities[(i * 2U) + 1U]);
    }
    ref_traceback(out, out_bits);
}

static uint32_t
next_random(uint32_t* rng) {
    uint32_t x = *rng;
    x ^= x << 13U;
    x ^= x >> 17U;
    x ^= x << 5U;
    *rng = x;
    return x;
}

static void
decode_hard_symbols(const uint8_t* symbols, size_t pair_count, unsigned int out_bits, uint8_t* out, size_t out_len) {
    DSD_MEMSET(out, 0, out_len);

    CNXDNConvolution_init();
    CNXDNConvolution_start();
    for (size_t i = 0U; i < pair_count; i++) {
        CNXDNConvolution_decode(symbols[i * 2U], symbols[(i * 2U) + 1U]);
    }
    CNXDNConvolution_chainback(out, out_bits);
}

static void
decode_soft_symbols(const uint8_t* symbols, const uint8_t* reliabilities, size_t pair_count, unsigned int out_bits,
                    uint8_t* out, size_t out_len) {
    DSD_MEMSET(out, 0, out_len);

    CNXDNConvolution_init();
    CNXDNConvolution_start();
    for (size_t i = 0U; i < pair_count; i++) {
        CNXDNConvolution_decode_soft(symbols[i * 2U], symbols[(i * 2U) + 1U], reliabilities[i * 2U],
                                     reliabilities[(i * 2U) + 1U]);
    }
    CNXDNConvolution_chainback(out, out_bits);
}

static int
test_hard_decode_vector(void) {
    static const uint8_t symbols[] = {0, 0, 0, 2, 2, 2, 2, 0, 0, 0, 2, 0, 0, 2, 2, 2, 0, 0, 0, 2, 2, 0, 0, 0};
    static const uint8_t expected[] = {0x88U, 0xE0U};

    static const uint8_t unit_weights[sizeof(symbols)] = {
        1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    };

    uint8_t out[sizeof(expected)];
    uint8_t ref[sizeof(expected)];
    decode_hard_symbols(symbols, sizeof(symbols) / 2U, 12U, out, sizeof(out));
    ref_decode_soft_symbols(symbols, unit_weights, sizeof(symbols) / 2U, 12U, ref, sizeof(ref));
    int rc = expect_buffer("hard-decode-reference", ref, expected, sizeof(expected));
    rc |= expect_buffer("hard-decode", out, expected, sizeof(expected));
    return rc;
}

static int
test_soft_decode_vector(void) {
    static const uint8_t symbols[] = {0, 0, 0, 2, 2, 2, 2, 0, 0, 0, 2, 0, 0, 2, 2, 2, 0, 0, 0, 2, 2, 0, 0, 0};
    static const uint8_t reliabilities[sizeof(symbols)] = {
        255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
        255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    };
    static const uint8_t expected[] = {0x03U, 0x00U};

    uint8_t out[sizeof(expected)];
    decode_soft_symbols(symbols, reliabilities, sizeof(symbols) / 2U, 12U, out, sizeof(out));
    return expect_buffer("soft-decode", out, expected, sizeof(expected));
}

static int
test_soft_decode_clamps_large_metrics(void) {
    static const uint8_t symbols[] = {9, 9, 2, 0, 0, 2, 2, 2, 0, 0, 2, 0, 0, 2, 2, 2, 0, 0, 0, 2, 2, 0, 0, 0};
    static const uint8_t reliabilities[sizeof(symbols)] = {
        255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
        255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    };
    static const uint8_t expected[] = {0xD3U, 0x00U};

    uint8_t out[sizeof(expected)];
    decode_soft_symbols(symbols, reliabilities, sizeof(symbols) / 2U, 12U, out, sizeof(out));
    return expect_buffer("soft-clamp", out, expected, sizeof(expected));
}

/* Long runs decoded as M17 decodes its LSF: blocks of 148 steps, each from the path costs the block before left
   (CNXDNConvolution_start() only), each followed by a 144-bit chainback. Each run lasts until the exact path costs
   have passed 16 bits. */
#define LONG_PAIRS 148U
#define LONG_BITS  144U

enum { LONG_HARD = 0, LONG_SOFT = 1, LONG_MIXED = 2 };

static void
make_long_block(uint32_t* rng, int hard, uint8_t* symbols, uint8_t* weights) {
    for (size_t i = 0U; i < (size_t)LONG_PAIRS * 2U; i++) {
        const uint32_t r = next_random(rng);
        if (hard) { /* hard bits as M17 passes them: 0 or 2 */
            symbols[i] = (uint8_t)((r & 1U) * 2U);
            weights[i] = 1U;
        } else if (((r >> 16U) % 4U) == 0U) { /* punctured */
            symbols[i] = 0U;
            weights[i] = 0U;
        } else {
            symbols[i] = (uint8_t)(r % 3U);
            weights[i] = (uint8_t)(r >> 8U);
        }
    }
}

static uint64_t
ref_min_cost(void) {
    uint64_t min = g_ref.cost[0];
    for (unsigned state = 1U; state < 16U; state++) {
        min = g_ref.cost[state] < min ? g_ref.cost[state] : min;
    }
    return min;
}

static int
long_run_decides_as_reference(const char* tag, uint32_t seed, size_t blocks, int kind) {
    uint8_t symbols[LONG_PAIRS * 2U];
    uint8_t weights[LONG_PAIRS * 2U];
    uint8_t out[LONG_BITS / 8U];
    uint8_t ref[LONG_BITS / 8U];
    uint32_t rng = seed;
    CNXDNConvolution_init();
    ref_reset();
    for (size_t b = 0U; b < blocks; b++) {
        const int hard = kind == LONG_HARD || (kind == LONG_MIXED && (b % 2U) == 0U);
        make_long_block(&rng, hard, symbols, weights);
        DSD_MEMSET(out, 0, sizeof(out));
        DSD_MEMSET(ref, 0, sizeof(ref));
        CNXDNConvolution_start();
        ref_begin_block();
        for (size_t i = 0U; i < LONG_PAIRS; i++) {
            const uint8_t s0 = symbols[i * 2U];
            const uint8_t s1 = symbols[(i * 2U) + 1U];
            if (hard) {
                CNXDNConvolution_decode(s0, s1);
            } else {
                CNXDNConvolution_decode_soft(s0, s1, weights[i * 2U], weights[(i * 2U) + 1U]);
            }
            ref_step(s0, s1, weights[i * 2U], weights[(i * 2U) + 1U]);
        }
        CNXDNConvolution_chainback(out, LONG_BITS);
        ref_traceback(ref, LONG_BITS);
        if (memcmp(out, ref, sizeof(out)) != 0) {
            DSD_FPRINTF(stderr, "%s: block %zu decodes differently (exact best path cost %llu)\n", tag, b,
                        (unsigned long long)ref_min_cost());
            return 1;
        }
    }
    if (ref_min_cost() <= UINT16_MAX) {
        DSD_FPRINTF(stderr, "%s: the run ended before the path costs passed 16 bits\n", tag);
        return 1;
    }
    return 0;
}

/* The path costs pass 16 bits after about 850 such hard blocks of noise. */
static int
test_long_runs_decide_as_reference(void) {
    int rc = 0;
    rc |= long_run_decides_as_reference("long-hard", 7U, 1100U, LONG_HARD);
    return rc;
}

static int
test_chainback_zero_bits_preserves_output(void) {
    uint8_t out[2] = {0xA5U, 0x5AU};

    CNXDNConvolution_init();
    CNXDNConvolution_start();
    CNXDNConvolution_chainback(out, 0U);

    int rc = 0;
    rc |= expect_byte("zero-chainback", 0U, out[0], 0xA5U);
    rc |= expect_byte("zero-chainback", 1U, out[1], 0x5AU);
    return rc;
}

int
main(void) {
    int rc = 0;

    rc |= test_hard_decode_vector();
    rc |= test_soft_decode_vector();
    rc |= test_soft_decode_clamps_large_metrics();
    rc |= test_long_runs_decide_as_reference();
    rc |= test_chainback_zero_bits_preserves_output();

    if (rc == 0) {
        printf("NXDN_CONVOLUTION: OK\n");
    }
    return rc;
}
