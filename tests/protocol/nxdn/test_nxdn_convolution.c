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
 * A state holds the last four input bits, the newest in bit 0. Every decode starts from the encoder's all-zero
 * register: state 0 at cost 0, every other state unreachable. An output bit is sent as 0 or 2; it costs the weight of
 * its position times the distance of the observation from it, an observation above 2 reading as 2. Costs are kept
 * exact (64-bit, never normalized). Of two equally costly paths into a state the survivor comes from the predecessor
 * whose oldest bit is 1. The traceback starts at state 0 and gives, for each step, the oldest bit of the survivor's
 * predecessor, the last step in the last output bit (MSB first).
 */
#define REF_MAX_STEPS   2048U
#define REF_UNREACHABLE ((uint64_t)1U << 48U)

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
ref_begin(void) {
    g_ref.cost[0] = 0U;
    for (unsigned state = 1U; state < 16U; state++) {
        g_ref.cost[state] = REF_UNREACHABLE;
    }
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

static uint64_t
ref_min_cost(void) {
    uint64_t min = g_ref.cost[0];
    for (unsigned state = 1U; state < 16U; state++) {
        min = g_ref.cost[state] < min ? g_ref.cost[state] : min;
    }
    return min;
}

static void
ref_decode_soft_symbols(const uint8_t* symbols, const uint8_t* reliabilities, size_t pair_count, unsigned int out_bits,
                        uint8_t* out, size_t out_len) {
    DSD_MEMSET(out, 0, out_len);
    ref_begin();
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
    CNXDNConvolution_start();
    for (size_t i = 0U; i < pair_count; i++) {
        CNXDNConvolution_decode_soft(symbols[i * 2U], symbols[(i * 2U) + 1U], reliabilities[i * 2U],
                                     reliabilities[(i * 2U) + 1U]);
    }
    CNXDNConvolution_chainback(out, out_bits);
}

/* The decoded bits start with the start state's: four zero bits from state 0, then the eight input bits of the one
   codeword closest to the symbols (8 symbol errors; a search over all 256 inputs that start and end in state 0 finds
   no other at that distance). */
static int
test_hard_decode_vector(void) {
    static const uint8_t symbols[] = {0, 0, 0, 2, 2, 2, 2, 0, 0, 0, 2, 0, 0, 2, 2, 2, 0, 0, 0, 2, 2, 0, 0, 0};
    static const uint8_t expected[] = {0x03U, 0x00U};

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
    /* At full confidence the soft decode is the hard one (test_hard_decode_vector(), same symbols). */
    static const uint8_t expected[] = {0x03U, 0x00U};

    uint8_t out[sizeof(expected)];
    uint8_t ref[sizeof(expected)];
    decode_soft_symbols(symbols, reliabilities, sizeof(symbols) / 2U, 12U, out, sizeof(out));
    ref_decode_soft_symbols(symbols, reliabilities, sizeof(symbols) / 2U, 12U, ref, sizeof(ref));
    int rc = expect_buffer("soft-decode-reference", ref, expected, sizeof(expected));
    rc |= expect_buffer("soft-decode", out, expected, sizeof(expected));
    return rc;
}

static int
test_soft_decode_clamps_large_metrics(void) {
    static const uint8_t symbols[] = {9, 9, 2, 0, 0, 2, 2, 2, 0, 0, 2, 0, 0, 2, 2, 2, 0, 0, 0, 2, 2, 0, 0, 0};
    static const uint8_t reliabilities[sizeof(symbols)] = {
        255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
        255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    };
    /* The (9, 9) pair reads as (2, 2): the hard decode of that pair in its place. Three codewords lie 12 symbol errors
       from it (decoding 08 E0, 0C 90 and 0F 00); the tie rule picks 0C 90. */
    static const uint8_t in_range[sizeof(symbols)] = {
        2, 2, 2, 0, 0, 2, 2, 2, 0, 0, 2, 0, 0, 2, 2, 2, 0, 0, 0, 2, 2, 0, 0, 0,
    };
    static const uint8_t expected[] = {0x0CU, 0x90U};

    uint8_t out[sizeof(expected)];
    uint8_t ref[sizeof(expected)];
    uint8_t hard[sizeof(expected)];
    decode_hard_symbols(in_range, sizeof(in_range) / 2U, 12U, hard, sizeof(hard));
    decode_soft_symbols(symbols, reliabilities, sizeof(symbols) / 2U, 12U, out, sizeof(out));
    ref_decode_soft_symbols(symbols, reliabilities, sizeof(symbols) / 2U, 12U, ref, sizeof(ref));
    int rc = expect_buffer("soft-clamp-reference", ref, expected, sizeof(expected));
    rc |= expect_buffer("soft-clamp-hard-in-range", hard, expected, sizeof(expected));
    rc |= expect_buffer("soft-clamp", out, expected, sizeof(expected));
    return rc;
}

/* Tie rule, shared by the hard and soft steps: when both paths into a state cost the same, the survivor comes from the
   predecessor whose oldest bit is 1. Four steps from the start state reach every state, so the fifth step's
   decision at state 0 is the first that can tie: after five zero-weight soft steps (every branch costs 0), or five
   erased hard pairs (1, 1) (every branch costs the same), it is 1, the last of a five-bit chainback (0x08); the four
   before it are the start state's zeros. */
static int
test_zero_weight_step_is_a_tie(void) {
    static const uint8_t symbols[10] = {0};
    static const uint8_t no_weight[10] = {0};
    static const uint8_t erased[10] = {1, 1, 1, 1, 1, 1, 1, 1, 1, 1};
    uint8_t soft[1];
    uint8_t hard[1];
    uint8_t ref[1];
    decode_soft_symbols(symbols, no_weight, 5U, 5U, soft, sizeof(soft));
    decode_hard_symbols(erased, 5U, 5U, hard, sizeof(hard));
    ref_decode_soft_symbols(symbols, no_weight, 5U, 5U, ref, sizeof(ref));
    int rc = expect_byte("tie-reference", 0U, ref[0], 0x08U);
    rc |= expect_byte("tie-hard-erased", 0U, hard[0], 0x08U);
    rc |= expect_byte("tie-soft-zero-weight", 0U, soft[0], 0x08U);
    return rc;
}

/* Observation (2, 0) with only one bit reliable: the decision follows that bit. Four zero-weight steps leave every
   state reached at cost 0; at the fifth, branch 00 from state 0 against 11 from state 8: with weights (255, 0) the
   reliable 2 says 11 (decision 1, 0x08 in a five-bit chainback); with (0, 255) the reliable 0 says 00 (0x00). */
static int
test_one_reliable_bit_decides(void) {
    static const uint8_t symbols[10] = {0, 0, 0, 0, 0, 0, 0, 0, 2, 0};
    static const uint8_t first[10] = {0, 0, 0, 0, 0, 0, 0, 0, 255, 0};
    static const uint8_t second[10] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 255};
    uint8_t out[1];
    uint8_t ref[1];
    int rc = 0;
    decode_soft_symbols(symbols, first, 5U, 5U, out, sizeof(out));
    ref_decode_soft_symbols(symbols, first, 5U, 5U, ref, sizeof(ref));
    rc |= expect_byte("reliable-first-bit-reference", 0U, ref[0], 0x08U);
    rc |= expect_byte("reliable-first-bit", 0U, out[0], 0x08U);
    decode_soft_symbols(symbols, second, 5U, 5U, out, sizeof(out));
    ref_decode_soft_symbols(symbols, second, 5U, 5U, ref, sizeof(ref));
    rc |= expect_byte("reliable-second-bit-reference", 0U, ref[0], 0x00U);
    rc |= expect_byte("reliable-second-bit", 0U, out[0], 0x00U);
    return rc;
}

