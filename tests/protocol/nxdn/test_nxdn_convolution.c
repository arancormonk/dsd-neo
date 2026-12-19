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
 * predecessor, the last step in the last output bit (MSB first). It keeps one set of costs per protocol (REF_BANK_*):
 * a block continues from the final costs of the last block in its bank, whatever that block's step count.
 */
#define REF_MAX_STEPS 512U

typedef struct {
    uint64_t cost[16];
    uint8_t from_upper[REF_MAX_STEPS][16];
    size_t steps;
} ref_viterbi;

static ref_viterbi g_ref;

enum { REF_BANK_NXDN = 0, REF_BANK_M17 = 1 };

static uint64_t g_ref_bank_cost[2][16];
static int g_ref_bank;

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
    DSD_MEMSET(g_ref_bank_cost, 0, sizeof(g_ref_bank_cost));
    g_ref_bank = REF_BANK_NXDN;
}

static void
ref_begin_block_in(int bank) {
    if (bank != g_ref_bank) {
        DSD_MEMCPY(g_ref_bank_cost[g_ref_bank], g_ref.cost, sizeof(g_ref.cost));
        DSD_MEMCPY(g_ref.cost, g_ref_bank_cost[bank], sizeof(g_ref.cost));
        g_ref_bank = bank;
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
    /* At full confidence the soft decode is the hard one (test_hard_decode_vector(), same symbols). */
    static const uint8_t expected[] = {0x88U, 0xE0U};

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
    /* The (9, 9) pair reads as (2, 2): the hard decode of that pair in its place. */
    static const uint8_t in_range[sizeof(symbols)] = {
        2, 2, 2, 0, 0, 2, 2, 2, 0, 0, 2, 0, 0, 2, 2, 2, 0, 0, 0, 2, 2, 0, 0, 0,
    };
    static const uint8_t expected[] = {0x67U, 0x00U};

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
   predecessor whose oldest bit is 1, so a one-bit chainback after a single tied step gives 1. Zero weights make both
   branches of a soft step cost the same, as an erased hard pair (1, 1) does. */
static int
test_zero_weight_step_is_a_tie(void) {
    static const uint8_t symbols[] = {0, 0};
    static const uint8_t no_weight[] = {0, 0};
    static const uint8_t erased[] = {1, 1};
    uint8_t soft[1];
    uint8_t hard[1];
    decode_soft_symbols(symbols, no_weight, 1U, 1U, soft, sizeof(soft));
    decode_hard_symbols(erased, 1U, 1U, hard, sizeof(hard));
    int rc = expect_byte("tie-hard-erased", 0U, hard[0], 0x80U);
    rc |= expect_byte("tie-soft-zero-weight", 0U, soft[0], 0x80U);
    return rc;
}

/* Observation (2, 0) with only one bit reliable: the decision follows that bit. Branch 00 against 11 from state 0:
   with weights (255, 0) the reliable 2 says 11; with (0, 255) the reliable 0 says 00. */
static int
test_one_reliable_bit_decides(void) {
    static const uint8_t symbols[] = {2, 0};
    static const uint8_t first[] = {255, 0};
    static const uint8_t second[] = {0, 255};
    uint8_t out[1];
    int rc = 0;
    decode_soft_symbols(symbols, first, 1U, 1U, out, sizeof(out));
    rc |= expect_byte("reliable-first-bit", 0U, out[0], 0x80U);
    decode_soft_symbols(symbols, second, 1U, 1U, out, sizeof(out));
    rc |= expect_byte("reliable-second-bit", 0U, out[0], 0x00U);
    return rc;
}

/* Blocks of steps decoded one after another as the callers decode them: hard blocks as M17 decodes
   (CNXDNConvolution_start_m17()), soft ones as NXDN does (CNXDNConvolution_start()), each from the final path costs
   of the last block of its protocol, each followed by a chainback over the whole block. Block lengths are odd and
   even: an odd one leaves its final costs in the other of the decoder's two arrays. */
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
    if (as_hard) {
        CNXDNConvolution_start_m17();
    } else {
        CNXDNConvolution_start();
    }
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

/* A hard step charges what a soft step at full weight charges: the reference's weight 255. A hard-only decode is the
   same at any one weight for every step, so weight 1 gives the decisions of a hard step that charges plain distances
   (the step before the cost scales were made one). */
static void
ref_decode_block(const conv_block* blk, int as_hard, uint8_t hard_weight, uint8_t* out, size_t out_len) {
    DSD_MEMSET(out, 0, out_len);
    ref_begin_block_in(as_hard ? REF_BANK_M17 : REF_BANK_NXDN);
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
    CNXDNConvolution_init();
    for (size_t b = 0U; b < BLOCK_COUNT; b++) {
        library_decode_block(&g_blocks[b], 1, hard_out[b], sizeof(hard_out[b]));
    }
    CNXDNConvolution_init();
    ref_reset();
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

/* Random weights, punctured positions and out-of-range observations, over enough steps that the path costs pass 16
   bits: the soft decoder decides as the reference does. */
static int
test_random_weights_decide_as_reference(void) {
    uint8_t out[BLOCK_MAX_PAIR / 8U];
    uint8_t ref[BLOCK_MAX_PAIR / 8U];
    int rc = 0;
    make_blocks(0x9E3779B9U, BLOCKS_RANDOM_WEIGHT);
    CNXDNConvolution_init();
    ref_reset();
    for (size_t b = 0U; b < BLOCK_COUNT; b++) {
        library_decode_block(&g_blocks[b], 0, out, sizeof(out));
        ref_decode_block(&g_blocks[b], 0, 255U, ref, sizeof(ref));
        rc |= expect_block("random-weight-soft", b, out, ref, g_blocks[b].pairs);
    }
    return rc;
}

/* Hard (M17) and soft (NXDN) blocks in turn on the one decoder: each block starts from the final costs of the last
   block of its own protocol, and decides as the reference does (hard = weight 255). */
static int
test_mixed_hard_soft_blocks_decide_as_reference(void) {
    uint8_t out[BLOCK_MAX_PAIR / 8U];
    uint8_t ref[BLOCK_MAX_PAIR / 8U];
    int rc = 0;
    make_blocks(0x6C078965U, BLOCKS_MIXED);
    CNXDNConvolution_init();
    ref_reset();
    for (size_t b = 0U; b < BLOCK_COUNT; b++) {
        library_decode_block(&g_blocks[b], g_blocks[b].hard, out, sizeof(out));
        ref_decode_block(&g_blocks[b], g_blocks[b].hard, 255U, ref, sizeof(ref));
        rc |= expect_block(g_blocks[b].hard ? "mixed-hard" : "mixed-soft", b, out, ref, g_blocks[b].pairs);
    }
    return rc;
}

/* One cost scale: from any path costs a decode left, a hard step charges what a soft step at full weight (255, 255)
   charges, so both leave the same costs and the same decisions. Each case starts from the costs a random soft decode
   left, then runs the same observations (0..2) through both steps: two steps at a time, comparing the costs and the
   two-bit chainback after each pair, then one block with a chainback over the whole of it. */
#define SCALE_CASES 200U
#define SCALE_PAIRS 64U

static void
scale_case_start(uint32_t* rng, CNXDNConvolution_costs* start) {
    const size_t lead = (size_t)2U * (1U + (next_random(rng) % 20U));
    CNXDNConvolution_init();
    CNXDNConvolution_start();
    for (size_t i = 0U; i < lead; i++) {
        const uint32_t r = next_random(rng);
        CNXDNConvolution_decode_soft((uint8_t)(r % 3U), (uint8_t)((r >> 2U) % 3U), (uint8_t)(r >> 8U),
                                     (uint8_t)(r >> 16U));
    }
    CNXDNConvolution_save(start);
}

static void
scale_case_run(const CNXDNConvolution_costs* start, const uint8_t* symbols, int as_hard,
               CNXDNConvolution_costs* pair_costs, uint8_t* pair_bits, uint8_t* block_bits) {
    CNXDNConvolution_restore(start);
    for (size_t p = 0U; p < SCALE_PAIRS / 2U; p++) {
        CNXDNConvolution_start();
        for (size_t k = 0U; k < 2U; k++) {
            const size_t i = (p * 2U) + k;
            if (as_hard) {
                CNXDNConvolution_decode(symbols[i * 2U], symbols[(i * 2U) + 1U]);
            } else {
                CNXDNConvolution_decode_soft(symbols[i * 2U], symbols[(i * 2U) + 1U], 255U, 255U);
            }
        }
        uint8_t bits = 0U;
        CNXDNConvolution_chainback(&bits, 2U);
        pair_bits[p] = bits;
        CNXDNConvolution_save(&pair_costs[p]);
    }
    CNXDNConvolution_restore(start);
    CNXDNConvolution_start();
    for (size_t i = 0U; i < SCALE_PAIRS; i++) {
        if (as_hard) {
            CNXDNConvolution_decode(symbols[i * 2U], symbols[(i * 2U) + 1U]);
        } else {
            CNXDNConvolution_decode_soft(symbols[i * 2U], symbols[(i * 2U) + 1U], 255U, 255U);
        }
    }
    DSD_MEMSET(block_bits, 0, SCALE_PAIRS / 8U);
    CNXDNConvolution_chainback(block_bits, SCALE_PAIRS);
}

static int
test_hard_step_is_the_full_weight_soft_step(void) {
    static CNXDNConvolution_costs hard_costs[SCALE_PAIRS / 2U];
    static CNXDNConvolution_costs soft_costs[SCALE_PAIRS / 2U];
    uint8_t symbols[SCALE_PAIRS * 2U];
    uint8_t hard_pairs[SCALE_PAIRS / 2U];
    uint8_t soft_pairs[SCALE_PAIRS / 2U];
    uint8_t hard_block[SCALE_PAIRS / 8U];
    uint8_t soft_block[SCALE_PAIRS / 8U];
    uint32_t rng = 0x27D4EB2FU;
    for (size_t c = 0U; c < SCALE_CASES; c++) {
        CNXDNConvolution_costs start;
        scale_case_start(&rng, &start);
        for (size_t i = 0U; i < sizeof(symbols); i++) {
            symbols[i] = (uint8_t)(next_random(&rng) % 3U);
        }
        scale_case_run(&start, symbols, 1, hard_costs, hard_pairs, hard_block);
        scale_case_run(&start, symbols, 0, soft_costs, soft_pairs, soft_block);
        if (memcmp(hard_costs, soft_costs, sizeof(hard_costs)) != 0
            || memcmp(hard_pairs, soft_pairs, sizeof(hard_pairs)) != 0
            || memcmp(hard_block, soft_block, sizeof(hard_block)) != 0) {
            DSD_FPRINTF(stderr, "hard-is-full-weight-soft: case %zu: hard and soft steps differ\n", c);
            return 1;
        }
    }
    return 0;
}

/* The hard step reads an observation above 2 as 2. A fresh decode of (3, 0), (1, 0) with a two-bit chainback gives
   0x40, the decode of (2, 0), (1, 0). Over random blocks with observations up to 255, every decode is the decode of
   the same block with each observation above 2 replaced by 2. */
static int
test_hard_step_reads_above_2_as_2(void) {
    static const uint8_t above[] = {3, 0, 1, 0};
    static const uint8_t in_range[] = {2, 0, 1, 0};
    static uint8_t raw[40][96];
    static uint8_t clamped[40][96];
    uint8_t out[12];
    uint8_t ref[12];
    uint32_t rng = 0x165667B1U;
    decode_hard_symbols(above, 2U, 2U, out, 1U);
    decode_hard_symbols(in_range, 2U, 2U, ref, 1U);
    int rc = expect_byte("hard-above-2-in-range", 0U, ref[0], 0x40U);
    rc |= expect_byte("hard-above-2", 0U, out[0], 0x40U);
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

/* Long runs decoded as the callers decode: M17's hard blocks the size of M17prepareStream()'s stream-frame decode
   (148 steps, a 144-bit chainback) or of its BERT decode (201 steps, 197 bits), NXDN's soft blocks the size of a
   FACCH1 half (96 steps, 92 bits) or of a FACCH2 (203 steps, 199 bits). Each block starts from the final path costs
   of the last block of its protocol (start() only). Each run lasts until the exact path costs have passed 16 bits. A
   hard-only run is checked at weight 1 (plain distances), a mixed one at weight 255 for its hard blocks. */
#define LONG_MAX_PAIRS 203U

typedef struct {
    size_t pairs;
    unsigned int bits;
} long_size;

static const long_size LONG_STREAM = {148U, 144U};
static const long_size LONG_BERT = {201U, 197U};
static const long_size LONG_FACCH1 = {96U, 92U};
static const long_size LONG_FACCH2 = {203U, 199U};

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

static uint64_t
ref_min_cost(void) {
    uint64_t min = g_ref.cost[0];
    for (unsigned state = 1U; state < 16U; state++) {
        min = g_ref.cost[state] < min ? g_ref.cost[state] : min;
    }
    return min;
}

/* One block through the library (in the protocol's bank) and through the reference; 0 when they decode alike. */
static int
long_block_decides_as_reference(const uint8_t* symbols, const uint8_t* weights, long_size size, int hard) {
    uint8_t out[(LONG_MAX_PAIRS + 7U) / 8U];
    uint8_t ref[(LONG_MAX_PAIRS + 7U) / 8U];
    DSD_MEMSET(out, 0, sizeof(out));
    DSD_MEMSET(ref, 0, sizeof(ref));
    if (hard) {
        CNXDNConvolution_start_m17();
    } else {
        CNXDNConvolution_start();
    }
    ref_begin_block_in(hard ? REF_BANK_M17 : REF_BANK_NXDN);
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

static int
long_run_decides_as_reference(const char* tag, uint32_t seed, size_t blocks, int kind, long_size hard_size,
                              long_size soft_size) {
    uint8_t symbols[LONG_MAX_PAIRS * 2U];
    uint8_t weights[LONG_MAX_PAIRS * 2U];
    uint32_t rng = seed;
    CNXDNConvolution_init();
    ref_reset();
    for (size_t b = 0U; b < blocks; b++) {
        const int hard = kind == LONG_HARD || (kind == LONG_MIXED && (b % 2U) == 0U);
        const long_size size = hard ? hard_size : soft_size;
        make_long_block(&rng, size.pairs, hard, kind == LONG_HARD ? 1U : 255U, symbols, weights);
        if (long_block_decides_as_reference(symbols, weights, size, hard) != 0) {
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

/* At plain distances the path costs pass 16 bits after about 850 stream-frame-sized hard blocks of noise. */
static int
test_long_runs_decide_as_reference(void) {
    int rc = 0;
    rc |= long_run_decides_as_reference("long-hard", 7U, 1100U, LONG_HARD, LONG_STREAM, LONG_STREAM);
    rc |= long_run_decides_as_reference("long-hard-odd", 11U, 800U, LONG_HARD, LONG_BERT, LONG_BERT);
    rc |= long_run_decides_as_reference("long-soft", 0x85EBCA6BU, 200U, LONG_SOFT, LONG_FACCH1, LONG_FACCH1);
    rc |= long_run_decides_as_reference("long-soft-odd", 0x1B873593U, 200U, LONG_SOFT, LONG_FACCH2, LONG_FACCH2);
    rc |= long_run_decides_as_reference("long-mixed", 0xC2B2AE35U, 400U, LONG_MIXED, LONG_STREAM, LONG_FACCH1);
    rc |= long_run_decides_as_reference("long-mixed-odd", 0xCC9E2D51U, 400U, LONG_MIXED, LONG_BERT, LONG_FACCH2);
    return rc;
}

/* NXDN and M17 decodes keep separate path costs. An NXDN soft decode between two M17 hard decodes changes nothing in
   the second, neither its decisions nor the costs it leaves (read through the decisions of a third), and an M17 hard
   decode between two NXDN soft decodes changes nothing in the second, neither its decisions nor its saved costs. The
   blocks are noise, so costs that carried into a decode would change its result. */
typedef struct {
    uint8_t symbols[LONG_MAX_PAIRS * 2U];
    uint8_t weights[LONG_MAX_PAIRS * 2U];
    long_size size;
    int hard;
} bank_block;

static void
bank_block_decode(const bank_block* blk, uint8_t* out) {
    DSD_MEMSET(out, 0, (LONG_MAX_PAIRS + 7U) / 8U);
    if (blk->hard) {
        CNXDNConvolution_start_m17();
    } else {
        CNXDNConvolution_start();
    }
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
bank_block_make(bank_block* blk, uint32_t* rng, int hard) {
    blk->hard = hard;
    const int longer = (next_random(rng) & 1U) != 0U;
    if (hard) {
        blk->size = longer ? LONG_BERT : LONG_STREAM;
    } else {
        blk->size = longer ? LONG_FACCH2 : LONG_FACCH1;
    }
    make_long_block(rng, blk->size.pairs, hard, 255U, blk->symbols, blk->weights);
}

static int
test_protocols_keep_their_own_costs(void) {
    static bank_block m17[3];
    static bank_block nxdn[2];
    uint8_t alone[3][(LONG_MAX_PAIRS + 7U) / 8U];
    uint8_t between[3][(LONG_MAX_PAIRS + 7U) / 8U];
    uint32_t rng = 0x68E31DA4U;
    int nxdn_between = 0;
    int m17_between = 0;
    for (size_t trial = 0U; trial < 60U; trial++) {
        for (size_t k = 0U; k < 3U; k++) {
            bank_block_make(&m17[k], &rng, 1);
        }
        bank_block_make(&nxdn[0], &rng, 0);
        bank_block_make(&nxdn[1], &rng, 0);

        CNXDNConvolution_init();
        bank_block_decode(&m17[0], alone[0]);
        bank_block_decode(&m17[1], alone[1]);
        bank_block_decode(&m17[2], alone[2]);
        CNXDNConvolution_init();
        bank_block_decode(&m17[0], between[0]);
        bank_block_decode(&nxdn[0], between[2]);
        bank_block_decode(&m17[1], between[1]);
        bank_block_decode(&m17[2], between[2]);
        if (nxdn_between == 0
            && (memcmp(alone[1], between[1], sizeof(alone[1])) != 0
                || memcmp(alone[2], between[2], sizeof(alone[2])) != 0)) {
            DSD_FPRINTF(stderr, "nxdn-between-m17: trial %zu: the NXDN decode changed the result of the M17 decodes\n",
                        trial);
            nxdn_between = 1;
        }

        CNXDNConvolution_costs costs_alone;
        CNXDNConvolution_costs costs_between;
        CNXDNConvolution_init();
        bank_block_decode(&nxdn[0], alone[0]);
        bank_block_decode(&nxdn[1], alone[1]);
        CNXDNConvolution_save(&costs_alone);
        CNXDNConvolution_init();
        bank_block_decode(&nxdn[0], between[0]);
        bank_block_decode(&m17[0], between[2]);
        bank_block_decode(&nxdn[1], between[1]);
        CNXDNConvolution_save(&costs_between);
        if (m17_between == 0
            && (memcmp(alone[1], between[1], sizeof(alone[1])) != 0
                || memcmp(&costs_alone, &costs_between, sizeof(costs_alone)) != 0)) {
            DSD_FPRINTF(stderr, "m17-between-nxdn: trial %zu: the M17 decode changed the result of the NXDN decode\n",
                        trial);
            m17_between = 1;
        }
    }
    return nxdn_between | m17_between;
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
    rc |= test_zero_weight_step_is_a_tie();
    rc |= test_one_reliable_bit_decides();
    rc |= test_full_equal_weights_decide_as_hard();
    rc |= test_random_weights_decide_as_reference();
    rc |= test_mixed_hard_soft_blocks_decide_as_reference();
    rc |= test_long_runs_decide_as_reference();
    rc |= test_protocols_keep_their_own_costs();
    rc |= test_hard_step_is_the_full_weight_soft_step();
    rc |= test_hard_step_reads_above_2_as_2();
    rc |= test_chainback_zero_bits_preserves_output();

    if (rc == 0) {
        printf("NXDN_CONVOLUTION: OK\n");
    }
    return rc;
}
