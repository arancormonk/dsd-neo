// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2025 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* Unit test: complex IQ DC block (reduces DC bias on I and Q). */

#include <cmath>
#include <dsd-neo/dsp/demod_pipeline.h>
#include <dsd-neo/dsp/demod_state.h>
#include <dsd-neo/runtime/mem.h>
#include <stdio.h>
#include "dsd-neo/core/safe_api.h"

static double
mean_of(const float* x, int n, int step) {
    double acc = 0.0;
    double cnt = 0.0;
    for (int i = 0; i + (step - 1) < n; i += step) {
        acc += x[i];
        cnt += 1.0;
    }
    return (cnt > 0.0) ? acc / cnt : 0.0;
}

static void
fill(float* iq, float i, float q) {
    for (int k = 0; k < 256; k++) {
        iq[(size_t)(2 * k) + 0] = i;
        iq[(size_t)(2 * k) + 1] = q;
    }
}

/* Switched on while a stream runs (demod_state::iq_dc_start), at the slowest shift: the estimate starts from the mean of
   the first block the blocker filters, not from the stale one, and only from that block's: the next one's own level is
   DC it has yet to learn. A block the blocker does not filter leaves it alone, so the start waits for the one after it. */
static int
expect_start_from_the_first_block(void) {
    demod_state* s = static_cast<demod_state*>(dsd_neo_aligned_malloc(sizeof(demod_state)));
    if (!s) {
        return 1;
    }
    DSD_MEMSET(s, 0, sizeof(*s));
    static float in[512];
    s->lowpassed = in;
    s->mode_demod = &raw_demod;
    s->iq_dc_block_enable = 1;
    s->iq_dc_shift = 15;
    s->iq_dc_avg_r = 5.0f;
    s->iq_dc_avg_i = 5.0f;
    s->iq_dc_start = 1;

    static const struct {
        float i, q; /* the block's level */
        int off;    /* not filtered */
        double want_i, want_q;
        int start; /* still waiting after it */
    } k_blocks[] = {
        {0.90f, 0.90f, 1, 0.90, 0.90, 1},
        {0.10f, -0.05f, 0, 0.0, 0.0, 0},
        {0.30f, 0.15f, 0, 0.20, 0.20, 0},
    };

    int rc = 0;
    for (const auto& block : k_blocks) {
        fill(in, block.i, block.q);
        s->lp_len = 512;
        s->iq_dc_block_enable = block.off ? 0 : 1;
        full_demod(s);
        const double left_i = mean_of(s->result, s->result_len, 2);
        const double left_q = mean_of(s->result + 1, s->result_len - 1, 2);
        const bool levels_match = std::fabs(left_i - block.want_i) < 0.002 && std::fabs(left_q - block.want_q) < 0.002;
        if (s->result_len != 512 || !levels_match || s->iq_dc_start != block.start) {
            DSD_FPRINTF(stderr, "IQ DC start, block of %.2f: %d samples, waiting %d, left I=%.4f Q=%.4f\n",
                        (double)block.i, s->result_len, s->iq_dc_start, left_i, left_q);
            rc = 1;
        }
    }
    dsd_neo_aligned_free(s);
    return rc;
}

int
main(void) {
    if (expect_start_from_the_first_block() != 0) {
        return 1;
    }
    demod_state* s = static_cast<demod_state*>(dsd_neo_aligned_malloc(sizeof(demod_state)));
    if (!s) {
        return 1;
    }
    DSD_MEMSET(s, 0, sizeof(*s));

    const int pairs = 256;
    static float in[(size_t)pairs * 2];
    for (int k = 0; k < pairs; k++) {
        // Add DC offsets with small noise
        in[(size_t)(2 * k) + 0] = 0.10f + 0.001f * (float)(k % 7);
        in[(size_t)(2 * k) + 1] = -0.05f - 0.001f * (float)(k % 5);
    }
    s->lowpassed = in;
    s->lp_len = pairs * 2;
    s->mode_demod = &raw_demod; // copy lowpassed -> result
    s->iq_dc_block_enable = 1;
    s->iq_dc_shift = 11; // smoothing retained; pre-seed averages to converge in one block
    // Pre-seed running DC averages to the block mean to emulate warmed state
    double pre_I = mean_of(in, s->lp_len, 2);
    double pre_Q = mean_of(in + 1, s->lp_len - 1, 2);
    s->iq_dc_avg_r = (float)pre_I;
    s->iq_dc_avg_i = (float)pre_Q;
    s->iqbal_enable = 0;
    s->ted_enabled = 0;

    full_demod(s);

    double post_I = mean_of(s->result, s->result_len, 2);
    double post_Q = mean_of(s->result + 1, s->result_len - 1, 2);

    if (!(pre_I > 0.09 && pre_Q < -0.04)) {
        DSD_FPRINTF(stderr, "IQ DC pre means unexpected: I=%.2f Q=%.2f\n", pre_I, pre_Q);
        dsd_neo_aligned_free(s);
        return 1;
    }
    if (!(post_I > -0.005 && post_I < 0.005 && post_Q > -0.005 && post_Q < 0.005)) {
        DSD_FPRINTF(stderr, "IQ DC block insufficient: post I=%.2f Q=%.2f\n", post_I, post_Q);
        dsd_neo_aligned_free(s);
        return 1;
    }

    dsd_neo_aligned_free(s);
    return 0;
}