/* Blocks of steps (1 to 96, odd and even) decoded one after another as the callers decode them, each from
   CNXDNConvolution_start() and followed by a chainback over the whole block. */
#define BLOCK_COUNT    80U
#define BLOCK_MAX_PAIR 96U

typedef struct {
    uint8_t symbols[BLOCK_MAX_PAIR * 2U];
    uint8_t weights[BLOCK_MAX_PAIR * 2U];
    uint8_t hard; /* decode this block with CNXDNConvolution_decode() */
    size_t pairs;
} conv_block;

static conv_block g_blocks[BLOCK_COUNT];

enum { BLOCKS_FULL_WEIGHT = 0, BLOCKS_RANDOM_WEIGHT = 1, BLOCKS_MIXED = 2 };

static void
make_blocks(uint32_t seed, int kind) {
    uint32_t rng = seed;
    for (size_t b = 0U; b < BLOCK_COUNT; b++) {
        conv_block* blk = &g_blocks[b];
        blk->pairs = 1U + (next_random(&rng) % BLOCK_MAX_PAIR);
        blk->hard = (uint8_t)(kind == BLOCKS_MIXED && (b % 2U) == 0U);
        for (size_t i = 0U; i < blk->pairs * 2U; i++) {
            const uint32_t r = next_random(&rng);
            blk->symbols[i] = (uint8_t)(r % 3U);
            blk->weights[i] = 255U;
            if (kind == BLOCKS_FULL_WEIGHT || blk->hard) {
                continue;
            }
            blk->weights[i] = (uint8_t)(r >> 8U);
            if (((r >> 16U) % 4U) == 0U) { /* punctured: no observation, no weight */
                blk->symbols[i] = 0U;
                blk->weights[i] = 0U;
            } else if (((r >> 18U) % 16U) == 0U) { /* out of the 0..2 range */
                blk->symbols[i] = (uint8_t)(3U + ((r >> 22U) % 253U));
            }
        }
    }
}

