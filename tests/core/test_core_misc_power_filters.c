// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <assert.h>
#include <dsd-neo/core/audio_filters.h>
#include <dsd-neo/core/power.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/fec/trellis.h>
#include <dsd-neo/fec/viterbi.h>
#include <locale.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "locale_test_support.h"

static void
test_trellis_and_viterbi_helpers(void) {
    uint8_t decoded_bits[16];
    uint8_t encoded_bits[40];
    DSD_MEMSET(decoded_bits, 0xA5, sizeof(decoded_bits));
    DSD_MEMSET(encoded_bits, 0, sizeof(encoded_bits));

    trellis_decode(decoded_bits, encoded_bits, 8);
    for (size_t i = 0; i < 8U; i++) {
        assert(decoded_bits[i] == 0U);
    }

    assert(q_abs_diff(10U, 4U) == 6U);
    assert(q_abs_diff(4U, 10U) == 6U);

    uint16_t soft_zero[32];
    uint8_t out[8];
    DSD_MEMSET(soft_zero, 0, sizeof(soft_zero));
    DSD_MEMSET(out, 0xFF, sizeof(out));
    assert(viterbi_decode(out, soft_zero, 16U) == 0U);
    assert(out[0] == 0U);

    const uint8_t puncture[] = {1U, 0U, 1U, 1U};
    DSD_MEMSET(out, 0xFF, sizeof(out));
    assert(viterbi_decode_punctured(out, soft_zero, puncture, 12U, (uint16_t)(sizeof(puncture))) == 0U);
    assert(out[0] == 0U);

    viterbi_reset();
    viterbi_decode_bit(0U, 0U, 0U);
    DSD_MEMSET(out, 0xFF, sizeof(out));
    (void)viterbi_chainback(out, 1U, 1U);
    assert((out[0] & 0x80U) == 0U);
}

static void
test_power_helpers(void) {
    const short constant_samples[] = {1000, 1000, 1000, 1000};
    assert(raw_pwr(constant_samples, 4, 1) == 0.0);
    assert(raw_pwr(constant_samples, 0, 1) == 0.0);

    const short alternating_samples[] = {32767, -32768, 32767, -32768};
    double short_power = raw_pwr(alternating_samples, 4, 1);
    assert(short_power > 0.99 && short_power <= 1.0);

    assert(pwr_to_dB(0.0) == -120.0);
    assert(pwr_to_dB(2.0) == 0.0);
    assert(pwr_to_dB(1.0e-20) == -120.0);

    assert(dB_to_pwr(0.0) == 1.0);
    assert(dB_to_pwr(12.0) == 1.0);
    assert(dB_to_pwr(-250.0) >= 0.0);

    double p = dB_to_pwr(-30.0);
    assert(fabs(pwr_to_dB(p) + 30.0) < 0.001);
}

static void
test_squelch_contract_helpers(void) {
    /* A stored threshold gates nothing when it is <= 0: this is the same test every
     * consumer makes before comparing channel power against it. */
    assert(dsd_squelch_is_off(0.0));
    assert(dsd_squelch_is_off(-37.5));
    assert(!dsd_squelch_is_off(dB_to_pwr(-47.0)));
    assert(!dsd_squelch_is_off(1.0e-30));

    /* The one mapping from a user-facing `sql` setting to a stored threshold:
     * negative is dB, 0 is off, positive is linear mean power taken as given. */
    assert(dsd_squelch_level_from_sql(0.0) == 0.0);
    assert(fabs(dsd_squelch_level_from_sql(-47.0) - dB_to_pwr(-47.0)) < 1.0e-12);
    assert(fabs(pwr_to_dB(dsd_squelch_level_from_sql(-47.0)) + 47.0) < 0.001);
    assert(fabs(dsd_squelch_level_from_sql(-250.0) - dB_to_pwr(-250.0)) < 1.0e-12);
    assert(dsd_squelch_level_from_sql(-250.0) >= 0.0);
    assert(dsd_squelch_level_from_sql(0.25) == 0.25);

    /* Display: "off" when it gates nothing, so a reader can tell a disabled squelch
     * from one gating at an extremely low threshold. The unit is the caller's, so a
     * real threshold keeps each surface's existing spacing. */
    char out[32];
    assert(dsd_squelch_format(0.0, "dB", out, sizeof out) == 0);
    assert(strcmp(out, "off") == 0);
    assert(dsd_squelch_format(-1.0, " dB", out, sizeof out) == 0);
    assert(strcmp(out, "off") == 0);
    assert(dsd_squelch_format(dB_to_pwr(-47.0), "dB", out, sizeof out) == 0);
    assert(strcmp(out, "-47.0dB") == 0);
    assert(dsd_squelch_format(dB_to_pwr(-47.0), " dB", out, sizeof out) == 0);
    assert(strcmp(out, "-47.0 dB") == 0);
    assert(dsd_squelch_format(1.0, " dB", out, sizeof out) == 0);
    assert(strcmp(out, "0.0 dB") == 0);
    /* 0.995 is -0.02 dB, which rounds to zero: no negative zero (issue #669). */
    assert(dsd_squelch_format(0.995, " dB", out, sizeof out) == 0);
    assert(strcmp(out, "0.0 dB") == 0);

    /* A threshold so low that pwr_to_dB() floors it is still a threshold, and still
     * prints as a number: only "gates nothing" reads as off. */
    assert(dsd_squelch_format(1.0e-30, " dB", out, sizeof out) == 0);
    assert(strcmp(out, "-120.0 dB") == 0);

    assert(dsd_squelch_format(0.0, " dB", NULL, sizeof out) == -1);
    assert(dsd_squelch_format(0.0, " dB", out, 0U) == -1);

    char tiny[4];
    assert(dsd_squelch_format(dB_to_pwr(-47.0), " dB", tiny, sizeof tiny) == 0);
    assert(tiny[3] == '\0');
    assert(strcmp(tiny, "-47") == 0);
}

