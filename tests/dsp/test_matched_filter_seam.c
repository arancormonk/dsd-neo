// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * The symbol grid reads the unfiltered discriminator stream until a sync names a
 * protocol, and the matched-filtered one from the accept onward. Those are not
 * the same signal: a symmetric FIR of L taps reports the signal (L-1)/2 samples
 * in the past, so at the moment the filter switches on the decoder starts
 * re-reading content it has already consumed -- four symbols for NXDN48 at 20
 * samples per symbol, 4.5 for P25p1, and for P25p1 the leftover is exactly half
 * a symbol of phase as well (issue #444).
 *
 * These cases pin what the filter module promises the symbolizer: the delay it
 * reports is the delay its output really has, asking for it disturbs nothing,
 * and a filter primed with the history it missed and then fed its delay's worth
 * of samples reads, from then on, exactly what it would have read had it been
 * running all along. The symbolizer's use of that is SYMBOL_MATCHED_FILTER_SEAM.
 */

#include <assert.h>
#include <dsd-neo/dsp/sps_filters.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include "dsd-neo/core/safe_api.h"

#define MAX_TAPS DSD_SPS_FILTER_MAX_TAPS
#define SIGNAL   (2 * MAX_TAPS + 256)

static const char*
kind_name(dsd_sps_filter_kind kind) {
    switch (kind) {
        case DSD_SPS_FILTER_DMR: return "dmr";
        case DSD_SPS_FILTER_P25: return "p25";
        case DSD_SPS_FILTER_NXDN: return "nxdn";
        case DSD_SPS_FILTER_DPMR: return "dpmr";
        case DSD_SPS_FILTER_M17: return "m17";
        default: return "none";
    }
}

static const dsd_sps_filter_kind kKinds[] = {DSD_SPS_FILTER_DMR, DSD_SPS_FILTER_P25, DSD_SPS_FILTER_NXDN,
                                             DSD_SPS_FILTER_DPMR, DSD_SPS_FILTER_M17};
static const int kSps[] = {20, 10, 8, 5, 4, 3, 2};

/* A deterministic, non-repeating stimulus: every position is distinguishable,
   so a rewind or a skip of even one sample shows up as a mismatch. */
static float
stimulus(int n) {
    return sinf(0.13f * (float)n) * 8000.0f + cosf(0.021f * (float)n) * 3000.0f + 11.0f * (float)(n % 7);
}

/*
 * What @p kind produces at each position when it has been running since the
 * start of the stimulus: the reference every seam case is held to. Indexed by
 * position, so feeding sample n fills entry n - delay.
 */
static void
reference(dsd_sps_filter_kind kind, int sps, float* ref) {
    const int delay = dsd_sps_filter_group_delay(kind, sps);
    init_rrc_filter_memory();
    for (int n = 0; n < SIGNAL; n++) {
        const float y = dsd_sps_filter_apply(kind, stimulus(n), sps);
        if (n - delay >= 0) {
            ref[n - delay] = y;
        }
    }
    for (int p = SIGNAL - delay; p < SIGNAL; p++) {
        ref[p] = 0.0f;
    }
    init_rrc_filter_memory();
}

static int
close_enough(float got, float want) {
    return fabsf(got - want) <= 1e-3f * (fabsf(want) + 1.0f);
}

/*
 * The delay is only knowable because the impulse response is symmetric about
 * it and ends exactly one delay after it. A design that broke either would make
 * the seam correction a guess.
 */
static void
test_impulse_response_is_symmetric_about_the_delay(void) {
    static float y[MAX_TAPS + 16];
    for (unsigned k = 0; k < sizeof(kKinds) / sizeof(kKinds[0]); k++) {
        for (unsigned s = 0; s < sizeof(kSps) / sizeof(kSps[0]); s++) {
            const dsd_sps_filter_kind kind = kKinds[k];
            const int sps = kSps[s];
            const int delay = dsd_sps_filter_group_delay(kind, sps);
            DSD_FPRINTF(stderr, "%s sps=%d delay=%d\n", kind_name(kind), sps, delay);
            assert(delay > 0);
            assert(2 * delay + 1 <= MAX_TAPS);

            init_rrc_filter_memory();
            const int outputs = 2 * delay + 1 + 8;
            y[0] = dsd_sps_filter_apply(kind, 1.0f, sps);
            for (int n = 1; n < outputs; n++) {
                y[n] = dsd_sps_filter_apply(kind, 0.0f, sps);
            }
            for (int i = 0; i <= delay; i++) {
                const float a = y[delay - i];
                const float b = y[delay + i];
                const float scale = fabsf(a) > 1e-6f ? fabsf(a) : 1e-6f;
                /* Interpolation near a zero crossing can differ by about 1e-8
                   with fused ARM arithmetic; retain an absolute floor there. */
                assert(fabsf(a - b) <= 1e-5f * scale + 2e-8f);
            }
            /* Nothing past 2 * delay: the response is exactly 2 * delay + 1 long. */
            for (int n = 2 * delay + 1; n < outputs; n++) {
                assert(fabsf(y[n]) <= 1e-7f);
            }
        }
    }
}

/* An inactive filter has no geometry and must not claim any. */
static void
test_none_and_degenerate_rates_have_no_delay(void) {
    assert(dsd_sps_filter_group_delay(DSD_SPS_FILTER_NONE, 20) == 0);
    assert(dsd_sps_filter_group_delay(DSD_SPS_FILTER_NXDN, 1) == 0);
    assert(dsd_sps_filter_group_delay(DSD_SPS_FILTER_NXDN, 0) == 0);
    /* Priming is a no-op for a filter that is not running, and NONE passes
       samples through untouched. */
    dsd_sps_filter_prime(DSD_SPS_FILTER_NONE, 1.0f, 20);
    const float through = dsd_sps_filter_apply(DSD_SPS_FILTER_NONE, 7.5f, 20);
    assert(fabsf(through - 7.5f) <= 1e-6f);
}

/*
 * Asking about geometry is a query. The seam asks for the delay of the filter it
 * is switching to while the one it is leaving is still running, so the question
 * must not redesign anything, or the answer costs a window of history.
 */
static void
test_group_delay_query_does_not_disturb_a_running_filter(void) {
    static float ref[SIGNAL];
    const dsd_sps_filter_kind kind = DSD_SPS_FILTER_NXDN;
    const int sps = 20;
    reference(kind, sps, ref);
    const int delay = dsd_sps_filter_group_delay(kind, sps);
    const int n0 = MAX_TAPS + 64;

    for (int n = 0; n < n0; n++) {
        (void)dsd_sps_filter_apply(kind, stimulus(n), sps);
    }
    /* Another rate, as the seam asks for at a samples-per-symbol change. */
    assert(dsd_sps_filter_group_delay(kind, 10) > 0);
    assert(dsd_sps_filter_group_delay(kind, 8) > 0);
    for (int p = 0; p < 40; p++) {
        const float got = dsd_sps_filter_apply(kind, stimulus(n0 + p), sps);
        const float want = ref[n0 + p - delay];
        if (!close_enough(got, want)) {
            DSD_FPRINTF(stderr, "after a delay query: p=%d got %.6f want %.6f\n", p, (double)got, (double)want);
        }
        assert(close_enough(got, want));
    }
}

/*
 * Issue #1056: the taps a caller copies out (dsd_sps_filter_copy_taps()) are the ones the live filter runs, oldest
 * sample's tap first: its impulse response read back to front, every kind and rate. Copying is a query: a running
 * filter goes on as if nothing had asked. NONE, a degenerate rate and a buffer too small give nothing.
 */
static void
test_copied_taps_are_the_running_filter(void) {
    static float taps[MAX_TAPS];
    static float y[MAX_TAPS + 16];
    for (unsigned k = 0; k < sizeof(kKinds) / sizeof(kKinds[0]); k++) {
        for (unsigned s = 0; s < sizeof(kSps) / sizeof(kSps[0]); s++) {
            const dsd_sps_filter_kind kind = kKinds[k];
            const int sps = kSps[s];
            const int count = dsd_sps_filter_copy_taps(kind, sps, taps, MAX_TAPS);
            assert(count == (2 * dsd_sps_filter_group_delay(kind, sps)) + 1);
            init_rrc_filter_memory();
            y[0] = dsd_sps_filter_apply(kind, 1.0f, sps);
            for (int n = 1; n < count; n++) {
                y[n] = dsd_sps_filter_apply(kind, 0.0f, sps);
            }
            for (int n = 0; n < count; n++) {
                /* Output n of an impulse is the tap applied to the sample n back: tap count - 1 - n. */
                assert(fabsf(y[n] - taps[count - 1 - n]) <= 1e-6f);
            }
        }
    }
    static float ref[SIGNAL];
    const dsd_sps_filter_kind kind = DSD_SPS_FILTER_DMR;
    const int sps = 10;
    reference(kind, sps, ref);
    const int delay = dsd_sps_filter_group_delay(kind, sps);
    const int n0 = MAX_TAPS + 64;
    for (int n = 0; n < n0; n++) {
        (void)dsd_sps_filter_apply(kind, stimulus(n), sps);
    }
    assert(dsd_sps_filter_copy_taps(kind, 20, taps, MAX_TAPS) > 0);
    assert(dsd_sps_filter_copy_taps(DSD_SPS_FILTER_NXDN, 10, taps, MAX_TAPS) > 0);
    for (int p = 0; p < 40; p++) {
        assert(close_enough(dsd_sps_filter_apply(kind, stimulus(n0 + p), sps), ref[n0 + p - delay]));
    }
    init_rrc_filter_memory();
    assert(dsd_sps_filter_copy_taps(DSD_SPS_FILTER_NONE, 10, taps, MAX_TAPS) == 0);
    assert(dsd_sps_filter_copy_taps(DSD_SPS_FILTER_DMR, 1, taps, MAX_TAPS) == 0);
    assert(dsd_sps_filter_copy_taps(DSD_SPS_FILTER_DMR, 10, taps, 80) == 0);
    assert(dsd_sps_filter_copy_taps(DSD_SPS_FILTER_DMR, 10, NULL, MAX_TAPS) == 0);
}

/*
 * The property the seam fix has to have. After the switch-on the grid's next
 * read must return the filtered signal at the position it was about to read,
 * computed from a full window of real samples.
 */
static void
test_prime_and_catch_up_aligns_content(void) {
    static float ref[SIGNAL];
    for (unsigned k = 0; k < sizeof(kKinds) / sizeof(kKinds[0]); k++) {
        for (unsigned s = 0; s < sizeof(kSps) / sizeof(kSps[0]); s++) {
            const dsd_sps_filter_kind kind = kKinds[k];
            const int sps = kSps[s];
            reference(kind, sps, ref);
            const int delay = dsd_sps_filter_group_delay(kind, sps);
            const int taps = 2 * delay + 1;
            const int n0 = MAX_TAPS + 64; /* the position the grid was about to read */

            /* Whatever the previous transmission left in the history must not
               reach the output; start from something that is not the signal. */
            for (int n = 0; n < 96; n++) {
                (void)dsd_sps_filter_apply(kind, -20000.0f, sps);
            }
            /* The grid consumed everything before n0; hand the filter the tail
               that can still be in its window, oldest first. */
            for (int n = n0 - taps; n < n0; n++) {
                dsd_sps_filter_prime(kind, stimulus(n), sps);
            }
            /* Pay off the delay once: these outputs describe positions the grid
               has already read, so they are discarded. */
            for (int j = 0; j < delay; j++) {
                (void)dsd_sps_filter_apply(kind, stimulus(n0 + j), sps);
            }
            /* From here on, read p returns the filtered signal at n0 + p. */
            for (int p = 0; p < 40; p++) {
                const float got = dsd_sps_filter_apply(kind, stimulus(n0 + delay + p), sps);
                const float want = ref[n0 + p];
                if (!close_enough(got, want)) {
                    DSD_FPRINTF(stderr, "%s sps=%d p=%d: got %.6f want %.6f\n", kind_name(kind), sps, p, (double)got,
                                (double)want);
                }
                assert(close_enough(got, want));
            }
        }
    }
}

/*
 * Without the prime, the same switch-on reads a window half full of whatever
 * came before. This is the transient the fix removes; if it ever stops being
 * measurable the prime has become unnecessary and this test should say so.
 */
static void
test_unprimed_switch_on_is_measurably_wrong(void) {
    static float ref[SIGNAL];
    const dsd_sps_filter_kind kind = DSD_SPS_FILTER_NXDN;
    const int sps = 20;
    reference(kind, sps, ref);
    const int delay = dsd_sps_filter_group_delay(kind, sps);
    const int n0 = MAX_TAPS + 64;

    for (int n = 0; n < 96; n++) {
        (void)dsd_sps_filter_apply(kind, -20000.0f, sps);
    }
    for (int j = 0; j < delay; j++) {
        (void)dsd_sps_filter_apply(kind, stimulus(n0 + j), sps);
    }
    const float got = dsd_sps_filter_apply(kind, stimulus(n0 + delay), sps);
    const float want = ref[n0];
    DSD_FPRINTF(stderr, "unprimed first output: got %.1f want %.1f\n", (double)got, (double)want);
    assert(!close_enough(got, want));
}

/* Independent linear convolution catches a wrong history order, wrap, or stale
 * half of a mirrored ring, including a redesign after a longer filter. */
static void
test_convolution_across_wraps_and_rate_changes(void) {
    static const int rates[] = {160, 20, 2, 48, 5, 10, 3, 8};
    float impulse[MAX_TAPS], input[3 * MAX_TAPS];
    uint32_t random = 0x372f19u;
    for (unsigned k = 0; k < sizeof(kKinds) / sizeof(kKinds[0]); k++) {
        for (unsigned r = 0; r < sizeof(rates) / sizeof(rates[0]); r++) {
            const int sps = rates[r];
            const int taps = 2 * dsd_sps_filter_group_delay(kKinds[k], sps) + 1;
            init_rrc_filter_memory();
            for (int i = 0; i < taps; i++) {
                impulse[i] = dsd_sps_filter_apply(kKinds[k], i == 0 ? 1.0f : 0.0f, sps);
            }
            /* A different design with nonzero history must be cleared on the switch. */
            for (int i = 0; i < 2 * MAX_TAPS; i++) {
                dsd_sps_filter_prime(kKinds[k], 7.0f, sps == 160 ? 10 : 160);
            }
            for (int n = 0; n < 3 * MAX_TAPS; n++) {
                random = random * 1664525u + 1013904223u;
                input[n] = ((float)(random >> 16) - 32768.0f) / 32768.0f;
                if ((n % 7) == 0) {
                    dsd_sps_filter_prime(kKinds[k], input[n], sps);
                    continue;
                }
                const float got = dsd_sps_filter_apply(kKinds[k], input[n], sps);
                double want = 0.0;
                for (int i = 0; i < taps && i <= n; i++) {
                    want += (double)impulse[i] * (double)input[n - i];
                }
                assert(fabs((double)got - want) < 2e-6);
            }
            init_rrc_filter_memory();
            for (int i = 0; i < taps + 1; i++) {
                assert(fabsf(dsd_sps_filter_apply(kKinds[k], 0.0f, sps)) < 1e-12f);
            }
        }
    }
}

int
main(void) {
    test_impulse_response_is_symmetric_about_the_delay();
    test_none_and_degenerate_rates_have_no_delay();
    test_group_delay_query_does_not_disturb_a_running_filter();
    test_copied_taps_are_the_running_filter();
    test_prime_and_catch_up_aligns_content();
    test_unprimed_switch_on_is_measurably_wrong();
    test_convolution_across_wraps_and_rate_changes();
    DSD_FPRINTF(stderr, "matched filter seam: OK\n");
    return 0;
}