static void
library_decode_block(const conv_block* blk, int as_hard, uint8_t* out, size_t out_len) {
    DSD_MEMSET(out, 0, out_len);
    CNXDNConvolution_start();
    for (size_t i = 0U; i < blk->pairs; i++) {
        const uint8_t s0 = blk->symbols[i * 2U];
        const uint8_t s1 = blk->symbols[(i * 2U) + 1U];
        if (as_hard) {
            CNXDNConvolution_decode(s0, s1);
        } else {
            CNXDNConvolution_decode_soft(s0, s1, blk->weights[i * 2U], blk->weights[(i * 2U) + 1U]);
        }
    }
    CNXDNConvolution_chainback(out, (unsigned int)blk->pairs);
}

/* A hard step charges what a soft step at full weight charges: the reference's weight 255. A hard decode is the same
   at any one weight for every step, so weight 1 gives the decisions of a hard step that charges plain distances. */
static void
ref_decode_block(const conv_block* blk, int as_hard, uint8_t hard_weight, uint8_t* out, size_t out_len) {
    DSD_MEMSET(out, 0, out_len);
    ref_begin();
    for (size_t i = 0U; i < blk->pairs; i++) {
        const uint8_t w0 = as_hard ? hard_weight : blk->weights[i * 2U];
        const uint8_t w1 = as_hard ? hard_weight : blk->weights[(i * 2U) + 1U];
        ref_step(blk->symbols[i * 2U], blk->symbols[(i * 2U) + 1U], w0, w1);
    }
    ref_traceback(out, (unsigned int)blk->pairs);
}

static int
expect_block(const char* tag, size_t block, const uint8_t* got, const uint8_t* want, size_t pairs) {
    if (memcmp(got, want, (pairs + 7U) / 8U) != 0) {
        DSD_FPRINTF(stderr, "%s: block %zu (%zu steps) decodes differently\n", tag, block, pairs);
        return 1;
    }
    return 0;
}

/* Equal full weights: every decision of the soft decoder is the hard decoder's, over a few thousand random steps. */
static int
test_full_equal_weights_decide_as_hard(void) {
    static uint8_t hard_out[BLOCK_COUNT][BLOCK_MAX_PAIR / 8U];
    uint8_t out[BLOCK_MAX_PAIR / 8U];
    uint8_t ref[BLOCK_MAX_PAIR / 8U];
    size_t steps = 0U;
    int rc = 0;
    make_blocks(0x2545F491U, BLOCKS_FULL_WEIGHT);
    for (size_t b = 0U; b < BLOCK_COUNT; b++) {
        library_decode_block(&g_blocks[b], 1, hard_out[b], sizeof(hard_out[b]));
    }
    for (size_t b = 0U; b < BLOCK_COUNT; b++) {
        library_decode_block(&g_blocks[b], 0, out, sizeof(out));
        ref_decode_block(&g_blocks[b], 1, 1U, ref, sizeof(ref));
        rc |= expect_block("full-weight-reference-is-hard", b, ref, hard_out[b], g_blocks[b].pairs);
        rc |= expect_block("full-weight-soft-is-hard", b, out, hard_out[b], g_blocks[b].pairs);
        steps += g_blocks[b].pairs;
    }
    rc |= expect_byte("full-weight-enough-steps", 0U, (uint8_t)(steps >= 3000U), 1U);
    return rc;
}