static void
test_audio_filter_helpers(void) {
    static dsd_state state;
    DSD_MEMSET(&state, 0, sizeof(state));

    init_audio_filters(&state, 0);
    short lpf_samples[] = {12000, 12000, 12000, 12000};
    lpf(&state, lpf_samples, 4);
    assert(lpf_samples[0] > 0);
    assert(lpf_samples[3] >= lpf_samples[0]);

    float lpf_float[] = {12000.0f, 12000.0f, 12000.0f, 12000.0f};
    lpf_f(&state, lpf_float, 4);
    assert(lpf_float[0] > 0.0f);
    assert(lpf_float[3] >= lpf_float[0]);

    short hpf_samples[] = {0, 12000, 12000, 12000};
    dsd_hpf(&state, hpf_samples, 4);
    assert(hpf_samples[1] > 0);

    float hpf_float[] = {0.0f, 12000.0f, 12000.0f, 12000.0f};
    hpf_f(&state, hpf_float, 4);
    assert(hpf_float[1] > 0.0f);

    /* pbf()/pbf_f() are pass-through shims since issue #518 (the monitor's voice band-pass is
       dsd_analog_audio_process_f()'s): they leave every sample as it was. */
    short pbf_samples[] = {0, 12000, 0, -12000};
    pbf(&state, pbf_samples, 4);
    assert(pbf_samples[0] == 0 && pbf_samples[1] == 12000 && pbf_samples[2] == 0 && pbf_samples[3] == -12000);

    float pbf_float[] = {0.0f, 12000.0f, 0.0f, -12000.0f};
    pbf_f(&state, pbf_float, 4);
    assert(fabsf(pbf_float[1] - 12000.0f) < 1e-6f && fabsf(pbf_float[3] + 12000.0f) < 1e-6f);

    /* hpf_dL()/hpf_dR() run the digital voice high-pass (issue #653) on slot 1's and slot 2's state and saturate
       to int16 where the filter's memory carries a sample past full scale. */
    init_audio_filters(&state, 48000);
    state.voice_hpf[0].s1 = 1.0e6;
    short left[] = {32767};
    hpf_dL(&state, left, 1);
    assert(left[0] == 32767);

    state.voice_hpf[1].s1 = -1.0e6;
    short right[] = {-32768};
    hpf_dR(&state, right, 1);
    assert(right[0] == -32768);
    /* Each slot keeps its own state: slot 1's history never reached slot 2's. */
    assert(state.voice_hpf[0].s1 > 1.0e5 && state.voice_hpf[1].s1 < -1.0e5);

    /* An input change starts both slots over. */
    init_audio_filters(&state, 48000);
    assert(fabs(state.voice_hpf[0].s1) < 1e-12 && fabs(state.voice_hpf[0].s2) < 1e-12);
    assert(fabs(state.voice_hpf[1].s1) < 1e-12 && fabs(state.voice_hpf[1].s2) < 1e-12);

    short empty[] = {1234};
    lpf(&state, empty, 0);
    dsd_hpf(&state, empty, 0);
    pbf(&state, empty, 0);
    assert(empty[0] == 1234);
}

/* Issue #1037 (gate r11): a configured threshold is written with the '.' the squelch parser reads, whatever LC_NUMERIC a
   host set (the startup notice said "-65,5dB" under a comma locale). */
static void
test_squelch_format_in_a_comma_locale(void) {
    if (dsd_test_use_comma_numeric_locale() == NULL) {
        printf("CORE_MISC_POWER_FILTERS: no comma-decimal locale installed; the locale check is skipped\n");
        return;
    }
    char out[32];
    const int rc = dsd_squelch_format(dB_to_pwr(-65.5), "dB", out, sizeof out);
    char zero[32];
    const int zrc = dsd_squelch_format(0.995, " dB", zero, sizeof zero);
    (void)setlocale(LC_NUMERIC, "C");
    if (rc != 0 || strcmp(out, "-65.5dB") != 0 || zrc != 0 || strcmp(zero, "0.0 dB") != 0) {
        DSD_FPRINTF(stderr, "squelch format under a comma locale: '%s', '%s'\n", out, zero);
        assert(0);
    }
}

int
main(void) {
    test_trellis_and_viterbi_helpers();
    test_power_helpers();
    test_squelch_contract_helpers();
    test_squelch_format_in_a_comma_locale();
    test_audio_filter_helpers();
    return 0;
}