/* Random weights, punctured positions and out-of-range observations: the soft decoder decides as the reference does. */
static int
test_random_weights_decide_as_reference(void) {
    uint8_t out[BLOCK_MAX_PAIR / 8U];
    uint8_t ref[BLOCK_MAX_PAIR / 8U];
    int rc = 0;
    make_blocks(0x9E3779B9U, BLOCKS_RANDOM_WEIGHT);
    for (size_t b = 0U; b < BLOCK_COUNT; b++) {
        library_decode_block(&g_blocks[b], 0, out, sizeof(out));
        ref_decode_block(&g_blocks[b], 0, 255U, ref, sizeof(ref));
        rc |= expect_block("random-weight-soft", b, out, ref, g_blocks[b].pairs);
    }
    return rc;
}

/* Hard (M17) and soft (NXDN) blocks in turn on the one decoder: each decides as the reference does from the start
   state (hard = weight 255), whatever came before it. */
static int
test_mixed_hard_soft_blocks_decide_as_reference(void) {
    uint8_t out[BLOCK_MAX_PAIR / 8U];
    uint8_t ref[BLOCK_MAX_PAIR / 8U];
    int rc = 0;
    make_blocks(0x6C078965U, BLOCKS_MIXED);
    for (size_t b = 0U; b < BLOCK_COUNT; b++) {
        library_decode_block(&g_blocks[b], g_blocks[b].hard, out, sizeof(out));
        ref_decode_block(&g_blocks[b], g_blocks[b].hard, 255U, ref, sizeof(ref));
        rc |= expect_block(g_blocks[b].hard ? "mixed-hard" : "mixed-soft", b, out, ref, g_blocks[b].pairs);
    }
    return rc;
}

/* One cost scale: a hard step charges what a soft step at full weight (255, 255) charges, so both make the same
   decisions. For random observations (0..2), every prefix of a 64-step block decodes alike through both steps, the
   chainback over the whole prefix compared. */
#define SCALE_CASES 60U
#define SCALE_PAIRS 64U

static int
test_hard_step_is_the_full_weight_soft_step(void) {
    uint8_t full[SCALE_PAIRS * 2U];
    uint8_t symbols[SCALE_PAIRS * 2U];
    uint8_t hard[SCALE_PAIRS / 8U];
    uint8_t soft[SCALE_PAIRS / 8U];
    uint32_t rng = 0x27D4EB2FU;
    DSD_MEMSET(full, 255, sizeof(full));
    for (size_t c = 0U; c < SCALE_CASES; c++) {
        for (size_t i = 0U; i < sizeof(symbols); i++) {
            symbols[i] = (uint8_t)(next_random(&rng) % 3U);
        }
        for (size_t pairs = 1U; pairs <= SCALE_PAIRS; pairs++) {
            decode_hard_symbols(symbols, pairs, (unsigned int)pairs, hard, sizeof(hard));
            decode_soft_symbols(symbols, full, pairs, (unsigned int)pairs, soft, sizeof(soft));
            if (memcmp(hard, soft, sizeof(hard)) != 0) {
                DSD_FPRINTF(stderr, "hard-is-full-weight-soft: case %zu, %zu steps: hard and soft steps differ\n", c,
                            pairs);
                return 1;
            }
        }
    }
    return 0;
}

/* One cost scale within one decode: a hard step's costs are a soft step's at weight 255, so the two can be mixed.
   Soft (0, 0) at weights (5, 5), three zero-weight soft steps, then hard (2, 2): its one-bit chainback is the
   reference's with the hard step at weight 255 (1). Were a hard step charged at weight 1 (plain distances), the soft
   step's costs would decide it and the bit would be 0. */
static int
test_hard_and_soft_steps_share_one_scale(void) {
    static const uint8_t symbols[10] = {0, 0, 0, 0, 0, 0, 0, 0, 2, 2};
    static const uint8_t weights[10] = {5, 5, 0, 0, 0, 0, 0, 0, 255, 255};
    uint8_t out = 0U;
    uint8_t ref = 0U;
    CNXDNConvolution_start();
    for (size_t i = 0U; i < 4U; i++) {
        CNXDNConvolution_decode_soft(symbols[i * 2U], symbols[(i * 2U) + 1U], weights[i * 2U], weights[(i * 2U) + 1U]);
    }
    CNXDNConvolution_decode(symbols[8], symbols[9]);
    CNXDNConvolution_chainback(&out, 1U);
    ref_decode_soft_symbols(symbols, weights, 5U, 1U, &ref, sizeof(ref));
    int rc = expect_byte("mixed-scale-reference", 0U, ref, 0x80U);
    rc |= expect_byte("mixed-scale", 0U, out, 0x80U);
    return rc;
}

/* The hard step reads an observation above 2 as 2: over random blocks with observations up to 255, every decode is
   the decode of the same block with each observation above 2 replaced by 2. */
static int
test_hard_step_reads_above_2_as_2(void) {
    static uint8_t raw[40][96];
    static uint8_t clamped[40][96];
    uint8_t out[12];
    uint8_t ref[12];
    uint32_t rng = 0x165667B1U;
    int rc = 0;
    for (size_t b = 0U; b < 40U; b++) {
        for (size_t i = 0U; i < 96U; i++) {
            const uint32_t r = next_random(&rng);
            raw[b][i] = (uint8_t)((r % 4U) == 0U ? 3U + ((r >> 8U) % 253U) : (r >> 8U) % 3U);
            clamped[b][i] = raw[b][i] > 2U ? 2U : raw[b][i];
        }
    }
    for (size_t b = 0U; b < 40U; b++) {
        decode_hard_symbols(raw[b], 48U, 48U, out, sizeof(out));
        decode_hard_symbols(clamped[b], 48U, 48U, ref, sizeof(ref));
        if (memcmp(out, ref, 6U) != 0) {
            DSD_FPRINTF(stderr, "hard-above-2: block %zu decodes unlike its observations read as 2\n", b);
            rc = 1;
        }
    }
    return rc;
}

/* Long runs of the callers' block sizes: M17's hard blocks the size of M17prepareStream()'s stream-frame decode (148
   steps, a 144-bit chainback) or of its BERT decode (201 steps, 197 bits), NXDN's soft blocks the size of a FACCH1
   half (96 steps, 92 bits) or of a FACCH2 (203 steps, 199 bits), and blocks of 2000 steps long enough that one
   decode's own path costs pass 16 bits. Each block decides as the reference does from the start state. A hard-only
   run is checked at weight 1 (plain distances), a mixed one at weight 255 for its hard blocks. */
#define LONG_MAX_PAIRS 2000U

typedef struct {
    size_t pairs;
    unsigned int bits;
} long_size;

static const long_size LONG_STREAM = {148U, 144U};
static const long_size LONG_BERT = {201U, 197U};
static const long_size LONG_FACCH1 = {96U, 92U};
static const long_size LONG_FACCH2 = {203U, 199U};
static const long_size LONG_WRAP = {LONG_MAX_PAIRS, LONG_MAX_PAIRS - 4U};

enum { LONG_HARD = 0, LONG_SOFT = 1, LONG_MIXED = 2 };

static void
make_long_block(uint32_t* rng, size_t pairs, int hard, uint8_t hard_weight, uint8_t* symbols, uint8_t* weights) {
    for (size_t i = 0U; i < pairs * 2U; i++) {
        const uint32_t r = next_random(rng);
        if (hard) { /* hard bits as M17 passes them: 0 or 2 */
            symbols[i] = (uint8_t)((r & 1U) * 2U);
            weights[i] = hard_weight;
        } else if (((r >> 16U) % 4U) == 0U) { /* punctured */
            symbols[i] = 0U;
            weights[i] = 0U;
        } else {
            symbols[i] = (uint8_t)(r % 3U);
            weights[i] = (uint8_t)(r >> 8U);
        }
    }
}

/* One block through the library and through the reference; 0 when they decode alike. */
static int
long_block_decides_as_reference(const uint8_t* symbols, const uint8_t* weights, long_size size, int hard) {
    uint8_t out[(LONG_MAX_PAIRS + 7U) / 8U];
    uint8_t ref[(LONG_MAX_PAIRS + 7U) / 8U];
    DSD_MEMSET(out, 0, sizeof(out));
    DSD_MEMSET(ref, 0, sizeof(ref));
    CNXDNConvolution_start();
    ref_begin();
    for (size_t i = 0U; i < size.pairs; i++) {
        const uint8_t s0 = symbols[i * 2U];
        const uint8_t s1 = symbols[(i * 2U) + 1U];
        if (hard) {
            CNXDNConvolution_decode(s0, s1);
        } else {
            CNXDNConvolution_decode_soft(s0, s1, weights[i * 2U], weights[(i * 2U) + 1U]);
        }
        ref_step(s0, s1, weights[i * 2U], weights[(i * 2U) + 1U]);
    }
    CNXDNConvolution_chainback(out, size.bits);
    ref_traceback(ref, size.bits);
    return memcmp(out, ref, sizeof(out)) != 0;
}

/* @p need_wrap: some block's exact best path cost, on the library's scale, must pass 16 bits. */
static int
long_run_decides_as_reference(const char* tag, uint32_t seed, size_t blocks, int kind, long_size hard_size,
                              long_size soft_size, int need_wrap) {
    static uint8_t symbols[LONG_MAX_PAIRS * 2U];
    static uint8_t weights[LONG_MAX_PAIRS * 2U];
    uint32_t rng = seed;
    uint64_t most = 0U;
    for (size_t b = 0U; b < blocks; b++) {
        const int hard = kind == LONG_HARD || (kind == LONG_MIXED && (b % 2U) == 0U);
        const long_size size = hard ? hard_size : soft_size;
        make_long_block(&rng, size.pairs, hard, kind == LONG_HARD ? 1U : 255U, symbols, weights);
        if (long_block_decides_as_reference(symbols, weights, size, hard) != 0) {
            DSD_FPRINTF(stderr, "%s: block %zu decodes differently (exact best path cost %llu)\n", tag, b,
                        (unsigned long long)ref_min_cost());
            return 1;
        }
        const uint64_t scaled = ref_min_cost() * (kind == LONG_HARD ? 255U : 1U);
        most = scaled > most ? scaled : most;
    }
    if (need_wrap && most <= UINT16_MAX) {
        DSD_FPRINTF(stderr, "%s: no block's path costs passed 16 bits\n", tag);
        return 1;
    }
    return 0;
}

static int
test_long_runs_decide_as_reference(void) {
    int rc = 0;
    rc |= long_run_decides_as_reference("long-hard", 7U, 300U, LONG_HARD, LONG_STREAM, LONG_STREAM, 0);
    rc |= long_run_decides_as_reference("long-hard-odd", 11U, 300U, LONG_HARD, LONG_BERT, LONG_BERT, 0);
    rc |= long_run_decides_as_reference("long-soft", 0x85EBCA6BU, 200U, LONG_SOFT, LONG_FACCH1, LONG_FACCH1, 0);
    rc |= long_run_decides_as_reference("long-soft-odd", 0x1B873593U, 200U, LONG_SOFT, LONG_FACCH2, LONG_FACCH2, 0);
    rc |= long_run_decides_as_reference("long-mixed", 0xC2B2AE35U, 300U, LONG_MIXED, LONG_STREAM, LONG_FACCH1, 0);
    rc |= long_run_decides_as_reference("long-mixed-odd", 0xCC9E2D51U, 300U, LONG_MIXED, LONG_BERT, LONG_FACCH2, 0);
    rc |= long_run_decides_as_reference("wrap-hard", 0x3C6EF372U, 12U, LONG_HARD, LONG_WRAP, LONG_WRAP, 1);
    rc |= long_run_decides_as_reference("wrap-soft", 0xA54FF53AU, 6U, LONG_SOFT, LONG_WRAP, LONG_WRAP, 1);
    rc |= long_run_decides_as_reference("wrap-mixed", 0x510E527FU, 8U, LONG_MIXED, LONG_WRAP, LONG_WRAP, 1);
    return rc;
}

/* No decode depends on the one before it. A block of noise (hard or soft, odd or even length) decodes the same first,
   after another block of either kind, and after two: nothing of an earlier decode carries into it. */
#define NOISE_MAX_PAIRS 203U /* LONG_FACCH2, the longest */

typedef struct {
    uint8_t symbols[NOISE_MAX_PAIRS * 2U];
    uint8_t weights[NOISE_MAX_PAIRS * 2U];
    long_size size;
    int hard;
} noise_block;

static void
noise_block_decode(const noise_block* blk, uint8_t* out) {
    DSD_MEMSET(out, 0, (NOISE_MAX_PAIRS + 7U) / 8U);
    CNXDNConvolution_start();
    for (size_t i = 0U; i < blk->size.pairs; i++) {
        if (blk->hard) {
            CNXDNConvolution_decode(blk->symbols[i * 2U], blk->symbols[(i * 2U) + 1U]);
        } else {
            CNXDNConvolution_decode_soft(blk->symbols[i * 2U], blk->symbols[(i * 2U) + 1U], blk->weights[i * 2U],
                                         blk->weights[(i * 2U) + 1U]);
        }
    }
    CNXDNConvolution_chainback(out, blk->size.bits);
}

static void
noise_block_make(noise_block* blk, uint32_t* rng) {
    const uint32_t r = next_random(rng);
    blk->hard = (r & 1U) != 0U;
    const int longer = (r & 2U) != 0U;
    if (blk->hard) {
        blk->size = longer ? LONG_BERT : LONG_STREAM;
    } else {
        blk->size = longer ? LONG_FACCH2 : LONG_FACCH1;
    }
    make_long_block(rng, blk->size.pairs, blk->hard, 255U, blk->symbols, blk->weights);
}

static int
test_decodes_do_not_depend_on_the_one_before(void) {
    static noise_block blk[3];
    uint8_t first[(NOISE_MAX_PAIRS + 7U) / 8U];
    uint8_t after[(NOISE_MAX_PAIRS + 7U) / 8U];
    uint8_t scratch[(NOISE_MAX_PAIRS + 7U) / 8U];
    uint32_t rng = 0x68E31DA4U;
    for (size_t trial = 0U; trial < 60U; trial++) {
        for (size_t k = 0U; k < 3U; k++) {
            noise_block_make(&blk[k], &rng);
        }
        noise_block_decode(&blk[0], first);
        noise_block_decode(&blk[1], scratch);
        noise_block_decode(&blk[0], after);
        int same = memcmp(first, after, sizeof(first)) == 0;
        noise_block_decode(&blk[2], scratch);
        noise_block_decode(&blk[1], scratch);
        noise_block_decode(&blk[0], after);
        same = same && memcmp(first, after, sizeof(first)) == 0;
        if (!same) {
            DSD_FPRINTF(stderr, "decode-after-another: trial %zu: an earlier decode changed the result\n", trial);
            return 1;
        }
    }
    return 0;
}

static int
test_chainback_zero_bits_preserves_output(void) {
    uint8_t out[2] = {0xA5U, 0x5AU};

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
    rc |= test_zero_weight_step_is_a_tie();
    rc |= test_one_reliable_bit_decides();
    rc |= test_full_equal_weights_decide_as_hard();
    rc |= test_random_weights_decide_as_reference();
    rc |= test_mixed_hard_soft_blocks_decide_as_reference();
    rc |= test_long_runs_decide_as_reference();
    rc |= test_decodes_do_not_depend_on_the_one_before();
    rc |= test_hard_step_is_the_full_weight_soft_step();
    rc |= test_hard_and_soft_steps_share_one_scale();
    rc |= test_hard_step_reads_above_2_as_2();
    rc |= test_chainback_zero_bits_preserves_output();

    if (rc == 0) {
        printf("NXDN_CONVOLUTION: OK\n");
    }
    return rc;
}
