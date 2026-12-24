// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * Regression checks for NXDN deinterleave and depuncture primitives shared by
 * SACCH, FACCH, CAC, FACCH2, and FACCH3 soft-decision paths.
 */

#include <dsd-neo/core/access_code.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/enc_lockout.h>
#include <dsd-neo/core/events.h>
#include <dsd-neo/core/key_presence.h>
#include <dsd-neo/core/nxdn_channel_access.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/protocol/nxdn/nxdn.h>
#include <dsd-neo/protocol/nxdn/nxdn_const.h>
#include <dsd-neo/protocol/nxdn/nxdn_convolution.h>
#include <dsd-neo/protocol/nxdn/nxdn_deperm.h>
#include <dsd-neo/protocol/nxdn/nxdn_lfsr.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/signal_search_hooks.h>
#include <dsd-neo/runtime/trunk_scan_hooks.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "nxdn_confirm.h"
#include "nxdn_const_reinclude.h" // IWYU pragma: keep
#include "nxdn_internal.h"
#include "test_support.h"

static int
expect_u8_at(const char* tag, size_t index, uint8_t got, uint8_t want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "%s[%zu]: got 0x%02X want 0x%02X\n", tag, index, got, want);
        return 1;
    }
    return 0;
}

static int
expect_int(const char* tag, int got, int want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "%s: got %d want %d\n", tag, got, want);
        return 1;
    }
    return 0;
}

static int
expect_u16(const char* tag, uint16_t got, uint16_t want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "%s: got 0x%04X want 0x%04X\n", tag, (unsigned)got, (unsigned)want);
        return 1;
    }
    return 0;
}

static int
expect_str(const char* tag, const char* got, const char* want) {
    if (strcmp(got, want) != 0) {
        DSD_FPRINTF(stderr, "%s: got '%s' want '%s'\n", tag, got, want);
        return 1;
    }
    return 0;
}

/* The NXDN access code a call history row takes from the state now (issue #575): RAN `want_ran` when `want_valid`,
 * else none. */
static int
expect_nxdn_access_code(const char* tag, const dsd_state* state, int want_valid, uint16_t want_ran) {
    uint8_t kind = 0xA5U;
    uint16_t value = 0xBEEFU;
    const int valid = dsd_access_code_current(state, DSD_SYNC_NXDN_POS, 0U, 0U, &kind, &value);
    const uint8_t want_kind = want_valid ? (uint8_t)DSD_ACCESS_CODE_RAN : (uint8_t)DSD_ACCESS_CODE_NONE;
    const uint16_t want_value = want_valid ? want_ran : 0U;
    if (valid != want_valid || kind != want_kind || value != want_value) {
        DSD_FPRINTF(stderr, "%s: got valid=%d kind=%u value=%u want valid=%d kind=%u value=%u\n", tag, valid,
                    (unsigned)kind, (unsigned)value, want_valid, (unsigned)want_kind, (unsigned)want_value);
        return 1;
    }
    return 0;
}

static void
fill_input(uint8_t* input, uint8_t* reliab, size_t len) {
    for (size_t i = 0U; i < len; i++) {
        input[i] = (uint8_t)((i * 3U + 1U) & 0xFFU);
        reliab[i] = (uint8_t)(255U - ((i * 5U) & 0xFFU));
    }
}

static void
write_bits_msb(uint8_t* bits, size_t start, size_t nbits, uint32_t value) {
    for (size_t i = 0U; i < nbits; i++) {
        const size_t shift = nbits - 1U - i;
        bits[start + i] = (uint8_t)((value >> shift) & 1U);
    }
}

static unsigned long long
advance_nxdn_lfsr_seed(unsigned long long seed, int calls) {
    int lfsr = (int)(seed & 0x7FFFULL);
    for (int call = 0; call < calls; call++) {
        for (int i = 0; i < 49; i++) {
            const int bit = ((lfsr >> 1) ^ (lfsr >> 0)) & 1;
            lfsr = ((lfsr >> 1) | (bit << 14));
        }
    }
    return (unsigned long long)(lfsr & 0x7FFF);
}

static int
expect_matrix_deperm(const char* tag, const uint8_t* input, const uint8_t* reliab, const uint8_t* deperm,
                     const uint8_t* deperm_rel, size_t len, size_t columns) {
    int rc = 0;
    const size_t rows = len / columns;

    for (size_t i = 0U; i < len; i++) {
        const size_t out = (i % rows) * columns + (i / rows);
        rc |= expect_u8_at(tag, out, deperm[out], input[i]);
        rc |= expect_u8_at("deperm reliability", out, deperm_rel[out], reliab[i]);
    }
    return rc;
}

static int
test_depermute_matrices(void) {
    int rc = 0;

    {
        uint8_t input[60];
        uint8_t reliab[60];
        uint8_t deperm[60];
        uint8_t deperm_rel[60];
        fill_input(input, reliab, sizeof(input));
        DSD_MEMSET(deperm, 0xA5, sizeof(deperm));
        DSD_MEMSET(deperm_rel, 0x5A, sizeof(deperm_rel));

        nxdn_depermute_rel_u8(input, reliab, 60U, PERM_12_5, deperm, deperm_rel);
        rc |= expect_matrix_deperm("deperm-12x5", input, reliab, deperm, deperm_rel, sizeof(input), 12U);
    }

    {
        uint8_t input[144];
        uint8_t reliab[144];
        uint8_t deperm[144];
        uint8_t deperm_rel[144];
        fill_input(input, reliab, sizeof(input));
        DSD_MEMSET(deperm, 0xA5, sizeof(deperm));
        DSD_MEMSET(deperm_rel, 0x5A, sizeof(deperm_rel));

        nxdn_depermute_rel_u8(input, reliab, 144U, PERM_16_9, deperm, deperm_rel);
        rc |= expect_matrix_deperm("deperm-16x9", input, reliab, deperm, deperm_rel, sizeof(input), 16U);
    }

    {
        uint8_t input[300];
        uint8_t reliab[300];
        uint8_t deperm[300];
        uint8_t deperm_rel[300];
        fill_input(input, reliab, sizeof(input));
        DSD_MEMSET(deperm, 0xA5, sizeof(deperm));
        DSD_MEMSET(deperm_rel, 0x5A, sizeof(deperm_rel));

        nxdn_depermute_rel(input, reliab, 300U, PERM_12_25, deperm, deperm_rel);
        rc |= expect_matrix_deperm("deperm-12x25", input, reliab, deperm, deperm_rel, sizeof(input), 12U);
    }

    {
        uint8_t input[348];
        uint8_t reliab[348];
        uint8_t deperm[348];
        uint8_t deperm_rel[348];
        fill_input(input, reliab, sizeof(input));
        DSD_MEMSET(deperm, 0xA5, sizeof(deperm));
        DSD_MEMSET(deperm_rel, 0x5A, sizeof(deperm_rel));

        nxdn_depermute_rel(input, reliab, 348U, PERM_12_29, deperm, deperm_rel);
        rc |= expect_matrix_deperm("deperm-12x29", input, reliab, deperm, deperm_rel, sizeof(input), 12U);
    }

    return rc;
}

static int
expect_depuncture_12_5_group(const uint8_t* deperm, const uint8_t* deperm_rel, const uint8_t* depunc,
                             const uint8_t* depunc_rel, size_t in_base, size_t out_base) {
    static const uint8_t map[] = {0, 1, 2, 3, 4, 0xFFU, 5, 6, 7, 8, 9, 0xFFU};
    int rc = 0;

    for (size_t i = 0U; i < sizeof(map); i++) {
        if (map[i] == 0xFFU) {
            rc |= expect_u8_at("depunc-12-5-erasure-bit", out_base + i, depunc[out_base + i], 0U);
            rc |= expect_u8_at("depunc-12-5-erasure-rel", out_base + i, depunc_rel[out_base + i], 0U);
        } else {
            rc |= expect_u8_at("depunc-12-5-bit", out_base + i, depunc[out_base + i], deperm[in_base + map[i]]);
            rc |= expect_u8_at("depunc-12-5-rel", out_base + i, depunc_rel[out_base + i], deperm_rel[in_base + map[i]]);
        }
    }
    return rc;
}

static int
test_depuncture_12_5(void) {
    uint8_t deperm[60];
    uint8_t deperm_rel[60];
    uint8_t depunc[72];
    uint8_t depunc_rel[72];
    int rc = 0;

    fill_input(deperm, deperm_rel, sizeof(deperm));
    DSD_MEMSET(depunc, 0xA5, sizeof(depunc));
    DSD_MEMSET(depunc_rel, 0x5A, sizeof(depunc_rel));

    nxdn_depuncture_12_5_rel(deperm, deperm_rel, depunc, depunc_rel);
    for (size_t group = 0U; group < 6U; group++) {
        rc |= expect_depuncture_12_5_group(deperm, deperm_rel, depunc, depunc_rel, group * 10U, group * 12U);
    }
    return rc;
}

static int
test_depuncture_16_9(void) {
    uint8_t deperm[144];
    uint8_t deperm_rel[144];
    uint8_t depunc[192];
    uint8_t depunc_rel[192];
    int rc = 0;

    fill_input(deperm, deperm_rel, sizeof(deperm));
    DSD_MEMSET(depunc, 0xA5, sizeof(depunc));
    DSD_MEMSET(depunc_rel, 0x5A, sizeof(depunc_rel));

    nxdn_depuncture_16_9_rel(deperm, deperm_rel, depunc, depunc_rel);
    for (size_t i = 0U; i < 144U; i += 3U) {
        const size_t out = (i / 3U) * 4U;
        rc |= expect_u8_at("depunc-16-9-bit-a", out, depunc[out], deperm[i]);
        rc |= expect_u8_at("depunc-16-9-rel-a", out, depunc_rel[out], deperm_rel[i]);
        rc |= expect_u8_at("depunc-16-9-erasure-bit", out + 1U, depunc[out + 1U], 0U);
        rc |= expect_u8_at("depunc-16-9-erasure-rel", out + 1U, depunc_rel[out + 1U], 0U);
        rc |= expect_u8_at("depunc-16-9-bit-b", out + 2U, depunc[out + 2U], deperm[i + 1U]);
        rc |= expect_u8_at("depunc-16-9-rel-b", out + 2U, depunc_rel[out + 2U], deperm_rel[i + 1U]);
        rc |= expect_u8_at("depunc-16-9-bit-c", out + 3U, depunc[out + 3U], deperm[i + 2U]);
        rc |= expect_u8_at("depunc-16-9-rel-c", out + 3U, depunc_rel[out + 3U], deperm_rel[i + 2U]);
    }
    return rc;
}

static int
test_depuncture_12_group(void) {
    static const uint8_t map[] = {0, 1, 2, 0xFFU, 3, 4, 5, 6, 7, 8, 9, 0xFFU, 10, 11};
    uint8_t deperm[24];
    uint8_t deperm_rel[24];
    uint8_t depunc[28];
    uint8_t depunc_rel[28];
    int rc = 0;

    fill_input(deperm, deperm_rel, sizeof(deperm));
    DSD_MEMSET(depunc, 0xA5, sizeof(depunc));
    DSD_MEMSET(depunc_rel, 0x5A, sizeof(depunc_rel));

    nxdn_depuncture_12_group_rel(deperm, deperm_rel, 2U, depunc, depunc_rel);
    for (size_t group = 0U; group < 2U; group++) {
        for (size_t i = 0U; i < sizeof(map); i++) {
            const size_t out = (group * sizeof(map)) + i;
            if (map[i] == 0xFFU) {
                rc |= expect_u8_at("depunc-12-group-erasure-bit", out, depunc[out], 0U);
                rc |= expect_u8_at("depunc-12-group-erasure-rel", out, depunc_rel[out], 0U);
            } else {
                const size_t in = (group * 12U) + map[i];
                rc |= expect_u8_at("depunc-12-group-bit", out, depunc[out], deperm[in]);
                rc |= expect_u8_at("depunc-12-group-rel", out, depunc_rel[out], deperm_rel[in]);
            }
        }
    }
    return rc;
}

static int
test_crc_helpers(void) {
    static const uint8_t empty[1] = {0U};
    static const uint8_t zeros6[6] = {0U, 0U, 0U, 0U, 0U, 0U};
    static const uint8_t ones6[6] = {1U, 1U, 1U, 1U, 1U, 1U};
    static const uint8_t pattern8[8] = {1U, 0U, 1U, 1U, 0U, 0U, 1U, 0U};
    uint8_t pattern25[25];
    uint8_t pattern26[26];
    uint8_t pattern171[171];
    int rc = 0;

    for (size_t i = 0U; i < sizeof(pattern25); i++) {
        pattern25[i] = (uint8_t)((i * 5U + 1U) & 1U);
    }
    for (size_t i = 0U; i < sizeof(pattern26); i++) {
        pattern26[i] = (uint8_t)((i * 3U + 1U) & 1U);
    }
    for (size_t i = 0U; i < sizeof(pattern171); i++) {
        pattern171[i] = (uint8_t)((i * 7U + 3U) & 1U);
    }

    rc |= expect_u8_at("crc6 empty", 0U, crc6(empty, 0), 63U);
    rc |= expect_u8_at("crc6 zeros6", 0U, crc6(zeros6, (int)sizeof(zeros6)), 24U);
    rc |= expect_u8_at("crc6 ones6", 0U, crc6(ones6, (int)sizeof(ones6)), 0U);
    rc |= expect_u8_at("crc6 pattern26", 0U, crc6(pattern26, (int)sizeof(pattern26)), 46U);

    rc |= expect_u8_at("crc7 empty", 0U, crc7_scch(empty, 0), 127U);
    rc |= expect_u8_at("crc7 pattern25", 0U, crc7_scch(pattern25, (int)sizeof(pattern25)), 16U);

    rc |= expect_u16("crc16cac empty", crc16cac(empty, 0), 0x3C11U);
    rc |= expect_u16("crc16cac pattern8", crc16cac(pattern8, (int)sizeof(pattern8)), 0xF862U);
    rc |= expect_u16("crc16cac pattern171", crc16cac(pattern171, (int)sizeof(pattern171)), 0x2608U);
    return rc;
}

static int
test_bit_window_and_state_helpers(void) {
    uint8_t trellis[8];
    static dsd_state state;
    int rc = 0;

    rc |= expect_u8_at("dcr-sb0-call", 0U, (uint8_t)nxdn_dcr_is_sb0_message_type(0x01U), 1U);
    rc |= expect_u8_at("dcr-sb0-idle", 0U, (uint8_t)nxdn_dcr_is_sb0_message_type(0x02U), 0U);
    rc |= expect_u8_at("sacch-sf2-part", 0U, (uint8_t)nxdn_sacch_part_of_frame(2U), 1U);
    rc |= expect_u8_at("sacch-sf1-part", 0U, (uint8_t)nxdn_sacch_part_of_frame(1U), 2U);
    rc |= expect_u8_at("sacch-sf0-part", 0U, (uint8_t)nxdn_sacch_part_of_frame(0U), 3U);
    rc |= expect_u8_at("sacch-sf3-invalid", 0U, (uint8_t)nxdn_sacch_part_of_frame(3U), 0U);

    DSD_MEMSET(trellis, 0, sizeof(trellis));
    trellis[2] = 1U;
    trellis[4] = 1U;
    trellis[7] = 1U;
    rc |= expect_u8_at("ran-from-trellis", 0U, (uint8_t)nxdn_ran_from_trellis(trellis), 0x29U);

    DSD_MEMSET(&state, 0, sizeof(state));
    state.nxdn_payload_mi = 0x11U;
    state.R = 0x12345U;
    nxdn_reset_payload_seed_if_forced(&state);
    rc |= expect_u8_at("seed-not-forced", 0U, (uint8_t)state.nxdn_payload_mi, 0x11U);
    state.nxdn_cipher_type = 1;
    nxdn_reset_payload_seed_if_forced(&state);
    rc |= expect_u8_at("seed-forced-cipher-low", 0U, (uint8_t)state.nxdn_payload_mi, 0x45U);
    state.nxdn_payload_mi = 0x22U;
    state.nxdn_cipher_type = 0;
    state.M = 1;
    nxdn_reset_payload_seed_if_forced(&state);
    rc |= expect_u8_at("seed-forced-m-low", 0U, (uint8_t)state.nxdn_payload_mi, 0x45U);

    DSD_MEMSET(&state, 0, sizeof(state));
    state.nxdn_payload_mi = 0x33U;
    state.R = 0x2468U;
    state.M = 1;
    nxdn_prepare_sacch_payload_seed(&state, 0);
    rc |= expect_int("prepare-part0-forced-seed", (int)state.nxdn_payload_mi, 0x2468);

    state.nxdn_payload_mi = 0x44U;
    state.nxdn_cipher_type = 0;
    state.M = 1;
    nxdn_prepare_sacch_payload_seed(&state, 2);
    rc |= expect_int("prepare-noncipher-nonzero-part-preserves-seed", (int)state.nxdn_payload_mi, 0x44);

    DSD_MEMSET(&state, 0, sizeof(state));
    state.R = 0x2468U;
    state.nxdn_cipher_type = 1;
    nxdn_prepare_sacch_payload_seed(&state, 2);
    rc |= expect_int("prepare-cipher-part-advances-seed", (int)state.nxdn_payload_mi,
                     (int)advance_nxdn_lfsr_seed(0x2468U, 8));
    return rc;
}

static void
init_sacch2_state(dsd_state* state, Event_History_I histories[2]) {
    DSD_MEMSET(state, 0, sizeof(*state));
    DSD_MEMSET(histories, 0, sizeof(Event_History_I) * 2U);
    DSD_MEMSET(state->nxdn_sacch_frame_segment, 1, sizeof(state->nxdn_sacch_frame_segment));
    DSD_MEMSET(state->nxdn_sacch_frame_segcrc, 1, sizeof(state->nxdn_sacch_frame_segcrc));
    state->event_history_s = histories;
}

static void
make_sacch2_trellis(uint8_t trellis[32], uint8_t sf_fb, uint8_t sf_num, uint8_t sf_mes) {
    DSD_MEMSET(trellis, 0, 32U);
    trellis[0] = (uint8_t)(sf_fb & 1U);
    write_bits_msb(trellis, 1U, 2U, sf_num & 0x03U);
    write_bits_msb(trellis, 3U, 5U, sf_mes & 0x1FU);
}

static void
make_sacch_trellis(uint8_t trellis[32], uint8_t sf, uint8_t ran) {
    DSD_MEMSET(trellis, 0, 32U);
    write_bits_msb(trellis, 0U, 2U, sf & 0x03U);
    write_bits_msb(trellis, 2U, 6U, ran & 0x3FU);
    for (size_t i = 8U; i < 26U; i++) {
        trellis[i] = (uint8_t)((i + ran) & 1U);
    }
}

static void
make_csm_trellis(uint8_t trellis[96], const uint8_t digits[9]) {
    DSD_MEMSET(trellis, 0, 96U);
    for (size_t i = 0U; i < 9U; i++) {
        write_bits_msb(trellis, i * 4U, 4U, digits[i] & 0x0FU);
    }
}

static void
make_facch2_trellis(uint8_t trellis[208], uint8_t sf, uint8_t ran, uint8_t message_type) {
    DSD_MEMSET(trellis, 0, 208U);
    write_bits_msb(trellis, 0U, 2U, sf & 0x03U);
    write_bits_msb(trellis, 2U, 6U, ran & 0x3FU);
    write_bits_msb(trellis, 10U, 6U, message_type & 0x3FU);
}

static void
make_facch3_bits(uint8_t bits[160], uint8_t message_type) {
    DSD_MEMSET(bits, 0, 160U);
    write_bits_msb(bits, 2U, 6U, message_type & 0x3FU);
}

static int
expect_sacch_reset_to_ones(const dsd_state* state) {
    int rc = 0;
    for (size_t frame = 0U; frame < 4U; frame++) {
        rc |= expect_u8_at("sacch2-reset-crc", frame, state->nxdn_sacch_frame_segcrc[frame], 1U);
        for (size_t bit = 0U; bit < 18U; bit++) {
            rc |= expect_u8_at("sacch2-reset-segment", (frame * 18U) + bit, state->nxdn_sacch_frame_segment[frame][bit],
                               1U);
        }
    }
    return rc;
}

static int
test_sacch_state_update(void) {
    static const uint8_t m_data[5] = {0x11U, 0x22U, 0x33U, 0x44U, 0x55U};
    static dsd_opts opts;
    static dsd_state state;
    uint8_t trellis[32];
    int rc = 0;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(state.nxdn_sacch_frame_segment, 0xA5, sizeof(state.nxdn_sacch_frame_segment));
    DSD_MEMSET(state.nxdn_sacch_frame_segcrc, 0, sizeof(state.nxdn_sacch_frame_segcrc));
    state.nxdn_sacch_non_superframe = 0;
    state.nxdn_part_of_frame = 0;
    make_sacch_trellis(trellis, 2U, 0x15U);

    /* A 6-bit CRC is not on its own evidence that this is a transmission, so an
     * unconfirmed frame decodes without publishing a RAN (issue #398). */
    nxdn_handle_sacch(&opts, &state, trellis, m_data, 0x2AU, 0x2AU);
    rc |= expect_int("sacch-sf-unconfirmed-part", state.nxdn_part_of_frame, 1);
    rc |= expect_int("sacch-sf-unconfirmed-ran", (int)state.nxdn_ran, 0);
    rc |= expect_int("sacch-sf-unconfirmed-last-ran", (int)state.nxdn_last_ran, 0);

    /* A second consecutive SACCH confirms the transmission, and the RAN goes out.
     * nxdn_confirm_begin_frame() is the frame boundary nxdn_frame() supplies around each
     * call; without it several short CRCs would count as one frame's worth of evidence. */
    nxdn_confirm_begin_frame(&state);
    state.nxdn_part_of_frame = 0;
    nxdn_handle_sacch(&opts, &state, trellis, m_data, 0x2AU, 0x2AU);
    rc |= expect_int("sacch-sf-good-part", state.nxdn_part_of_frame, 1);
    rc |= expect_int("sacch-sf-good-ran", (int)state.nxdn_ran, 0x15);
    rc |= expect_int("sacch-sf-good-last-ran", (int)state.nxdn_last_ran, 0x15);
    rc |= expect_nxdn_access_code("sacch-sf-good-access-code", &state, 1, 0x15U);
    rc |= expect_u8_at("sacch-sf-good-segcrc", 1U, state.nxdn_sacch_frame_segcrc[1], 0U);
    for (size_t i = 0U; i < 18U; i++) {
        rc |= expect_u8_at("sacch-sf-good-segment-copy", i, state.nxdn_sacch_frame_segment[1][i], trellis[i + 8U]);
    }

    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(state.nxdn_sacch_frame_segment, 0, sizeof(state.nxdn_sacch_frame_segment));
    DSD_MEMSET(state.nxdn_sacch_frame_segcrc, 0, sizeof(state.nxdn_sacch_frame_segcrc));
    state.nxdn_sacch_non_superframe = 0;
    state.nxdn_part_of_frame = 0;
    make_sacch_trellis(trellis, 1U, 0x09U);

    nxdn_handle_sacch(&opts, &state, trellis, m_data, 0x10U, 0x10U);
    rc |= expect_int("sacch-sf-out-of-order-part", state.nxdn_part_of_frame, 2);
    rc |= expect_u8_at("sacch-sf-out-of-order-reset-prior-segcrc", 0U, state.nxdn_sacch_frame_segcrc[0], 1U);
    rc |= expect_u8_at("sacch-sf-out-of-order-current-segcrc", 2U, state.nxdn_sacch_frame_segcrc[2], 0U);
    for (size_t i = 0U; i < 18U; i++) {
        rc |= expect_u8_at("sacch-sf-out-of-order-current-copy", i, state.nxdn_sacch_frame_segment[2][i],
                           trellis[i + 8U]);
    }

    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(state.nxdn_sacch_frame_segment, 0, sizeof(state.nxdn_sacch_frame_segment));
    DSD_MEMSET(state.nxdn_sacch_frame_segcrc, 0, sizeof(state.nxdn_sacch_frame_segcrc));
    state.nxdn_sacch_non_superframe = 0;
    state.nxdn_part_of_frame = 1;
    make_sacch_trellis(trellis, 1U, 0x2AU);

    nxdn_handle_sacch(&opts, &state, trellis, m_data, 0x01U, 0x00U);
    rc |= expect_int("sacch-sf-bad-crc-part", state.nxdn_part_of_frame, 2);
    rc |= expect_u8_at("sacch-sf-bad-crc-segcrc", 2U, state.nxdn_sacch_frame_segcrc[2], 1U);
    rc |= expect_u8_at("sacch-sf-bad-crc-reset-other", 0U, state.nxdn_sacch_frame_segcrc[0], 1U);

    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(state.nxdn_sacch_frame_segment, 0, sizeof(state.nxdn_sacch_frame_segment));
    DSD_MEMSET(state.nxdn_sacch_frame_segcrc, 0, sizeof(state.nxdn_sacch_frame_segcrc));
    state.nxdn_sacch_non_superframe = 1;
    state.nxdn_part_of_frame = 3;
    state.M = 1;
    state.R = 0x2468U;
    state.nxdn_payload_mi = 0x11U;
    make_sacch_trellis(trellis, 3U, 0x3FU);

    /* A failed SACCH CRC must keep the frame out of the element decoder entirely: the caller is
     * the gate, since the decoder itself carries no CRC verdict (issue #411). The sentinel is
     * what the decoder would overwrite with the real message type had it run. */
    state.NxdnElementsContent.MessageType = 0x22U;

    nxdn_handle_sacch(&opts, &state, trellis, m_data, 0x01U, 0x00U);
    rc |= expect_int("sacch-nsf-bad-crc-part-reset", state.nxdn_part_of_frame, 0);
    rc |= expect_int("sacch-nsf-bad-crc-forced-seed", (int)state.nxdn_payload_mi, 0x2468);
    rc |= expect_u8_at("sacch-nsf-bad-crc-skips-elements", 0U, state.NxdnElementsContent.MessageType, 0x22U);
    rc |= expect_sacch_reset_to_ones(&state);

    /* The same frame with a passing CRC does reach the decoder. IDLE (0x10) sits at bits 2..7 of
     * the 24-bit NSF payload the handler copies from trellis[8..31]. */
    DSD_MEMSET(&state, 0, sizeof(state));
    state.nxdn_sacch_non_superframe = 1;
    make_sacch_trellis(trellis, 3U, 0x3FU);
    write_bits_msb(trellis, 10U, 6U, 0x10U);
    state.NxdnElementsContent.MessageType = 0x22U;

    nxdn_handle_sacch(&opts, &state, trellis, m_data, 0x2AU, 0x2AU);
    rc |= expect_u8_at("sacch-nsf-good-message-type", 0U, state.NxdnElementsContent.MessageType, 0x10U);

    /* The 26 elements a non-superframe SACCH carries hold no SRV_INFO (72 elements), and one passing 6-bit CRC has
     * not confirmed the transmission: the decoder keeps no location and no RAN from it. */
    DSD_MEMSET(&state, 0, sizeof(state));
    state.nxdn_sacch_non_superframe = 1;
    state.nxdn_last_ran = (unsigned int)-1;
    DSD_SNPRINTF(state.nxdn_location_category, sizeof(state.nxdn_location_category), "%s", " ");
    make_sacch_trellis(trellis, 3U, 0x3FU);
    write_bits_msb(trellis, 10U, 6U, 0x19U);
    write_bits_msb(trellis, 16U, 16U, 0x1234U);

    nxdn_handle_sacch(&opts, &state, trellis, m_data, 0x2AU, 0x2AU);
    rc |= expect_u8_at("sacch-nsf-srv-info-message-type", 0U, state.NxdnElementsContent.MessageType, 0x19U);
    rc |= expect_int("sacch-nsf-srv-info-no-ran", (int)state.nxdn_last_ran, -1);
    rc |= expect_int("sacch-nsf-srv-info-no-site", state.nxdn_location_site_code, 0);
    rc |= expect_int("sacch-nsf-srv-info-no-sys", (int)state.nxdn_location_sys_code, 0);
    rc |= expect_int("sacch-nsf-srv-info-no-category", state.nxdn_location_category[0] == ' ' ? 1 : 0, 1);
    return rc;
}

/* A heap-allocated decoder fixture (AGENTS.md: dsd_state and dsd_opts live on the heap). */
static int
alloc_fixture(dsd_opts** opts, dsd_state** state) {
    *opts = (dsd_opts*)calloc(1, sizeof(**opts));
    *state = (dsd_state*)calloc(1, sizeof(**state));
    if (*opts == NULL || *state == NULL) {
        free(*state);
        free(*opts);
        *opts = NULL;
        *state = NULL;
        return 1;
    }
    return 0;
}

static void
free_fixture(dsd_opts* opts, dsd_state* state) {
    if (state != NULL) {
        dsd_state_ext_free_all(state);
    }
    free(state);
    free(opts);
}

/* One confirmed DCR SB0 frame (sf_mes 0x01) on the fixture's @p opts and @p state. */
static void
dcr_sb0(const dsd_opts* opts, dsd_state* state) {
    static const uint8_t m_data[5] = {0xA1U, 0xB2U, 0xC3U, 0xD4U, 0xE5U};
    uint8_t trellis[32];
    make_sacch2_trellis(trellis, 1U, 0U, 0x01U);
    nxdn_confirm_begin_frame(state);
    state->symbolcnt += 192U; /* the next frame */
    nxdn_handle_sacch2(opts, state, trellis, m_data, 0x2AU, 0x2AU);
}

/* A DCR call ("JPN DCR", no numeric party) and a named NXDN call are two calls (issue #903), however they meet: DCR
 * after a named call whose release was missed, DCR within the 0.5 s reacquisition window after a named call ended by
 * sync loss, and a named VCALL after a DCR call. The SB0s of one DCR call continue it. */
static int
test_sacch2_dcr_and_named_calls_stay_apart(void) {
    static Event_History_I histories[2];
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (alloc_fixture(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    const dsd_call_observation named = {
        .protocol = DSD_SYNC_NXDN_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = 500U,
        .policy_target_id = 500U,
        .ota_source_id = 123U,
    };
    dsd_call_snapshot call;
    for (int sync_loss = 0; sync_loss <= 1; sync_loss++) {
        init_sacch2_state(state, histories);
        dsd_decode_clock_test_set_ns(1000000000000ULL);
        rc |= expect_int("dcr-named-opens", dsd_call_state_observe(state, &named, DSD_CALL_BOUNDARY_BEGIN), 1);
        (void)dsd_call_state_get(state, 0U, &call);
        const uint64_t named_epoch = call.epoch;
        if (sync_loss) {
            (void)dsd_call_state_end_ex(state, 0U, dsd_decode_now_mono_s(), DSD_CALL_END_SYNC_LOSS);
            dsd_decode_clock_test_set_ns(1000200000000ULL); /* 0.2 s later: inside the reacquisition window */
        }
        dcr_sb0(opts, state);
        dcr_sb0(opts, state);
        const char* tag = sync_loss ? "dcr-after-sync-loss" : "dcr-after-missed-release";
        char label[96];
        DSD_SNPRINTF(label, sizeof label, "%s-call", tag);
        rc |= expect_int(label, dsd_call_state_get(state, 0U, &call), 1);
        DSD_SNPRINTF(label, sizeof label, "%s-new-epoch", tag);
        rc |= expect_int(label, call.epoch != named_epoch && call.phase == DSD_CALL_PHASE_ACTIVE, 1);
        DSD_SNPRINTF(label, sizeof label, "%s-target", tag);
        rc |= expect_int(label, (int)call.ota_target_id, 0);
        DSD_SNPRINTF(label, sizeof label, "%s-source", tag);
        rc |= expect_int(label, (int)call.ota_source_id, 0);
        DSD_SNPRINTF(label, sizeof label, "%s-text", tag);
        rc |= expect_str(label, call.target_text, "JPN DCR");
        const uint64_t dcr_epoch = call.epoch;
        dcr_sb0(opts, state);
        (void)dsd_call_state_get(state, 0U, &call);
        DSD_SNPRINTF(label, sizeof label, "%s-continues", tag);
        rc |= expect_int(label, call.epoch == dcr_epoch, 1);

        /* A named call after the DCR call is another call too. */
        rc |= expect_int("named-after-dcr-observed",
                         dsd_call_state_observe(state, &named, DSD_CALL_BOUNDARY_CONTINUE) >= 0, 1);
        (void)dsd_call_state_get(state, 0U, &call);
        rc |= expect_int("named-after-dcr-new-epoch", call.epoch != dcr_epoch && call.ota_target_id == 500U, 1);
        rc |= expect_str("named-after-dcr-no-dcr-text", call.target_text, "");
        dsd_state_ext_free_all(state);
    }
    dsd_decode_clock_use_system();
    free_fixture(opts, state);
    return rc;
}

/* A DCR call and an NXDN call known only by its source (an IDAS INFO3's talker, a VCALL to the null destination) are two
 * calls too (issue #903), each way: DCR after such a call whose release was missed or that sync loss ended 0.2 s
 * before, and such a call after a DCR call, never carry the other's talker or "JPN DCR". A provisional voice call that
 * names no party at all still takes DCR's name in its own epoch. */
static int
test_sacch2_dcr_and_source_only_calls_stay_apart(void) {
    static Event_History_I histories[2];
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (alloc_fixture(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    static const dsd_call_kind k_kinds[] = {DSD_CALL_KIND_GROUP_VOICE, DSD_CALL_KIND_VOICE};
    dsd_call_snapshot call;
    char label[96];
    for (size_t k = 0U; k < sizeof(k_kinds) / sizeof(k_kinds[0]); k++) {
        const dsd_call_observation source_only = {
            .protocol = DSD_SYNC_NXDN_POS,
            .slot = 0U,
            .kind = k_kinds[k],
            .ota_source_id = 123U,
        };
        for (int sync_loss = 0; sync_loss <= 1; sync_loss++) {
            init_sacch2_state(state, histories);
            dsd_decode_clock_test_set_ns(1000000000000ULL);
            (void)dsd_call_state_observe(state, &source_only, DSD_CALL_BOUNDARY_BEGIN);
            (void)dsd_call_state_get(state, 0U, &call);
            const uint64_t named_epoch = call.epoch;
            if (sync_loss) {
                (void)dsd_call_state_end_ex(state, 0U, dsd_decode_now_mono_s(), DSD_CALL_END_SYNC_LOSS);
                dsd_decode_clock_test_set_ns(1000200000000ULL); /* 0.2 s later: inside the reacquisition window */
            }
            dcr_sb0(opts, state);
            dcr_sb0(opts, state);
            const char* tag = sync_loss ? "dcr-after-source-only-sync-loss" : "dcr-after-source-only-missed-release";
            DSD_SNPRINTF(label, sizeof label, "%s-%zu-call", tag, k);
            rc |= expect_int(label, dsd_call_state_get(state, 0U, &call), 1);
            DSD_SNPRINTF(label, sizeof label, "%s-%zu-new-epoch", tag, k);
            rc |= expect_int(label, call.epoch != named_epoch && call.phase == DSD_CALL_PHASE_ACTIVE, 1);
            DSD_SNPRINTF(label, sizeof label, "%s-%zu-source", tag, k);
            rc |= expect_int(label, (int)call.ota_source_id, 0);
            DSD_SNPRINTF(label, sizeof label, "%s-%zu-text", tag, k);
            rc |= expect_str(label, call.target_text, "JPN DCR");

            /* A source-only call after the DCR call is another call. */
            const uint64_t dcr_epoch = call.epoch;
            (void)dsd_call_state_observe(state, &source_only, DSD_CALL_BOUNDARY_CONTINUE);
            (void)dsd_call_state_get(state, 0U, &call);
            DSD_SNPRINTF(label, sizeof label, "%s-%zu-source-only-after-dcr-new-epoch", tag, k);
            rc |= expect_int(label, call.epoch != dcr_epoch && call.ota_source_id == 123U, 1);
            DSD_SNPRINTF(label, sizeof label, "%s-%zu-source-only-after-dcr-no-dcr-text", tag, k);
            rc |= expect_str(label, call.target_text, "");
            dsd_state_ext_free_all(state);
        }
    }

    /* A provisional voice call naming nobody takes DCR's name as its own. */
    init_sacch2_state(state, histories);
    dsd_decode_clock_test_set_ns(1000000000000ULL);
    const dsd_call_observation provisional = {
        .protocol = DSD_SYNC_NXDN_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_VOICE,
    };
    (void)dsd_call_state_observe(state, &provisional, DSD_CALL_BOUNDARY_BEGIN);
    rc |= expect_int("dcr-provisional-call", dsd_call_state_get(state, 0U, &call), 1);
    const uint64_t provisional_epoch = call.epoch;
    dcr_sb0(opts, state);
    dcr_sb0(opts, state);
    (void)dsd_call_state_get(state, 0U, &call);
    rc |= expect_int("dcr-provisional-same-epoch", call.epoch == provisional_epoch, 1);
    rc |= expect_str("dcr-provisional-text", call.target_text, "JPN DCR");
    dsd_state_ext_free_all(state);
    dsd_decode_clock_use_system();
    free_fixture(opts, state);
    return rc;
}

static int
test_sacch2_state_update(void) {
    static const uint8_t m_data[5] = {0xA1U, 0xB2U, 0xC3U, 0xD4U, 0xE5U};
    static Event_History_I histories[2];
    static dsd_opts opts;
    static dsd_state state;
    uint8_t trellis[32];
    int rc = 0;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    init_sacch2_state(&state, histories);
    state.M = 1;
    state.nxdn_payload_mi = 0x1234U;
    make_sacch2_trellis(trellis, 1U, 2U, 0x01U);
    write_bits_msb(trellis, 8U, 2U, 0x01U);
    write_bits_msb(trellis, 10U, 9U, 0x123U);

    /* First short-CRC frame: decoded, but no RAN and no call row yet (issue #398). */
    nxdn_handle_sacch2(&opts, &state, trellis, m_data, 0x2AU, 0x2AU);
    dsd_call_snapshot unconfirmed_call;
    rc |= expect_int("sacch2-unconfirmed-last-ran", (int)state.nxdn_last_ran, 0);
    rc |= expect_int("sacch2-unconfirmed-canonical", dsd_call_state_get(&state, 0U, &unconfirmed_call), 0);
    /* Nor its scrambler: a single-frame message's 7-bit CRC passes noise one time in 128. */
    rc |= expect_int("sacch2-unconfirmed-cipher", state.nxdn_cipher_type, 0);
    rc |= expect_int("sacch2-unconfirmed-enc-lockout", state.dmr_encL, 0);

    nxdn_confirm_begin_frame(&state);
    state.symbolcnt += 192U; /* the next frame */
    nxdn_handle_sacch2(&opts, &state, trellis, m_data, 0x2AU, 0x2AU);
    rc |= expect_u8_at("sacch2-good-message-type", 0U, state.nxdn_dcr_sf_message_type, 0x01U);
    rc |= expect_u8_at("sacch2-good-segcrc", 2U, state.nxdn_sacch_frame_segcrc[2], 0U);
    rc |= expect_u8_at("sacch2-single-copy-cipher-msb", 0U, state.dmr_pdu_sf[0][0], 0U);
    rc |= expect_u8_at("sacch2-single-copy-cipher-lsb", 1U, state.dmr_pdu_sf[0][1], 1U);
    rc |= expect_int("sacch2-single-payload-seed-clear", (int)state.nxdn_payload_mi, 0);
    rc |= expect_int("sacch2-single-last-ran", (int)state.nxdn_last_ran, 7);
    /* The 7 is DCR's stand-in, which the terminal shows where a RAN goes; DCR carries no RAN, so the call has no
     * access code (issue #575). */
    rc |= expect_nxdn_access_code("sacch2-single-no-access-code", &state, 0, 0U);
    dsd_call_snapshot call;
    rc |= expect_int("sacch2-single-canonical", dsd_call_state_get(&state, 0U, &call), 1);
    /* DCR carries no decoded group or radio: the call is identity-less voice, never a made-up group (issue #903). */
    rc |= expect_int("sacch2-single-kind", call.kind, DSD_CALL_KIND_VOICE);
    /* Named by text, as a callsign names a call: shown and kept, and never another call's (issue #903). */
    rc |= expect_str("sacch2-single-target-text", call.target_text, "JPN DCR");
    rc |= expect_int("sacch2-single-target", (int)call.ota_target_id, 0);
    rc |= expect_int("sacch2-single-policy-target", (int)call.policy_target_id, 0);
    rc |= expect_int("sacch2-single-source", (int)call.ota_source_id, 0);
    rc |= expect_int("sacch2-single-canonical-crypto", call.crypto, DSD_CALL_CRYPTO_ENCRYPTED_PENDING);
    rc |= expect_int("sacch2-single-canonical-algid", call.algid, 1);
    rc |= expect_int("sacch2-single-canonical-key", call.kid, 0);
    rc |= expect_int("sacch2-single-canonical-mi", (int)call.mi, 0);
    rc |= expect_int("sacch2-single-canonical-audio", call.audio_permitted, 0);
    rc |= expect_str("sacch2-single-alias", state.generic_talker_alias[0], "JPN DCR");
    rc |= expect_int("sacch2-single-event-protocol", histories[0].Event_History_Items[0].systype, DSD_SYNC_NXDN_POS);
    rc |= expect_int("sacch2-single-event-target", histories[0].Event_History_Items[0].target_id, 0);
    rc |= expect_str("sacch2-single-event-target-text", histories[0].Event_History_Items[0].tgt_str, "JPN DCR");
    rc |= expect_int("sacch2-single-event-source", histories[0].Event_History_Items[0].source_id, 0);
    rc |= expect_int("sacch2-single-event-encrypted", histories[0].Event_History_Items[0].enc, 1);
    rc |= expect_int("sacch2-single-event-algid", histories[0].Event_History_Items[0].enc_alg, 1);
    rc |= expect_int("sacch2-single-event-key", histories[0].Event_History_Items[0].enc_key, 0);
    rc |= expect_int("sacch2-single-event-mi", (int)histories[0].Event_History_Items[0].mi, 0);
    rc |= expect_str("sacch2-single-event-alias", histories[0].Event_History_Items[0].alias, "JPN DCR");
    rc |= expect_int("sacch2-single-event-no-access-code", histories[0].Event_History_Items[0].access_code_kind,
                     DSD_ACCESS_CODE_NONE);
    rc |= expect_int("sacch2-single-event-no-access-code-value", histories[0].Event_History_Items[0].access_code, 0);
    rc |= expect_int("sacch2-single-event-revision", histories[0].revision > 1U, 1);
    rc |= expect_int("sacch2-single-cipher", state.nxdn_cipher_type, 1);
    rc |= expect_int("sacch2-single-enc-lockout", state.dmr_encL, 1);

    const uint64_t call_epoch = call.epoch;
    state.nxdn_frame_ends_voice = 0U;
    state.nxdn_session.active = 1U;
    make_sacch2_trellis(trellis, 1U, 2U, 0x1EU);
    nxdn_handle_sacch2(&opts, &state, trellis, m_data, 0x15U, 0x15U);
    rc |= expect_int("sacch2-end-ends-the-voice", state.nxdn_frame_ends_voice, 1);
    rc |= expect_int("sacch2-end-drops-the-cipher-session", state.nxdn_session.active, 0);
    rc |= expect_u8_at("sacch2-end-message-type", 0U, state.nxdn_dcr_sf_message_type, 0x1EU);
    rc |= expect_int("sacch2-end-canonical", dsd_call_state_get(&state, 0U, &call), 1);
    rc |= expect_int("sacch2-end-phase", call.phase, DSD_CALL_PHASE_ENDED);
    rc |= expect_int("sacch2-end-preserves-epoch", call.epoch == call_epoch, 1);

    dsd_state_ext_free_all(&state);
    init_sacch2_state(&state, histories);
    DSD_MEMSET(state.nxdn_sacch_frame_segment, 0, sizeof(state.nxdn_sacch_frame_segment));
    DSD_MEMSET(state.nxdn_sacch_frame_segcrc, 0, sizeof(state.nxdn_sacch_frame_segcrc));
    DSD_MEMSET(state.dmr_pdu_sf[0], 0xA5, sizeof(state.dmr_pdu_sf[0]));
    make_sacch2_trellis(trellis, 0U, 0U, 0x02U);
    write_bits_msb(trellis, 8U, 2U, 0x00U);
    write_bits_msb(trellis, 10U, 9U, 0x055U);

    nxdn_handle_sacch2(&opts, &state, trellis, m_data, 0x11U, 0x11U);
    rc |= expect_u8_at("sacch2-complete-message-type", 0U, state.nxdn_dcr_sf_message_type, 0x02U);
    rc |= expect_sacch_reset_to_ones(&state);
    rc |= expect_u8_at("sacch2-complete-clears-pdu", 0U, state.dmr_pdu_sf[0][0], 0U);
    rc |= expect_int("sacch2-pdu-no-call", dsd_call_state_get(&state, 0U, &call), 0);
    rc |= expect_str("sacch2-pdu-no-alias", state.generic_talker_alias[0], "");

    dsd_state_ext_free_all(&state);
    init_sacch2_state(&state, histories);
    make_sacch2_trellis(trellis, 1U, 2U, 0x00U);
    nxdn_handle_sacch2(&opts, &state, trellis, m_data, 0x0CU, 0x0CU);
    rc |= expect_u8_at("sacch2-idle-message-type", 0U, state.nxdn_dcr_sf_message_type, 0x00U);
    rc |= expect_int("sacch2-idle-no-call", dsd_call_state_get(&state, 0U, &call), 0);
    rc |= expect_str("sacch2-idle-no-alias", state.generic_talker_alias[0], "");

    dsd_state_ext_free_all(&state);
    init_sacch2_state(&state, histories);
    state.M = 1;
    state.nxdn_payload_mi = 0x55U;
    make_sacch2_trellis(trellis, 1U, 2U, 0x1EU);

    nxdn_handle_sacch2(&opts, &state, trellis, m_data, 0x01U, 0x00U);
    rc |= expect_u8_at("sacch2-bad-crc-message-type", 0U, state.nxdn_dcr_sf_message_type, 0xFFU);
    rc |= expect_u8_at("sacch2-bad-crc-segcrc", 2U, state.nxdn_sacch_frame_segcrc[2], 1U);
    rc |= expect_int("sacch2-bad-crc-seed-clear", (int)state.nxdn_payload_mi, 0);
    rc |= expect_int("sacch2-bad-crc-no-call", dsd_call_state_get(&state, 0U, &call), 0);
    rc |= expect_str("sacch2-bad-crc-no-alias", state.generic_talker_alias[0], "");
    dsd_state_ext_free_all(&state);
    return rc;
}

/* A confirmed DCR release ends an NXDN call only: another protocol's call on slot 0 stays. */
static int
test_sacch2_release_ends_an_nxdn_call_only(void) {
    static const uint8_t m_data[5] = {0};
    static Event_History_I histories[2];
    static dsd_opts opts;
    static dsd_state state;
    uint8_t trellis[32];
    int rc = 0;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    init_sacch2_state(&state, histories);
    const dsd_call_observation p25 = {
        .protocol = DSD_SYNC_P25P1_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = 1U,
        .policy_target_id = 1U,
        .ota_source_id = 3840U,
    };
    (void)dsd_call_state_observe(&state, &p25, DSD_CALL_BOUNDARY_BEGIN);
    state.nxdn_confirmed = 1;
    make_sacch2_trellis(trellis, 1U, 2U, 0x1EU);
    nxdn_handle_sacch2(&opts, &state, trellis, m_data, 0x15U, 0x15U);

    dsd_call_snapshot call;
    rc |= expect_int("sacch2-release-p25-call", dsd_call_state_get(&state, 0U, &call), 1);
    rc |= expect_int("sacch2-release-p25-call-active", call.phase, DSD_CALL_PHASE_ACTIVE);
    dsd_state_ext_free_all(&state);
    return rc;
}

/* A RAN field decoded after DCR's stand-in is a RAN again (issue #575): the stand-in marks only the value it wrote. */
static int
test_ran_after_dcr_stand_in_is_an_access_code(void) {
    static const uint8_t sacch2_m_data[5] = {0};
    static const uint8_t facch2_m_data[26] = {0};
    static Event_History_I histories[2];
    static dsd_opts opts;
    static dsd_state state;
    uint8_t sacch2[32];
    uint8_t facch2[208];
    int rc = 0;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    init_sacch2_state(&state, histories);
    make_sacch2_trellis(sacch2, 1U, 2U, 0x01U);
    nxdn_handle_sacch2(&opts, &state, sacch2, sacch2_m_data, 0x2AU, 0x2AU);
    nxdn_confirm_begin_frame(&state);
    state.symbolcnt += 192U; /* the next frame */
    nxdn_handle_sacch2(&opts, &state, sacch2, sacch2_m_data, 0x2AU, 0x2AU);
    rc |= expect_int("dcr-stand-in-written", (int)state.nxdn_last_ran, 7);
    rc |= expect_nxdn_access_code("dcr-stand-in-no-access-code", &state, 0, 0U);

    make_facch2_trellis(facch2, 1U, 0x2AU, 0x10U);
    nxdn_handle_facch2_udch(&opts, &state, facch2, facch2_m_data, 0x456U, 0x456U, 1U);
    rc |= expect_int("facch2-after-dcr-ran", (int)state.nxdn_last_ran, 0x2A);
    rc |= expect_nxdn_access_code("facch2-after-dcr-access-code", &state, 1, 0x2AU);
    dsd_state_ext_free_all(&state);
    return rc;
}

static int
test_cac_crc_failure_reset(void) {
    static const uint8_t m_data[22] = {0};
    static dsd_opts opts;
    static dsd_state state;
    uint8_t trellis[176];
    int rc = 0;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(trellis, 0, sizeof(trellis));
    write_bits_msb(trellis, 2U, 6U, 0x2DU);

    state.synctype = DSD_SYNC_NXDN_POS;
    state.lastsynctype = DSD_SYNC_NXDN_POS;
    state.carrier = 1;
    state.center = 5.0f;
    state.jitter = 9;
    state.min = -9.0f;
    state.max = 9.0f;
    state.dibit_buf_p = state.dibit_buf + 42;
    state.symbolcnt = 99;
    state.offset = 7;
    state.data_header_blocks[0] = 7;
    state.data_header_padding[0] = 3;
    state.data_header_format[0] = 9;
    state.data_header_valid[0] = 1;
    state.payload_algid = 0xAAU;
    state.payload_keyid = 0xBBBBU;
    state.payload_mi = 0xCCCCU;
    state.aes_ivR[0] = 0x5AU;

    /* Same caller-gate contract as SACCH above: a non-zero CAC CRC remainder never reaches the
     * element decoder (issue #411). */
    state.NxdnElementsContent.MessageType = 0x22U;

    /* The frame sync's join histories, stamped on the count the reset rewinds: an M17 word at 100 and 292 would pair
     * with one at 484 after it, and an NXDN96 lock would time the next FSW from 99. */
    state.m17_join_hits.symbolcnt[0] = 100U;
    state.m17_join_hits.kind[0] = 1U;
    state.m17_join_hits.symbolcnt[1] = 292U;
    state.m17_join_hits.kind[1] = 1U;
    state.m17_join_hits.next = 2U;
    state.nxdn96_sync.lock_type = (uint8_t)DSD_SYNC_NXDN_NEG;
    state.nxdn96_sync.lock_symbolcnt = 99U;

    for (int i = 0; i < 10; i++) {
        nxdn_handle_cac(&opts, &state, trellis, m_data, 1U);
    }
    rc |= expect_u8_at("cac-bad-crc-skips-elements", 0U, state.NxdnElementsContent.MessageType, 0x22U);
    rc |= expect_int("cac-before-threshold-carrier", state.carrier, 1);
    rc |= expect_int("cac-before-threshold-format", state.data_header_format[0], 9);

    nxdn_handle_cac(&opts, &state, trellis, m_data, 1U);
    rc |= expect_int("cac-reset-synctype", state.synctype, DSD_SYNC_NONE);
    rc |= expect_int("cac-reset-last-sync", state.lastsynctype, DSD_SYNC_NONE);
    rc |= expect_int("cac-reset-carrier", state.carrier, 0);
    rc |= expect_int("cac-reset-jitter", state.jitter, -1);
    rc |= expect_int("cac-reset-symbolcnt", (int)state.symbolcnt, 0);
    rc |= expect_int("cac-reset-offset", state.offset, 0);
    rc |= expect_int("cac-reset-dibit-pointer", (int)(state.dibit_buf_p - state.dibit_buf), 200);
    rc |= expect_int("cac-reset-data-blocks", state.data_header_blocks[0], 0);
    rc |= expect_int("cac-reset-data-padding", state.data_header_padding[0], 0);
    rc |= expect_int("cac-reset-data-format", state.data_header_format[0], 0);
    rc |= expect_int("cac-reset-data-valid", state.data_header_valid[0], 0);
    rc |= expect_int("cac-reset-payload-algid", state.payload_algid, 0);
    rc |= expect_int("cac-reset-payload-keyid", state.payload_keyid, 0);
    rc |= expect_int("cac-reset-payload-mi", (int)state.payload_mi, 0);
    rc |= expect_u8_at("cac-reset-aes-iv", 0U, state.aes_ivR[0], 0U);
    rc |= expect_int(
        "cac-reset-forgets-the-m17-join-words",
        state.m17_join_hits.kind[0] == 0U && state.m17_join_hits.kind[1] == 0U && state.m17_join_hits.next == 0U, 1);
    rc |= expect_int("cac-reset-forgets-the-nxdn96-lock", state.nxdn96_sync.lock_type, 0);

    nxdn_handle_cac(&opts, &state, trellis, m_data, 1U);
    rc |= expect_int("cac-counter-cleared-after-reset", state.carrier, 0);

    /* A clean CAC (zero remainder) does reach the decoder: IDLE sits at bits 2..7 of the 147-bit
     * element buffer the handler copies from trellis[8..154]. */
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(trellis, 0, sizeof(trellis));
    write_bits_msb(trellis, 10U, 6U, 0x10U);
    state.NxdnElementsContent.MessageType = 0x22U;

    nxdn_handle_cac(&opts, &state, trellis, m_data, 0U);
    rc |= expect_u8_at("cac-good-message-type", 0U, state.NxdnElementsContent.MessageType, 0x10U);
    return rc;
}

/* A run of failed CACs on a conventional -Y row leaves the clock the -Y step reads alone (issue #834): they are noise
   there, and pushing it would keep the scan on the row. A trunked receiver keeps the push that holds it on its control
   channel, and a plain conventional one keeps it as before. */
static int
cac_fail_run_moves_anchor(int scanner_mode, int trunk_enable) {
    static dsd_opts opts;
    static dsd_state state;
    static const uint8_t m_data[22] = {0};
    uint8_t trellis[176];

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(trellis, 0, sizeof(trellis));
    opts.scanner_mode = scanner_mode;
    opts.trunk_enable = trunk_enable;
    state.last_cc_sync_time = 1;
    for (int i = 0; i < 11; i++) {
        nxdn_handle_cac(&opts, &state, trellis, m_data, 1U);
    }
    const int reset = state.lastsynctype == DSD_SYNC_NONE && state.carrier == 0 && state.symbolcnt == 0U;
    if (!reset) {
        return -1;
    }
    return state.last_cc_sync_time != 1;
}

static int
test_cac_fail_run_on_conventional_scan_keeps_anchor(void) {
    int rc = 0;
    rc |= expect_int("cac-fail-y-scan-keeps-the-anchor", cac_fail_run_moves_anchor(1, 0), 0);
    rc |= expect_int("cac-fail-trunked-pushes-the-anchor", cac_fail_run_moves_anchor(0, 1), 1);
    rc |= expect_int("cac-fail-trunked-y-pushes-the-anchor", cac_fail_run_moves_anchor(1, 1), 1);
    rc |= expect_int("cac-fail-conventional-pushes-the-anchor", cac_fail_run_moves_anchor(0, 0), 1);
    return rc;
}

/* A voice frame of a named NXDN call whose LICH was misread can read as DCR's End, its RAN taken for the message: the voice
   of that call is not DCR's to end. */
static int
test_dcr_end_leaves_a_named_calls_voice(void) {
    static const uint8_t m_data[5] = {0};
    static Event_History_I histories[2];
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    uint8_t trellis[32];
    if (alloc_fixture(&opts, &state) != 0) {
        return 1;
    }
    init_sacch2_state(state, histories);
    const dsd_call_observation named = {
        .protocol = DSD_SYNC_NXDN_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = 500U,
        .policy_target_id = 500U,
        .ota_source_id = 123U,
    };
    (void)dsd_call_state_observe(state, &named, DSD_CALL_BOUNDARY_BEGIN);
    state->nxdn_confirmed = 1;
    make_sacch2_trellis(trellis, 1U, 2U, 0x1EU);
    nxdn_handle_sacch2(opts, state, trellis, m_data, 0x15U, 0x15U);
    int rc = expect_int("dcr-end-named-voice", state->nxdn_frame_ends_voice, 0);
    /* The End was acted on: it ended the call, as before. */
    dsd_call_snapshot call;
    rc |= expect_int("dcr-end-named-call", dsd_call_state_get(state, 0U, &call), 1);
    rc |= expect_int("dcr-end-named-call-ended", call.phase, DSD_CALL_PHASE_ENDED);
    dsd_state_ext_free_all(state);
    free_fixture(opts, state);
    return rc;
}

static int
test_pich_tch_dcr_csm_alias_state(void) {
    static const uint8_t csm_digits[9] = {1U, 2U, 3U, 4U, 5U, 6U, 7U, 8U, 9U};
    static const uint8_t m_data[12] = {0};
    static Event_History_I histories[2];
    static dsd_opts opts;
    static dsd_state state;
    uint8_t trellis[96];
    int rc = 0;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(histories, 0, sizeof(histories));
    state.event_history_s = histories;
    state.nxdn_dcr_sf_message_type = 0x01U;
    make_csm_trellis(trellis, csm_digits);

    /* A CSM decoded before any call is observed: the live display takes it, the history row does not. */
    nxdn_handle_pich_tch(&opts, &state, trellis, m_data, 0x123U, 0x123U, 0x08U);
    rc |= expect_str("pich-csm-alias", state.generic_talker_alias[0], "CSM 123456789");
    rc |= expect_str("pich-csm-no-call-event-alias", histories[0].Event_History_Items[0].alias, "");
    rc |= expect_int("pich-csm-no-call-event-revision", (int)histories[0].revision, 0);

    /* Once the call is open the repeat lands on its row, with the "; " suffix. */
    const dsd_call_observation observation = {
        .protocol = DSD_SYNC_NXDN_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_VOICE,
    };
    rc |= expect_int("pich-csm-call-opens", dsd_call_state_observe(&state, &observation, DSD_CALL_BOUNDARY_BEGIN), 1);
    dsd_event_sync_slot(&opts, &state, 0U);
    const uint64_t revision = histories[0].revision;
    nxdn_handle_pich_tch(&opts, &state, trellis, m_data, 0x123U, 0x123U, 0x08U);
    rc |= expect_str("pich-csm-event-alias", histories[0].Event_History_Items[0].alias, "CSM 123456789; ");
    rc |= expect_int("pich-csm-event-revision", (int)(histories[0].revision - revision), 1);

    DSD_SNPRINTF(state.generic_talker_alias[0], sizeof(state.generic_talker_alias[0]), "%s", "KEEP");
    DSD_SNPRINTF(histories[0].Event_History_Items[0].alias, sizeof(histories[0].Event_History_Items[0].alias), "%s",
                 "KEEP; ");
    state.nxdn_dcr_sf_message_type = 0x02U;

    nxdn_handle_pich_tch(&opts, &state, trellis, m_data, 0x123U, 0x123U, 0x08U);
    rc |= expect_str("pich-non-sb0-keeps-alias", state.generic_talker_alias[0], "KEEP");
    rc |= expect_str("pich-non-sb0-keeps-event-alias", histories[0].Event_History_Items[0].alias, "KEEP; ");
    dsd_state_ext_free_all(&state);
    return rc;
}

/*
 * Build the 144 soft bits an over-the-air FACCH1 burst would present, by running the decoder's
 * own transform chain backwards: CRC-12 over the 80-bit payload, rate-1/2 K=5 convolutional
 * encode, 16/9 puncture, then permute. The decoder has no encoder to borrow -- trellis_encode()
 * in src/core/util/dsd_misc.c is static and nxdn_convolution.h is decode-only -- so the eight
 * lines of the rate-1/2 encoder are restated here. nxdn_hard_fallback_decode() runs
 * trellis_decode() over the very stream nxdn_conv_decode_soft() consumes, so both speak this code.
 */
static void
make_facch1_soft_bits(uint8_t bits[144], const uint8_t payload[80], int corrupt_crc) {
    static const uint8_t PARITY[32] = {0, 1, 1, 0, 1, 0, 0, 1, 1, 0, 0, 1, 0, 1, 1, 0,
                                       1, 0, 0, 1, 0, 1, 1, 0, 0, 1, 1, 0, 1, 0, 0, 1};
    uint8_t trellis[96];
    uint8_t coded[192];
    uint8_t deperm[144];

    DSD_MEMSET(trellis, 0, sizeof(trellis));
    for (size_t i = 0U; i < 80U; i++) {
        trellis[i] = (uint8_t)(payload[i] & 1U);
    }

    /* CRC-12 over the payload, MSB first, exactly where the decoder reads its check field. */
    uint16_t crc = crc12f(trellis, 80);
    if (corrupt_crc) {
        crc ^= 1U;
    }
    write_bits_msb(trellis, 80U, 12U, crc);
    /* trellis[92..95] stay zero: the chainback returns 92 data bits and four flush bits. */

    unsigned int reg = 0U;
    for (size_t i = 0U; i < sizeof(coded); i += 2U) {
        reg = ((reg << 1U) | trellis[i >> 1U]) & 0x1FU;
        coded[i] = PARITY[reg & 0x19U];
        coded[i + 1U] = PARITY[reg & 0x17U];
    }

    /* Puncture: nxdn_depuncture_16_9_rel() reinserts a zero at each 4k+1, so drop it here. */
    size_t out = 0U;
    for (size_t k = 0U; k < 48U; k++) {
        deperm[out++] = coded[(k * 4U) + 0U];
        deperm[out++] = coded[(k * 4U) + 2U];
        deperm[out++] = coded[(k * 4U) + 3U];
    }

    /* Permute: nxdn_depermute_rel_u8() does deperm[PERM_16_9[i]] = bits[i]. */
    for (size_t i = 0U; i < 144U; i++) {
        bits[i] = deperm[PERM_16_9[i]];
    }
}

/*
 * FACCH1 carries call setup, so it is the most consequential of the caller gates: the element
 * decoder records no CRC verdict of its own, and a frame whose CRC-12 failed must never reach it
 * (issue #411).
 */
static int
test_facch1_crc_gates_element_decode(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t payload[80];
    uint8_t bits[144];
    uint8_t reliab[144];
    int rc = 0;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(payload, 0, sizeof(payload));
    DSD_MEMSET(reliab, 255, sizeof(reliab));
    write_bits_msb(payload, 2U, 6U, 0x10U); /* IDLE */

    DSD_MEMSET(&state, 0, sizeof(state));
    state.NxdnElementsContent.MessageType = 0x22U;
    make_facch1_soft_bits(bits, payload, 0);
    nxdn_deperm_facch_soft(&opts, &state, bits, reliab, 1U);
    rc |= expect_u8_at("facch1-good-message-type", 0U, state.NxdnElementsContent.MessageType, 0x10U);
    rc |= expect_int("facch1-good-confirmed", nxdn_confirm_is_confirmed(&state), 1);

    DSD_MEMSET(&state, 0, sizeof(state));
    state.NxdnElementsContent.MessageType = 0x22U;
    make_facch1_soft_bits(bits, payload, 1);
    nxdn_deperm_facch_soft(&opts, &state, bits, reliab, 1U);
    rc |= expect_u8_at("facch1-bad-crc-skips-elements", 0U, state.NxdnElementsContent.MessageType, 0x22U);
    rc |= expect_int("facch1-bad-crc-unconfirmed", nxdn_confirm_is_confirmed(&state), 0);
    return rc;
}

/* The rate-1/2 K=5 encoder of make_facch1_soft_bits(), over @p n input bits into 2n coded bits. */
static void
conv_encode(const uint8_t* in, size_t n, uint8_t* coded) {
    static const uint8_t PARITY[32] = {0, 1, 1, 0, 1, 0, 0, 1, 1, 0, 0, 1, 0, 1, 1, 0,
                                       1, 0, 0, 1, 0, 1, 1, 0, 0, 1, 1, 0, 1, 0, 0, 1};
    unsigned int reg = 0U;
    for (size_t i = 0U; i < n; i++) {
        reg = ((reg << 1U) | in[i]) & 0x1FU;
        coded[2U * i] = PARITY[reg & 0x19U];
        coded[(2U * i) + 1U] = PARITY[reg & 0x17U];
    }
}

/* The 348 soft bits of a FACCH2 field carrying @p trellis's first 184 bits: CRC-15, 4 tail bits, the encoder, the
   12-of-14 puncture nxdn_depuncture_12_group_rel() reverses, then PERM_12_29. */
static void
make_facch2_soft_bits(uint8_t bits[348], const uint8_t trellis184[184], int corrupt_crc) {
    uint8_t in[203];
    uint8_t coded[406];
    uint8_t deperm[348];
    DSD_MEMSET(in, 0, sizeof(in));
    DSD_MEMCPY(in, trellis184, 184U);
    uint16_t crc = crc15(in, 184);
    if (corrupt_crc) {
        crc ^= 1U;
    }
    write_bits_msb(in, 184U, 15U, crc);
    conv_encode(in, sizeof(in), coded);
    static const uint8_t map[14] = {0, 1, 2, 0xFFU, 3, 4, 5, 6, 7, 8, 9, 0xFFU, 10, 11};
    for (size_t group = 0U; group < 29U; group++) {
        for (size_t i = 0U; i < 14U; i++) {
            if (map[i] != 0xFFU) {
                deperm[(group * 12U) + map[i]] = coded[(group * 14U) + i];
            }
        }
    }
    for (size_t i = 0U; i < 348U; i++) {
        bits[i] = deperm[PERM_12_29[i]];
    }
}

/* One 0x48 frame's open fields, each encoded with a passing or failing check. */
typedef struct {
    uint8_t facch2[348];
    uint8_t sacch2[60];
    uint8_t tch[2][144];
    uint8_t reliab[348];
} lich48_frame;

static void
make_lich48_frame(lich48_frame* f, int facch2_ok, int tch_a_ok, int tch_b_ok) {
    uint8_t facch2[208];
    uint8_t tch[80];
    make_facch2_trellis(facch2, 0U, 0x15U, 0x08U); /* TX_REL, RAN 21 */
    make_facch2_soft_bits(f->facch2, facch2, !facch2_ok);
    DSD_MEMSET(tch, 0, sizeof(tch));
    write_bits_msb(tch, 0U, 8U, 0xA5U);
    make_facch1_soft_bits(f->tch[0], tch, !tch_a_ok);
    make_facch1_soft_bits(f->tch[1], tch, !tch_b_ok);
    DSD_MEMSET(f->sacch2, 0, sizeof(f->sacch2)); /* decides nothing */
    DSD_MEMSET(f->reliab, 255, sizeof(f->reliab));
}

static nxdn_lich48_probe g_lich48_probe;

static nxdn_lich48_reading
resolve_lich48_frame(const lich48_frame* f) {
    const nxdn_lich48_fields fields = {
        .facch2_bits = f->facch2,
        .facch2_reliab = f->reliab,
        .sacch2_bits = f->sacch2,
        .sacch2_reliab = f->reliab,
        .tch_bits = {f->tch[0], f->tch[1]},
        .tch_reliab = {f->reliab, f->reliab},
    };
    return nxdn_lich48_resolve(&fields, &g_lich48_probe);
}

/* LICH 0x48 is a conventional inbound FACCH2 (NXDN TS 1-A Tables 5.2-1/5.2-2) and, by observation, a DCR frame: the
   real decoders read it by what passes its check, FACCH2's CRC-15 first, then either PICH/TCH half's CRC-12; with
   neither, FACCH2 (the standard's reading). The DCR SACCH2 decides nothing. (NXDN_LICH48_FRAMES reads frames through
   nxdn_frame(), where a reading's commits act.) */
static int
test_lich48_reading_by_checked_content(void) {
    static lich48_frame f;

    static const struct {
        const char* tag;
        int facch2, tch_a, tch_b;
        nxdn_lich48_reading want;
    } cases[] = {
        {"facch2", 1, 0, 0, NXDN_LICH48_FACCH2}, {"facch2-and-dcr-both-pass", 1, 1, 1, NXDN_LICH48_FACCH2},
        {"tch-a", 0, 1, 0, NXDN_LICH48_DCR},     {"tch-b", 0, 0, 1, NXDN_LICH48_DCR},
        {"none", 0, 0, 0, NXDN_LICH48_FACCH2},
    };

    int rc = 0;
    for (size_t i = 0U; i < sizeof(cases) / sizeof(cases[0]); i++) {
        make_lich48_frame(&f, cases[i].facch2, cases[i].tch_a, cases[i].tch_b);
        char label[96];
        DSD_SNPRINTF(label, sizeof label, "lich48-%s", cases[i].tag);
        rc |= expect_int(label, (int)resolve_lich48_frame(&f), (int)cases[i].want);
    }
    return rc;
}

/* Two 0x48 fields (348 bits after the LICH, MSB first) whose first PICH/TCH half's CRC-12 once depended on the field
   decoded before it, when a Viterbi decode started from the costs the previous one left. */
static const char* const k_lich48_order_fields_hex[] = {
    "860104272194c110ed46d19bb5ffbcd1e873b89317e4ba0ebc9c0206030180406000080c0e04018040c0701",
    "8601040721d0c110ed46d19bb5ffbcd9e873b89317e4ba0ebc9c0206030180406000080c0e04018040c0701",
};

static void
hex_to_bits(const char* hex, uint8_t* bits, size_t nbits) {
    for (size_t i = 0U; i < nbits; i++) {
        const char c = hex[i / 4U];
        const unsigned nibble = (c >= '0' && c <= '9') ? (unsigned)(c - '0') : (unsigned)(c - 'a' + 10);
        bits[i] = (uint8_t)((nibble >> (3U - (i % 4U))) & 1U);
    }
}

static int
same_facch1_decode(const nxdn_facch1_decode* a, const nxdn_facch1_decode* b) {
    return a->crc == b->crc && a->check == b->check && memcmp(a->trellis, b->trellis, sizeof(a->trellis)) == 0;
}

static int
same_field_decode(const nxdn_field_decode* a, const nxdn_field_decode* b) {
    return a->crc == b->crc && a->check == b->check && memcmp(a->trellis, b->trellis, sizeof(a->trellis)) == 0;
}

static int
same_facch2_decode(const nxdn_facch2_decode* a, const nxdn_facch2_decode* b) {
    return a->crc == b->crc && a->check == b->check && memcmp(a->trellis, b->trellis, sizeof(a->trellis)) == 0;
}

/* Decode probe @p which (0 FACCH2, 1 SACCH2, 2 and 3 the PICH/TCH halves) of @p f into @p out. */
static void
decode_lich48_probe(const nxdn_lich48_fields* f, int which, nxdn_lich48_probe* out) {
    if (which == 0) {
        nxdn_facch2_udch_decode_soft(f->facch2_bits, f->facch2_reliab, &out->facch2);
    } else if (which == 1) {
        out->sacch2 = nxdn_sacch_decode_soft(f->sacch2_bits, f->sacch2_reliab);
    } else {
        out->tch[which - 2] = nxdn_facch1_decode_soft(f->tch_bits[which - 2], f->tch_reliab[which - 2]);
    }
}

static int
same_lich48_probe(const nxdn_lich48_probe* a, const nxdn_lich48_probe* b) {
    return same_facch2_decode(&a->facch2, &b->facch2) && same_field_decode(&a->sacch2, &b->sacch2)
           && same_facch1_decode(&a->tch[0], &b->tch[0]) && same_facch1_decode(&a->tch[1], &b->tch[1]);
}

/* An unrelated decode: 201 hard steps (an M17 BERT frame's) of noise. */
static void
decode_unrelated_hard_block(uint32_t seed) {
    uint8_t out[26];
    uint32_t x = seed;
    CNXDNConvolution_start();
    for (int i = 0; i < 201; i++) {
        x = (x * 1664525U) + 1013904223U;
        CNXDNConvolution_decode((uint8_t)((x >> 24U) & 2U), (uint8_t)((x >> 25U) & 2U));
    }
    CNXDNConvolution_chainback(out, 197U);
}

/* Every Viterbi decode starts from the encoder's start state, so the order of the decodes changes no field's result.
   For each 0x48 field: each probe (FACCH2, SACCH2, both PICH/TCH halves) decoded alone is what it is decoded in each of
   the 24 orders and after an unrelated hard decode, and the reading takes exactly those decodes (FACCH2 when its CRC-15
   passes, else DCR when either half passes, else FACCH2). */
static int
check_lich48_order_independent(const char* tag, const nxdn_lich48_fields* f) {
    static const int orders[24][4] = {
        {0, 1, 2, 3}, {0, 1, 3, 2}, {0, 2, 1, 3}, {0, 2, 3, 1}, {0, 3, 1, 2}, {0, 3, 2, 1}, {1, 0, 2, 3}, {1, 0, 3, 2},
        {1, 2, 0, 3}, {1, 2, 3, 0}, {1, 3, 0, 2}, {1, 3, 2, 0}, {2, 0, 1, 3}, {2, 0, 3, 1}, {2, 1, 0, 3}, {2, 1, 3, 0},
        {2, 3, 0, 1}, {2, 3, 1, 0}, {3, 0, 1, 2}, {3, 0, 2, 1}, {3, 1, 0, 2}, {3, 1, 2, 0}, {3, 2, 0, 1}, {3, 2, 1, 0},
    };
    static nxdn_lich48_probe alone;
    static nxdn_lich48_probe ordered;
    DSD_MEMSET(&alone, 0, sizeof(alone));
    for (int which = 0; which < 4; which++) {
        decode_lich48_probe(f, which, &alone);
    }
    int rc = 0;
    for (size_t o = 0U; o < 24U; o++) {
        DSD_MEMSET(&ordered, 0, sizeof(ordered));
        decode_unrelated_hard_block((uint32_t)o);
        for (int k = 0; k < 4; k++) {
            decode_lich48_probe(f, orders[o][k], &ordered);
        }
        if (!same_lich48_probe(&alone, &ordered)) {
            DSD_FPRINTF(stderr, "%s: decoded in order %zu, a probe differs from its decode alone\n", tag, o);
            rc = 1;
        }
    }
    const int facch2_ok = alone.facch2.crc == alone.facch2.check;
    const int tch_ok = alone.tch[0].crc == alone.tch[0].check || alone.tch[1].crc == alone.tch[1].check;
    const nxdn_lich48_reading want = (!facch2_ok && tch_ok) ? NXDN_LICH48_DCR : NXDN_LICH48_FACCH2;
    decode_unrelated_hard_block(99U);
    const nxdn_lich48_reading got = nxdn_lich48_resolve(f, &g_lich48_probe);
    rc |= expect_int(tag, (int)got, (int)want);
    rc |= expect_int(tag, same_facch2_decode(&g_lich48_probe.facch2, &alone.facch2), 1);
    if (!facch2_ok) {
        rc |= expect_int(tag, same_field_decode(&g_lich48_probe.sacch2, &alone.sacch2), 1);
        rc |= expect_int(tag, same_facch1_decode(&g_lich48_probe.tch[0], &alone.tch[0]), 1);
        rc |= expect_int(tag, same_facch1_decode(&g_lich48_probe.tch[1], &alone.tch[1]), 1);
    }
    return rc;
}

static int
test_lich48_probes_decode_in_any_order(void) {
    static lich48_frame f;
    uint8_t field[348];
    uint8_t reliab[348];
    DSD_MEMSET(reliab, 255, sizeof(reliab));
    int rc = 0;
    for (size_t i = 0U; i < sizeof(k_lich48_order_fields_hex) / sizeof(k_lich48_order_fields_hex[0]); i++) {
        hex_to_bits(k_lich48_order_fields_hex[i], field, sizeof(field));
        const nxdn_lich48_fields fields = {
            .facch2_bits = field,
            .facch2_reliab = reliab,
            .sacch2_bits = field,
            .sacch2_reliab = reliab,
            .tch_bits = {&field[60], &field[204]},
            .tch_reliab = {&reliab[60], &reliab[204]},
        };
        rc |= check_lich48_order_independent(i == 0U ? "lich48-order-field-0" : "lich48-order-field-1", &fields);
    }
    static const int kinds[4][3] = {
        {1, 0, 0},
        {0, 1, 0},
        {0, 0, 1},
        {0, 0, 0},
    };
    static const char* const tags[4] = {
        "lich48-order-facch2",
        "lich48-order-tch-a",
        "lich48-order-tch-b",
        "lich48-order-none",
    };
    for (size_t k = 0U; k < 4U; k++) {
        make_lich48_frame(&f, kinds[k][0], kinds[k][1], kinds[k][2]);
        const nxdn_lich48_fields fields = {
            .facch2_bits = f.facch2,
            .facch2_reliab = f.reliab,
            .sacch2_bits = f.sacch2,
            .sacch2_reliab = f.reliab,
            .tch_bits = {f.tch[0], f.tch[1]},
            .tch_reliab = {f.reliab, f.reliab},
        };
        rc |= check_lich48_order_independent(tags[k], &fields);
    }
    return rc;
}

/* A FACCH2 decode (203 steps) carries nothing into the next decode. A clean FACCH2 (RAN 9, message type 0x08) at full
   reliability, then the same field with bit 203 flipped: both pass their CRC-15 (0x455B). When the next decode
   started from the costs of the FACCH2's second-to-last step, the second read 0x2C92 against 0x4830. */
static int
test_facch2_after_an_odd_length_decode(void) {
    uint8_t trellis[208];
    uint8_t field[348];
    uint8_t reliab[348];
    make_facch2_trellis(trellis, 0U, 9U, 8U);
    make_facch2_soft_bits(field, trellis, 0);
    DSD_MEMSET(reliab, 255, sizeof(reliab));
    nxdn_facch2_decode first;
    nxdn_facch2_udch_decode_soft(field, reliab, &first);
    int rc = expect_u16("odd-length-first-facch2-crc", first.crc, 0x455BU);
    rc |= expect_u16("odd-length-first-facch2-check", first.check, 0x455BU);
    field[203] ^= 1U;
    nxdn_facch2_decode second;
    nxdn_facch2_udch_decode_soft(field, reliab, &second);
    rc |= expect_u16("odd-length-second-facch2-crc", second.crc, 0x455BU);
    rc |= expect_u16("odd-length-second-facch2-check", second.check, 0x455BU);
    return rc;
}

/* An NXDN soft decode carries nothing into an M17 decode on the same decoder. A checked SACCH, then a clean all-zero
   148-step hard decode with a 144-bit chainback (M17prepareStream()'s stream-frame decode): it reads all zero. When
   the SACCH's costs carried into it on a scale 255 times the hard ones, they changed its result: its first bits read
   0xA000. */
static int
test_soft_costs_left_for_a_hard_decode(void) {
    static const char sacch_hex[] = "004010002118062";
    uint8_t field[60];
    uint8_t reliab[60];
    uint8_t out[18];
    uint8_t zero[18];
    hex_to_bits(sacch_hex, field, sizeof(field));
    DSD_MEMSET(reliab, 255, sizeof(reliab));
    DSD_MEMSET(out, 0xFF, sizeof(out));
    DSD_MEMSET(zero, 0, sizeof(zero));
    const nxdn_field_decode sacch = nxdn_sacch_decode_soft(field, reliab);
    int rc = expect_int("soft-then-hard-sacch-passes", sacch.crc == sacch.check, 1);
    CNXDNConvolution_start();
    for (int i = 0; i < 148; i++) {
        CNXDNConvolution_decode(0U, 0U);
    }
    CNXDNConvolution_chainback(out, 144U);
    for (size_t i = 0U; i < sizeof(out); i++) {
        rc |= expect_u8_at("soft-then-hard-frame-reads-zero", i, out[i], zero[i]);
    }
    return rc;
}

/* What comes between the parts of a DCR SACCH2 superframe message (test_dcr_superframe_interruptions()). */
enum {
    DCR_GAP_NONE = 0,
    DCR_GAP_DATA_HEADER = 1,  /* an NXDN data call header clears the packet data buffer the message assembles in */
    DCR_GAP_CAC_RESET = 2,    /* the eleventh failed CAC in a row resets the decoder, the packet data buffer included */
    DCR_GAP_SINGLE = 3,       /* a checked single-frame SACCH2 message in place of part 2 */
    DCR_GAP_FAILED_PART = 4,  /* part 2 fails its CRC-6 */
    DCR_GAP_RESTART = 5,      /* after parts 3, 2 and 1, part 0 was missed: the next message's parts 3 and 1 */
    DCR_GAP_OUT_OF_ORDER = 6, /* parts 1 and 2 in each other's places */
    DCR_GAP_LOST_FRAME = 7,   /* a frame between parts 1 and 0, any frame: part 0 comes two frames after part 1 */
    DCR_GAP_REWIND = 8,       /* the stream timeline moved (a looped replay's rewind) at the normal frame spacing */
    DCR_GAP_CARRIER = 9,      /* a carrier boundary between parts 1 and 0 */
};

static void
dcr_sacch2_part(const dsd_opts* opts, dsd_state* state, uint8_t sf_fb, uint8_t sf_num, int checked) {
    static const uint8_t m_data[5] = {0};
    uint8_t trellis[32];
    make_sacch2_trellis(trellis, sf_fb, sf_num, 0x01U);
    if (sf_num == 3U || sf_fb != 0U) {
        trellis[8] = 0U; /* the message's cipher field (its first two bits): Scrambler */
        trellis[9] = 1U;
    }
    nxdn_confirm_begin_frame(state);
    state->symbolcnt += 192U; /* the next frame */
    nxdn_handle_sacch2(opts, state, trellis, m_data, 0x2AU, checked ? 0x2AU : 0x2BU);
}

/* Parts 3, 2 and 1 of a DCR SACCH2 superframe message, with what @p gap puts among them. */
static void
dcr_sacch2_parts_before_the_last(dsd_opts* opts, dsd_state* state, int gap) {
    dcr_sacch2_part(opts, state, 0U, 3U, 1);
    if (gap == DCR_GAP_OUT_OF_ORDER) {
        dcr_sacch2_part(opts, state, 0U, 1U, 1);
        dcr_sacch2_part(opts, state, 0U, 2U, 1);
        return;
    }
    if (gap == DCR_GAP_SINGLE) {
        dcr_sacch2_part(opts, state, 1U, 2U, 1);
    } else {
        dcr_sacch2_part(opts, state, 0U, 2U, gap != DCR_GAP_FAILED_PART);
    }
    dcr_sacch2_part(opts, state, 0U, 1U, 1);
    if (gap == DCR_GAP_RESTART) {
        dcr_sacch2_part(opts, state, 0U, 3U, 1);
        dcr_sacch2_part(opts, state, 0U, 1U, 1);
    } else if (gap == DCR_GAP_DATA_HEADER) {
        uint8_t elements[96];
        DSD_MEMSET(elements, 0, sizeof(elements));
        write_bits_msb(elements, 2U, 6U, 0x09U); /* DCALL header */
        NXDN_Elements_Content_decode(opts, state, elements, sizeof(elements));
    } else if (gap == DCR_GAP_CAC_RESET) {
        static const uint8_t cac_m_data[22] = {0};
        uint8_t cac[176];
        DSD_MEMSET(cac, 0, sizeof(cac));
        for (int n = 0; n < 11; n++) {
            nxdn_handle_cac(opts, state, cac, cac_m_data, 1U);
        }
        state->synctype = DSD_SYNC_NXDN_POS;
        state->carrier = 1;
    } else if (gap == DCR_GAP_LOST_FRAME) {
        state->symbolcnt += 192U;
    } else if (gap == DCR_GAP_REWIND) {
        state->symbol_clock_epoch++;
    } else if (gap == DCR_GAP_CARRIER) {
        state->carrier_seq++;
    }
}

/* The DCR SACCH2 superframe assembles its message in the packet data buffer, from parts 3, 2, 1 and 0, and completes
   only from those four, each checked, in that order, each read one frame after the one before on one stream timeline
   and carrier. A data call header or a CAC reset among them clears that buffer, a single-frame message among them
   overwrites it (and is no part), a failed part, a restarted countdown and parts out of order break the sequence, and
   so does any frame read between two parts (by its spacing alone), a rewound replay at the normal spacing and a
   carrier boundary: the final part completes nothing. Uninterrupted, it completes. */
static int
test_dcr_superframe_interruptions(void) {
    static Event_History_I histories[2];

    static const struct {
        int gap;
        const char* tag;
    } cases[] = {
        {DCR_GAP_NONE, "dcr-superframe-completes"},
        {DCR_GAP_DATA_HEADER, "dcr-superframe-broken-by-header"},
        {DCR_GAP_CAC_RESET, "dcr-superframe-broken-by-cac-reset"},
        {DCR_GAP_SINGLE, "dcr-superframe-broken-by-single-frame"},
        {DCR_GAP_FAILED_PART, "dcr-superframe-broken-by-a-failed-part"},
        {DCR_GAP_RESTART, "dcr-superframe-broken-by-a-restart"},
        {DCR_GAP_OUT_OF_ORDER, "dcr-superframe-broken-by-parts-out-of-order"},
        {DCR_GAP_LOST_FRAME, "dcr-superframe-broken-by-a-frame-between"},
        {DCR_GAP_REWIND, "dcr-superframe-broken-by-a-rewind"},
        {DCR_GAP_CARRIER, "dcr-superframe-broken-by-a-carrier-boundary"},
    };

    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (alloc_fixture(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        const int gap = cases[i].gap;
        init_sacch2_state(state, histories);
        dcr_sb0(opts, state);
        dcr_sb0(opts, state);
        dcr_sacch2_parts_before_the_last(opts, state, gap);
        /* A completed message prints its user code and cipher (nxdn_print_sacch2_complete_message()) and publishes
           them; the last part alone completes nothing. */
        char out[2048];
        dsd_test_capture_stderr cap;
        if (dsd_test_capture_stderr_begin(&cap, "dsdneo_dcr_superframe") != 0) {
            rc = 1;
            break;
        }
        dcr_sacch2_part(opts, state, 0U, 0U, 1);
        if (dsd_test_capture_stderr_end(&cap) != 0 || dsd_test_capture_stderr_read(&cap, out, sizeof(out)) != 0) {
            rc = 1;
            break;
        }
        rc |= expect_int(cases[i].tag, strstr(out, "UC: ") != NULL, gap == DCR_GAP_NONE);
        dsd_call_snapshot call;
        (void)dsd_call_state_get(state, 0U, &call);
        char label[96];
        DSD_SNPRINTF(label, sizeof label, "%s-cipher", cases[i].tag);
        /* The single-frame message is a complete message of its own, which names its cipher. */
        if (gap != DCR_GAP_CAC_RESET && gap != DCR_GAP_SINGLE) {
            rc |= expect_int(label, call.enc_received != 0U, gap == DCR_GAP_NONE);
        }
        dsd_state_ext_free_all(state);
    }
    free_fixture(opts, state);
    return rc;
}

/* An ordinary SACCH superframe is not the DCR SACCH2's: a data call header between its segments (a frame carries a
   superframe SACCH segment and a FACCH1 together) clears the packet data buffer and the DCR parts, never the SACCH
   segments, so the four segments still assemble and their message decodes. */
static int
test_data_header_keeps_the_sacch_superframe(void) {
    static Event_History_I histories[2];
    static const uint8_t m_data[5] = {0};
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (alloc_fixture(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    for (int header = 0; header <= 1; header++) {
        init_sacch2_state(state, histories);
        state->nxdn_sacch_non_superframe = 0;
        state->nxdn_part_of_frame = 0;
        state->NxdnElementsContent.MessageType = 0x22U;
        /* Segments of structure 3, 2, 1, 0 (parts 0-3); the message type IDLE (0x10) at element bits 2-7. */
        for (int part = 0; part < 4; part++) {
            uint8_t trellis[32];
            DSD_MEMSET(trellis, 0, sizeof(trellis));
            write_bits_msb(trellis, 0U, 2U, (uint32_t)(3 - part));
            write_bits_msb(trellis, 2U, 6U, 0x15U);
            if (part == 0) {
                write_bits_msb(trellis, 10U, 6U, 0x10U);
            }
            nxdn_confirm_begin_frame(state);
            (void)nxdn_handle_sacch(opts, state, trellis, m_data, 0x2AU, 0x2AU);
            if (header && part == 1) {
                uint8_t elements[96];
                DSD_MEMSET(elements, 0, sizeof(elements));
                write_bits_msb(elements, 2U, 6U, 0x38U); /* SDCALL_REQ header, carried by the same frame's FACCH1 */
                NXDN_Elements_Content_decode(opts, state, elements, sizeof(elements));
                state->NxdnElementsContent.MessageType = 0x22U;
            }
        }
        rc |= expect_u8_at(header ? "sacch-sf-after-data-header-assembles" : "sacch-sf-assembles", 0U,
                           state->NxdnElementsContent.MessageType, 0x10U);
        dsd_state_ext_free_all(state);
    }
    free_fixture(opts, state);
    return rc;
}

/* The VCALLs the decoder published (the conventional-activity hook fires with the publication, once confirmed). */
static int g_vcall_publications;

static void
count_vcall_publication(const dsd_opts* opts, const dsd_state* state, uint32_t target, uint32_t source, int is_private,
                        int encrypted, int data_call) {
    (void)opts;
    (void)state;
    (void)target;
    (void)source;
    (void)is_private;
    (void)encrypted;
    (void)data_call;
    g_vcall_publications++;
}

/* A frame's two FACCH1 copies, the same VCALL with its CRC passing in both. On a frame that runs on from the last, the
   first copy confirms the transmission and publishes the call, and the second, a repeat, is not decoded again. On an
   isolated NXDN48 frame whose SACCH failed, the first copy's check waits for a second check and its call is withheld;
   the second copy is that check and confirms the transmission, so its content publishes the call: the setup is not
   lost to the repeat. Nothing publishes before the confirmation. */
static int
test_facch1_copy_that_confirms_publishes(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t payload[80];
    uint8_t bits[144];
    uint8_t reliab[144];
    int rc = 0;
    const dsd_trunk_scan_hooks hooks = {.nxdn_conventional_activity = count_vcall_publication};
    dsd_trunk_scan_hooks_set(&hooks);
    DSD_MEMSET(payload, 0, sizeof(payload));
    DSD_MEMSET(reliab, 255, sizeof(reliab));
    write_bits_msb(payload, 2U, 6U, 0x01U); /* VCALL */
    make_facch1_soft_bits(bits, payload, 0);

    for (int isolated = 0; isolated <= 1; isolated++) {
        DSD_MEMSET(&opts, 0, sizeof(opts));
        DSD_MEMSET(&state, 0, sizeof(state));
        state.synctype = DSD_SYNC_NXDN_POS;
        nxdn_confirm_reset(&state);
        if (!isolated) {
            nxdn_confirm_note_frame_start(&state, 1000U, 1, 1);
            state.nxdn_confirmed = 1;
        }
        nxdn_confirm_note_frame_start(&state, isolated ? 5000U : 1192U, 0, 0);
        nxdn_confirm_begin_frame(&state);
        g_vcall_publications = 0;
        nxdn_deperm_facch_soft(&opts, &state, bits, reliab, 1U);
        rc |= expect_int(isolated ? "isolated-first-copy-withheld" : "running-first-copy-publishes",
                         g_vcall_publications, isolated ? 0 : 1);
        rc |= expect_int(isolated ? "isolated-first-copy-unconfirmed" : "running-first-copy-confirmed",
                         nxdn_confirm_is_confirmed(&state), isolated ? 0 : 1);
        nxdn_deperm_facch_soft(&opts, &state, bits, reliab, 2U);
        rc |= expect_int(isolated ? "isolated-second-copy-confirms" : "running-second-copy-confirmed",
                         nxdn_confirm_is_confirmed(&state), 1);
        rc |= expect_int(isolated ? "isolated-second-copy-publishes" : "running-repeat-not-decoded-again",
                         g_vcall_publications, 1);
        nxdn_confirm_end_frame(NULL, &state);
        dsd_state_ext_free_all(&state);
    }
    dsd_trunk_scan_hooks_set(NULL);
    return rc;
}

static int
test_facch2_udch_crc_state_update(void) {
    static const uint8_t m_data[26] = {0};
    static dsd_opts opts;
    static dsd_state state;
    uint8_t trellis[208];
    int rc = 0;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    make_facch2_trellis(trellis, 1U, 0x2AU, 0x10U);

    nxdn_handle_facch2_udch(&opts, &state, trellis, m_data, 0x456U, 0x456U, 1U);
    rc |= expect_int("facch2-good-ran", (int)state.nxdn_last_ran, 0x2A);
    rc |= expect_int("facch2-good-part", state.nxdn_part_of_frame, 2);
    rc |= expect_u8_at("facch2-good-format", 0U, state.data_header_format[0], 1U);
    rc |= expect_u8_at("facch2-good-message-type", 0U, state.NxdnElementsContent.MessageType, 0x10U);

    state.nxdn_last_ran = 0x33U;
    state.nxdn_part_of_frame = 7;
    state.data_header_format[0] = 9U;
    state.NxdnElementsContent.MessageType = 0x22U;

    nxdn_handle_facch2_udch(&opts, &state, trellis, m_data, 0x456U, 0x457U, 1U);
    rc |= expect_int("facch2-bad-keeps-ran", (int)state.nxdn_last_ran, 0x33);
    rc |= expect_int("facch2-bad-part-reset", state.nxdn_part_of_frame, 0);
    rc |= expect_u8_at("facch2-bad-keeps-format", 0U, state.data_header_format[0], 9U);
    rc |= expect_u8_at("facch2-bad-skips-elements", 0U, state.NxdnElementsContent.MessageType, 0x22U);
    return rc;
}

/* What the signal search's confirmation can read when the evidence hook fires: the app-control observer copies the
 * carrier's RAN inside the hook, from state, and only on that confirmation. */
static struct {
    int calls;
    int access_valid;
    uint16_t ran;
} g_search_evidence;

/* Reports naming anything but NXDN, across every case below. */
static int g_search_other_protocol;

static void
capture_search_evidence(const dsd_state* state, const char* protocol, int sync, int slot, uint32_t target,
                        uint32_t source, const char* access) {
    (void)sync;
    (void)slot;
    (void)target;
    (void)source;
    (void)access;
    uint8_t kind = 0U;
    uint16_t value = 0U;
    g_search_evidence.calls++;
    g_search_other_protocol |= protocol == NULL || strcmp(protocol, "NXDN") != 0;
    g_search_evidence.access_valid = dsd_access_code_current(state, DSD_SYNC_NXDN_POS, 0U, 0U, &kind, &value) != 0
                                     && kind == (uint8_t)DSD_ACCESS_CODE_RAN;
    g_search_evidence.ran = value;
}

static void
reset_search_evidence(dsd_state* state) {
    DSD_MEMSET(&g_search_evidence, 0, sizeof(g_search_evidence));
    state->nxdn_last_ran = (unsigned int)-1;
}

/* The channel whose CRC confirms a transmission also carries its RAN. The signal search hears the confirmation once the
 * frame has published that RAN, so one confirming frame followed by silence still names it; a frame that proved
 * nothing tells the search nothing. */
static int
test_confirming_frame_reports_its_ran_to_search(void) {
    static const uint8_t facch2_m_data[26] = {0};
    static const uint8_t cac_m_data[22] = {0};
    static const uint8_t sacch_m_data[5] = {0};
    static dsd_opts opts;
    static dsd_state state;
    uint8_t facch2[208];
    uint8_t cac[176];
    uint8_t sacch[32];
    int rc = 0;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    g_search_other_protocol = 0;
    dsd_signal_search_evidence_set(capture_search_evidence);

    /* FACCH2/UDCH: a 15-bit CRC confirms on its own. */
    DSD_MEMSET(&state, 0, sizeof(state));
    reset_search_evidence(&state);
    make_facch2_trellis(facch2, 1U, 0x2AU, 0x10U);
    nxdn_confirm_begin_frame(&state);
    nxdn_handle_facch2_udch(&opts, &state, facch2, facch2_m_data, 0x456U, 0x457U, 1U);
    nxdn_confirm_end_frame(NULL, &state);
    rc |= expect_int("search-facch2-bad-crc-reports-nothing", g_search_evidence.calls, 0);
    nxdn_confirm_begin_frame(&state);
    nxdn_handle_facch2_udch(&opts, &state, facch2, facch2_m_data, 0x456U, 0x456U, 1U);
    nxdn_confirm_end_frame(NULL, &state);
    rc |= expect_int("search-facch2-one-confirmation", g_search_evidence.calls, 1);
    rc |= expect_int("search-facch2-sees-the-ran", g_search_evidence.access_valid, 1);
    rc |= expect_int("search-facch2-ran", g_search_evidence.ran, 0x2A);

    /* CAC: a 16-bit CRC confirms on its own. */
    DSD_MEMSET(&state, 0, sizeof(state));
    reset_search_evidence(&state);
    DSD_MEMSET(cac, 0, sizeof(cac));
    write_bits_msb(cac, 2U, 6U, 0x2DU);
    write_bits_msb(cac, 10U, 6U, 0x10U);
    nxdn_confirm_begin_frame(&state);
    nxdn_handle_cac(&opts, &state, cac, cac_m_data, 0U);
    nxdn_confirm_end_frame(NULL, &state);
    rc |= expect_int("search-cac-one-confirmation", g_search_evidence.calls, 1);
    rc |= expect_int("search-cac-sees-the-ran", g_search_evidence.access_valid, 1);
    rc |= expect_int("search-cac-ran", g_search_evidence.ran, 0x2D);

    /* SACCH: a 6-bit CRC confirms only on the second frame running, which is also the frame that publishes the RAN. */
    DSD_MEMSET(&state, 0, sizeof(state));
    reset_search_evidence(&state);
    state.nxdn_sacch_non_superframe = 1;
    make_sacch_trellis(sacch, 3U, 0x15U);
    write_bits_msb(sacch, 10U, 6U, 0x10U);
    nxdn_confirm_begin_frame(&state);
    nxdn_handle_sacch(&opts, &state, sacch, sacch_m_data, 0x2AU, 0x2AU);
    nxdn_confirm_end_frame(NULL, &state);
    rc |= expect_int("search-sacch-first-frame-reports-nothing", g_search_evidence.calls, 0);
    nxdn_confirm_begin_frame(&state);
    nxdn_handle_sacch(&opts, &state, sacch, sacch_m_data, 0x2AU, 0x2AU);
    nxdn_confirm_end_frame(NULL, &state);
    rc |= expect_int("search-sacch-one-confirmation", g_search_evidence.calls, 1);
    rc |= expect_int("search-sacch-sees-the-ran", g_search_evidence.access_valid, 1);
    rc |= expect_int("search-sacch-ran", g_search_evidence.ran, 0x15);

    dsd_signal_search_evidence_set(NULL);
    rc |= expect_int("search-reports-name-nxdn", g_search_other_protocol, 0);
    dsd_state_ext_free_all(&state);
    return rc;
}

static int
test_facch3_udch2_crc_state_update(void) {
    struct nxdn_facch3_udch2_message message;
    static dsd_opts opts;
    static dsd_state state;
    int rc = 0;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&message, 0, sizeof(message));
    for (size_t i = 0U; i < sizeof(message.bytes); i++) {
        message.bytes[i] = (uint8_t)(0x30U + i);
    }

    DSD_MEMSET(&state, 0, sizeof(state));
    make_facch3_bits(message.bits, 0x10U);

    message.crc[0] = message.check[0] = 0x123U;
    message.crc[1] = message.check[1] = 0x456U;
    nxdn_handle_facch3_udch2_soft(&opts, &state, &message, 1U);
    rc |= expect_u8_at("facch3-good-format", 0U, state.data_header_format[0], 1U);
    rc |= expect_u8_at("facch3-good-message-type", 0U, state.NxdnElementsContent.MessageType, 0x10U);

    state.data_header_format[0] = 9U;
    state.NxdnElementsContent.MessageType = 0x22U;

    message.check[0] = 0x124U;
    nxdn_handle_facch3_udch2_soft(&opts, &state, &message, 0U);
    rc |= expect_u8_at("udch2-bad-keeps-format", 0U, state.data_header_format[0], 9U);
    rc |= expect_u8_at("udch2-bad-skips-elements", 0U, state.NxdnElementsContent.MessageType, 0x22U);
    return rc;
}

/* The public FACCH3/UDCH2 entry point (nxdn_deperm.h) decodes the field and commits it at once: what it leaves is what
 * the frame decoder's split decode and commit leave, for a field whose two CRCs pass and for one whose CRCs fail. */
static int
test_facch3_udch2_public_entry_decodes_then_commits(void) {
    dsd_opts* opts = NULL;
    dsd_state* entry = NULL;
    dsd_opts* split_opts = NULL;
    dsd_state* split = NULL;
    uint8_t bits[288];
    uint8_t reliab[288];
    int rc = 0;
    for (int pattern = 0; pattern < 2; pattern++) {
        if (alloc_fixture(&opts, &entry) != 0) {
            return 1;
        }
        if (alloc_fixture(&split_opts, &split) != 0) {
            free_fixture(opts, entry);
            return 1;
        }
        for (size_t i = 0U; i < sizeof(bits); i++) {
            bits[i] = pattern == 0 ? 0U : (uint8_t)((i * 7U + 3U) % 5U == 0U);
            reliab[i] = 200U;
        }
        nxdn_deperm_facch3_udch2_soft(opts, entry, bits, reliab, 1U);
        const struct nxdn_facch3_udch2_message message = nxdn_facch3_udch2_decode_soft(bits, reliab);
        nxdn_handle_facch3_udch2_soft(split_opts, split, &message, 1U);
        rc |= expect_int("facch3-entry-format", entry->data_header_format[0], split->data_header_format[0]);
        rc |= expect_int("facch3-entry-message-type", entry->NxdnElementsContent.MessageType,
                         split->NxdnElementsContent.MessageType);
        rc |=
            expect_int("facch3-entry-evidence", entry->nxdn_confirm_frame_evidence, split->nxdn_confirm_frame_evidence);
        free_fixture(opts, entry);
        free_fixture(split_opts, split);
    }
    return rc;
}

static int
test_facch3_udch2_split_block_storage_and_crc_gate(void) {
    struct nxdn_facch3_udch2_message message;
    uint8_t trellis0[96];
    uint8_t trellis1[96];
    uint8_t m_data0[12];
    uint8_t m_data1[12];
    static dsd_opts opts;
    static dsd_state state;
    int rc = 0;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&message, 0, sizeof(message));
    DSD_MEMSET(message.bits, 0xA5, sizeof(message.bits));
    DSD_MEMSET(message.bytes, 0x5A, sizeof(message.bytes));
    for (size_t i = 0U; i < sizeof(trellis0); i++) {
        trellis0[i] = (uint8_t)((i + 1U) & 1U);
        trellis1[i] = (uint8_t)(i & 1U);
    }
    write_bits_msb(trellis0, 2U, 6U, 0x10U);
    for (size_t i = 0U; i < sizeof(m_data0); i++) {
        m_data0[i] = (uint8_t)(0x20U + i);
        m_data1[i] = (uint8_t)(0x80U + i);
    }

    nxdn_store_facch3_udch2_block(&message, 1U, trellis1, m_data1);
    for (size_t i = 0U; i < 80U; i++) {
        rc |= expect_u8_at("facch3-split-first-half-untouched", i, message.bits[i], 0xA5U);
        rc |= expect_u8_at("facch3-split-second-half", i, message.bits[i + 80U], trellis1[i]);
    }
    for (size_t i = 0U; i < 12U; i++) {
        rc |= expect_u8_at("facch3-split-first-bytes-untouched", i, message.bytes[i], 0x5AU);
        rc |= expect_u8_at("facch3-split-second-bytes", i, message.bytes[i + 12U], m_data1[i]);
    }

    nxdn_store_facch3_udch2_block(&message, 0U, trellis0, m_data0);
    for (size_t i = 0U; i < 80U; i++) {
        rc |= expect_u8_at("facch3-split-first-half", i, message.bits[i], trellis0[i]);
        rc |= expect_u8_at("facch3-split-second-half-preserved", i, message.bits[i + 80U], trellis1[i]);
    }
    for (size_t i = 0U; i < 12U; i++) {
        rc |= expect_u8_at("facch3-split-first-bytes", i, message.bytes[i], m_data0[i]);
        rc |= expect_u8_at("facch3-split-second-bytes-preserved", i, message.bytes[i + 12U], m_data1[i]);
    }

    DSD_MEMSET(&state, 0, sizeof(state));
    message.crc[0] = message.check[0] = 0x111U;
    message.crc[1] = message.check[1] = 0x222U;
    nxdn_handle_facch3_udch2_soft(&opts, &state, &message, 1U);
    rc |= expect_u8_at("facch3-split-good-format", 0U, state.data_header_format[0], 1U);
    rc |= expect_u8_at("facch3-split-good-message-type", 0U, state.NxdnElementsContent.MessageType, 0x10U);

    state.data_header_format[0] = 9U;
    state.NxdnElementsContent.MessageType = 0x22U;
    message.check[1] = 0x223U;
    nxdn_handle_facch3_udch2_soft(&opts, &state, &message, 0U);
    rc |= expect_u8_at("udch2-split-bad-keeps-format", 0U, state.data_header_format[0], 9U);
    rc |= expect_u8_at("udch2-split-bad-keeps-message-type", 0U, state.NxdnElementsContent.MessageType, 0x22U);
    return rc;
}

/*
 * The 60 soft bits of an SCCH or SACCH field (NXDN TS 1-E Fig 4.5-1, TS 1-A §4.5.2) from its 32 bits, CRC included, and
 * four flush bits: the rate-1/2 K=5 code make_facch1_soft_bits() restates, the 12/5 puncture nxdn_depuncture_12_5_rel()
 * undoes (each 12 coded bits lose their 6th and 12th), then PERM_12_5.
 */
static void
encode_field_soft_bits(uint8_t bits[60], const uint8_t trellis[36]) {
    static const uint8_t PARITY[32] = {0, 1, 1, 0, 1, 0, 0, 1, 1, 0, 0, 1, 0, 1, 1, 0,
                                       1, 0, 0, 1, 0, 1, 1, 0, 0, 1, 1, 0, 1, 0, 0, 1};
    uint8_t coded[72];
    uint8_t deperm[60];

    unsigned int reg = 0U;
    for (size_t i = 0U; i < sizeof(coded); i += 2U) {
        reg = ((reg << 1U) | trellis[i >> 1U]) & 0x1FU;
        coded[i] = PARITY[reg & 0x19U];
        coded[i + 1U] = PARITY[reg & 0x17U];
    }

    size_t out = 0U;
    for (size_t i = 0U; i < sizeof(coded); i++) {
        const size_t k = i % 12U;
        if (k != 5U && k != 11U) {
            deperm[out++] = coded[i];
        }
    }

    for (size_t i = 0U; i < 60U; i++) {
        bits[i] = deperm[PERM_12_5[i]];
    }
}

/* The re-encoding a 0x48 reading's tie-break counts with (nxdn_conv_encode()): it is this file's own encoder
   (conv_encode()), and the decoder inverts it. Random inputs ending in four zero tail bits, of each field's length
   (SACCH 36, FACCH1 96, FACCH2 203 input bits): the coded bits are conv_encode()'s, and a hard decode of them from the
   start state chains back to the input bits. */
static int
test_nxdn_conv_encode_round_trips(void) {
    static const size_t lengths[3] = {36U, 96U, 203U};
    uint8_t in[203];
    uint8_t coded[406];
    uint8_t want[406];
    uint8_t out[26];
    uint32_t x = 0x2468ACE1U;
    int rc = 0;
    for (size_t t = 0U; t < 60U; t++) {
        const size_t n = lengths[t % 3U];
        for (size_t i = 0U; i < n; i++) {
            x = (x * 1664525U) + 1013904223U;
            in[i] = (uint8_t)(i + 4U < n ? (x >> 24U) & 1U : 0U);
        }
        nxdn_conv_encode(in, n, coded);
        conv_encode(in, n, want);
        rc |= expect_int("conv-encode-matches-the-test-encoder", memcmp(coded, want, 2U * n) == 0, 1);
        CNXDNConvolution_start();
        for (size_t i = 0U; i < n; i++) {
            CNXDNConvolution_decode((uint8_t)(coded[2U * i] << 1U), (uint8_t)(coded[(2U * i) + 1U] << 1U));
        }
        DSD_MEMSET(out, 0, sizeof(out));
        CNXDNConvolution_chainback(out, (unsigned int)(n - 4U));
        int same = 1;
        for (size_t i = 0U; i + 4U < n; i++) {
            same = same && ((out[i / 8U] >> (7U - (i % 8U))) & 1U) == in[i];
        }
        rc |= expect_int("conv-encode-decodes-back", same, 1);
    }
    return rc;
}

/* The changed-bit count of each field kind: 0 for a clean field the test encoders built, k after k of its sent bits
   are flipped (k = 1..3, far enough apart that the decode corrects them all). */
static int
test_sent_bits_changed_counts_flips(void) {
    static const size_t flips[3] = {7U, 61U, 130U};
    uint8_t reliab[348];
    uint8_t facch2_trellis[208];
    uint8_t facch2[348];
    uint8_t payload[80];
    uint8_t facch1[144];
    uint8_t sacch_trellis[36];
    uint8_t sacch[60];
    DSD_MEMSET(reliab, 255, sizeof(reliab));
    make_facch2_trellis(facch2_trellis, 0U, 9U, 8U);
    make_facch2_soft_bits(facch2, facch2_trellis, 0);
    for (size_t i = 0U; i < sizeof(payload); i++) {
        payload[i] = (uint8_t)(((i * 3U) + 1U) % 5U == 0U);
    }
    make_facch1_soft_bits(facch1, payload, 0);
    DSD_MEMSET(sacch_trellis, 0, sizeof(sacch_trellis));
    make_sacch2_trellis(sacch_trellis, 1U, 2U, 2U);
    write_bits_msb(sacch_trellis, 26U, 6U, crc6(sacch_trellis, 26));
    encode_field_soft_bits(sacch, sacch_trellis);
    int rc = 0;
    for (size_t k = 0U; k <= 3U; k++) {
        if (k > 0U) {
            facch2[flips[k - 1U]] ^= 1U;
            facch1[flips[k - 1U]] ^= 1U;
            sacch[(flips[k - 1U] * 7U) % 60U] ^= 1U;
        }
        nxdn_facch2_decode f2;
        nxdn_facch2_udch_decode_soft(facch2, reliab, &f2);
        const nxdn_facch1_decode f1 = nxdn_facch1_decode_soft(facch1, reliab);
        const nxdn_field_decode sc = nxdn_sacch_decode_soft(sacch, reliab);
        rc |= expect_int("facch2-decodes-through-flips", f2.crc == f2.check, 1);
        rc |= expect_int("facch1-decodes-through-flips", f1.crc == f1.check, 1);
        rc |= expect_int("sacch-decodes-through-flips", sc.crc == sc.check, 1);
        const nxdn_sent_bits_change c2 = nxdn_facch2_sent_bits_changed(&f2, facch2, reliab);
        const nxdn_sent_bits_change c1 = nxdn_facch1_sent_bits_changed(&f1, facch1, reliab);
        const nxdn_sent_bits_change cs = nxdn_sacch_sent_bits_changed(&sc, sacch, reliab);
        rc |= expect_int("facch2-changed-bits", (int)c2.bits, (int)k);
        rc |= expect_int("facch1-changed-bits", (int)c1.bits, (int)k);
        rc |= expect_int("sacch-changed-bits", (int)cs.bits, (int)k);
        rc |= expect_int("facch2-changed-weight", (int)c2.weight, (int)(255U * k));
        rc |= expect_int("facch1-changed-weight", (int)c1.weight, (int)(255U * k));
        rc |= expect_int("sacch-changed-weight", (int)cs.weight, (int)(255U * k));
        rc |= expect_int("facch2-total-weight", (int)c2.total, 255 * 348);
        rc |= expect_int("facch1-total-weight", (int)c1.total, 255 * 144);
        rc |= expect_int("sacch-total-weight", (int)cs.total, 255 * 60);
    }
    /* A flipped bit received erased (reliability 0) still counts as changed, but weighs nothing, and takes nothing
       from the evidence of the others. */
    reliab[flips[0]] = 0U;
    nxdn_facch2_decode f2;
    nxdn_facch2_udch_decode_soft(facch2, reliab, &f2);
    const nxdn_sent_bits_change erased = nxdn_facch2_sent_bits_changed(&f2, facch2, reliab);
    rc |= expect_int("erased-flip-counts", (int)erased.bits, 3);
    rc |= expect_int("erased-flip-weighs-nothing", (int)erased.weight, 255 * 2);
    rc |= expect_int("erased-flip-total", (int)erased.total, 255 * 347);
    return rc;
}

/* When both readings check, the one whose decodes changed the smaller share of their sent bits; a tie, FACCH2. */
static int
test_lich48_pick_compares_shares(void) {
    /* Every sent bit received at full reliability: the weighted shares are the counted ones. */
    static const struct {
        const char* tag;
        uint32_t facch2_bits;
        uint32_t facch2_sent;
        uint32_t dcr_bits;
        uint32_t dcr_sent;
        nxdn_lich48_reading want;
    } cases[] = {
        {"pick-both-clean-tie", 0U, 348U, 0U, 144U, NXDN_LICH48_FACCH2},
        {"pick-equal-shares-tie", 6U, 348U, 3U, 174U, NXDN_LICH48_FACCH2},
        {"pick-dcr-smaller-share", 6U, 348U, 2U, 174U, NXDN_LICH48_DCR},
        {"pick-facch2-smaller-share", 1U, 348U, 1U, 204U, NXDN_LICH48_FACCH2},
        {"pick-clean-dcr", 37U, 348U, 0U, 348U, NXDN_LICH48_DCR},
        {"pick-clean-facch2", 0U, 348U, 30U, 144U, NXDN_LICH48_FACCH2},
        /* No reliability on any sent bit: no evidence, which cannot beat any; two such tie. */
        {"pick-no-evidence-both", 0U, 0U, 0U, 0U, NXDN_LICH48_FACCH2},
        {"pick-no-facch2-evidence", 0U, 0U, 20U, 144U, NXDN_LICH48_DCR},
        {"pick-no-dcr-evidence", 30U, 348U, 0U, 0U, NXDN_LICH48_FACCH2},
        /* The products need 64 bits: 190 * 255 * 348 * 255 = 4299453000 passes 2^32. */
        {"pick-64-bit-products", 190U, 348U, 189U, 348U, NXDN_LICH48_DCR},
    };

    int rc = 0;
    for (size_t i = 0U; i < sizeof(cases) / sizeof(cases[0]); i++) {
        const nxdn_sent_bits_change facch2 = {
            cases[i].facch2_bits,
            255U * cases[i].facch2_bits,
            255U * cases[i].facch2_sent,
        };
        const nxdn_sent_bits_change dcr = {cases[i].dcr_bits, 255U * cases[i].dcr_bits, 255U * cases[i].dcr_sent};
        rc |= expect_int(cases[i].tag, (int)nxdn_lich48_pick(facch2, dcr), (int)cases[i].want);
    }
    return rc;
}

/* A clean DCR 0x48 frame whose 348 bits also decode to a FACCH2 that passes its CRC-15: SACCH2 (first block, part 2,
   message type 2) in bits 0-59 and two PICH/TCH halves carrying the elements 3200003D800015000100. */
static void
make_dcr_false_facch2_field(uint8_t field[348]) {
    static const uint8_t tch_bytes[10] = {0x32U, 0x00U, 0x00U, 0x3DU, 0x80U, 0x00U, 0x15U, 0x00U, 0x01U, 0x00U};
    uint8_t sacch2[36];
    uint8_t tch[80];
    DSD_MEMSET(sacch2, 0, sizeof(sacch2));
    make_sacch2_trellis(sacch2, 1U, 2U, 2U);
    write_bits_msb(sacch2, 26U, 6U, crc6(sacch2, 26));
    encode_field_soft_bits(field, sacch2);
    for (size_t i = 0U; i < sizeof(tch); i++) {
        tch[i] = (uint8_t)((tch_bytes[i / 8U] >> (7U - (i % 8U))) & 1U);
    }
    make_facch1_soft_bits(&field[60], tch, 0);
    make_facch1_soft_bits(&field[204], tch, 0);
}

/* A FACCH2 field (elements 28adc0f85d436e6fdaf0c95992181f8199237f8402d8f9) whose first PICH/TCH half, read from the
   same bits, passes its CRC-12 by chance. */
static void
make_facch2_chance_tch_field(uint8_t field[348]) {
    static const char hex[] = "28adc0f85d436e6fdaf0c95992181f8199237f8402d8f9";
    uint8_t elements[184];
    hex_to_bits(hex, elements, sizeof(elements));
    make_facch2_soft_bits(field, elements, 0);
}

static nxdn_lich48_reading
resolve_overlapping_field(const uint8_t field[348], const uint8_t reliab[348]) {
    const nxdn_lich48_fields fields = {
        .facch2_bits = field,
        .facch2_reliab = reliab,
        .sacch2_bits = field,
        .sacch2_reliab = reliab,
        .tch_bits = {&field[60], &field[204]},
        .tch_reliab = {&reliab[60], &reliab[204]},
    };
    return nxdn_lich48_resolve(&fields, &g_lich48_probe);
}

/* A 0x48 frame whose FACCH2 and a PICH/TCH half both check: one passed by chance, and the reading is the one whose
   decode changed the smaller share of its sent bits. The clean DCR frame with a false FACCH2 (37 of 348 changed
   against 0 of 348) reads DCR, also with three sent bits flipped; the clean FACCH2 frame with a chance PICH/TCH half
   reads FACCH2, also with three sent bits flipped. */
static int
test_lich48_both_readings_check(void) {
    static const size_t noise[3] = {17U, 151U, 290U};
    uint8_t field[348];
    uint8_t reliab[348];
    DSD_MEMSET(reliab, 255, sizeof(reliab));
    int rc = 0;

    make_dcr_false_facch2_field(field);
    /* The same field NXDN_LICH48_FRAMES builds with its own encoders. */
    uint8_t want[348];
    hex_to_bits("8e6290e7009c651110ac4329840a44149a4c228a0728c488956110ac4329840a44149a4c228a0728c488956", want,
                sizeof(want));
    rc |= expect_int("dcr-false-facch2-field", memcmp(field, want, sizeof(want)) == 0, 1);
    rc |= expect_int("dcr-false-facch2-reads-dcr", (int)resolve_overlapping_field(field, reliab), NXDN_LICH48_DCR);
    const nxdn_lich48_probe* const p = &g_lich48_probe;
    rc |= expect_int("dcr-false-facch2-crc15-passes", p->facch2.crc == p->facch2.check, 1);
    rc |= expect_int("dcr-false-facch2-tch-a", p->tch[0].crc == p->tch[0].check, 1);
    rc |= expect_int("dcr-false-facch2-tch-b", p->tch[1].crc == p->tch[1].check, 1);
    rc |= expect_int("dcr-false-facch2-sacch2", p->sacch2.crc == p->sacch2.check, 1);
    rc |=
        expect_int("dcr-false-facch2-changed", (int)nxdn_facch2_sent_bits_changed(&p->facch2, field, reliab).bits, 37);
    rc |= expect_int("dcr-false-facch2-tch-unchanged",
                     (int)nxdn_facch1_sent_bits_changed(&p->tch[0], &field[60], &reliab[60]).bits, 0);
    for (size_t i = 0U; i < 3U; i++) {
        field[noise[i]] ^= 1U;
    }
    rc |= expect_int("dcr-with-noise-reads-dcr", (int)resolve_overlapping_field(field, reliab), NXDN_LICH48_DCR);

    make_facch2_chance_tch_field(field);
    rc |=
        expect_int("facch2-chance-tch-reads-facch2", (int)resolve_overlapping_field(field, reliab), NXDN_LICH48_FACCH2);
    rc |= expect_int("facch2-chance-tch-facch2-passes", p->facch2.crc == p->facch2.check, 1);
    rc |= expect_int("facch2-chance-tch-a-passes", p->tch[0].crc == p->tch[0].check, 1);
    rc |= expect_int("facch2-chance-tch-facch2-unchanged",
                     (int)nxdn_facch2_sent_bits_changed(&p->facch2, field, reliab).bits, 0);
    for (size_t i = 0U; i < 3U; i++) {
        field[noise[i]] ^= 1U;
    }
    rc |=
        expect_int("facch2-with-noise-reads-facch2", (int)resolve_overlapping_field(field, reliab), NXDN_LICH48_FACCH2);

    /* Both readings check, decided by the shares: the chance-half FACCH2 frame with sent bits 0, 13 and 204-231
       flipped. The FACCH2, half A and the SACCH2 pass, half B fails; the FACCH2 changed 30 of 348 bits, DCR 19 of its
       204 (half A's 144 and the SACCH2's 60): FACCH2. */
    make_facch2_chance_tch_field(field);
    field[0] ^= 1U;
    field[13] ^= 1U;
    for (size_t i = 204U; i <= 231U; i++) {
        field[i] ^= 1U;
    }
    const nxdn_lich48_reading shares = resolve_overlapping_field(field, reliab);
    rc |= expect_int("shares-facch2-passes", p->facch2.crc == p->facch2.check, 1);
    rc |= expect_int("shares-tch-a-passes", p->tch[0].crc == p->tch[0].check, 1);
    rc |= expect_int("shares-tch-b-fails", p->tch[1].crc == p->tch[1].check, 0);
    rc |= expect_int("shares-sacch2-passes", p->sacch2.crc == p->sacch2.check, 1);
    rc |= expect_int("shares-facch2-changed", (int)nxdn_facch2_sent_bits_changed(&p->facch2, field, reliab).bits, 30);
    rc |= expect_int("shares-dcr-changed",
                     (int)(nxdn_facch1_sent_bits_changed(&p->tch[0], &field[60], &reliab[60]).bits
                           + nxdn_sacch_sent_bits_changed(&p->sacch2, field, reliab).bits),
                     19);
    rc |= expect_int("shares-read-facch2", (int)shares, NXDN_LICH48_FACCH2);
    rc |= expect_int("shares-tch-a-soft", p->tch[0].soft_checked, 1);
    rc |= expect_int("shares-sacch2-soft", p->sacch2.soft_checked, 1);

    /* The same frame with the DCR fields' reliabilities lowered, each reading weighed by its own: the SACCH2's 60 at
       128 makes DCR's share 3956/44400 against the FACCH2's 7396/81120 (DCR); TCH A's 144 at 200 instead makes it
       4185/44100 against 7650/80820 (FACCH2). Counted without the DCR side's reliabilities, each would read the
       other. */
    for (int variant = 0; variant < 2; variant++) {
        for (size_t i = 0U; i < 348U; i++) {
            reliab[i] = 255U;
        }
        if (variant == 0) {
            DSD_MEMSET(reliab, 128, 60U);
        } else {
            DSD_MEMSET(&reliab[60], 200, 144U);
        }
        const nxdn_lich48_reading weighed = resolve_overlapping_field(field, reliab);
        const char* const tag = variant == 0 ? "sacch2-at-128" : "tch-a-at-200";
        rc |= expect_int(tag, p->facch2.crc == p->facch2.check, 1);
        rc |= expect_int(tag, p->tch[0].soft_checked, 1);
        rc |= expect_int(tag, p->tch[1].crc == p->tch[1].check, 0);
        rc |= expect_int(tag, p->sacch2.soft_checked, 1);
        rc |= expect_int(tag, (int)weighed, variant == 0 ? NXDN_LICH48_DCR : NXDN_LICH48_FACCH2);
    }
    DSD_MEMSET(reliab, 255, sizeof(reliab));
    return rc;
}

/* Only DCR fields that checked on their soft decode contest a checked FACCH2; a hard-decision retry reads raw bits
   without their reliabilities. */
static int
test_lich48_soft_checked_fields_contest(void) {
    uint8_t elements[184];
    uint8_t field[348];
    uint8_t reliab[348];
    int rc = 0;
    const nxdn_lich48_probe* const p = &g_lich48_probe;

    /* The TX_REL of test_lich48_erased_bits_decide_nothing() received at full reliability: the FACCH2 checks, TCH A
       and the SACCH2 fail, TCH B checks on its soft decode. TCH B contests, and its share (12 changed bits of 144,
       3060/36720) is smaller than the FACCH2's (30 of 348, 7650/88740): DCR, by the rule. Only passing DCR fields
       enter the comparison: counting the failed TCH A or the failed SACCH2 in it, or leaving TCH B out, would read
       FACCH2. */
    DSD_MEMSET(elements, 0, sizeof(elements));
    write_bits_msb(elements, 2U, 6U, 9U);
    write_bits_msb(elements, 10U, 6U, 0x08U);
    write_bits_msb(elements, 32U, 16U, 9824U);
    write_bits_msb(elements, 48U, 16U, 21U);
    make_facch2_soft_bits(field, elements, 0);
    DSD_MEMSET(reliab, 255, sizeof(reliab));
    for (size_t dibit = 34U; dibit <= 63U; dibit++) {
        field[(2U * dibit) + 1U] ^= 1U;
    }
    const nxdn_lich48_reading full = resolve_overlapping_field(field, reliab);
    rc |= expect_int("full-tx-rel-facch2-passes", p->facch2.crc == p->facch2.check, 1);
    rc |= expect_int("full-tx-rel-tch-a-fails", p->tch[0].crc == p->tch[0].check, 0);
    rc |= expect_int("full-tx-rel-tch-b-soft", p->tch[1].soft_checked, 1);
    rc |= expect_int("full-tx-rel-sacch2-fails", p->sacch2.crc == p->sacch2.check, 0);
    rc |= expect_int("full-tx-rel-reads-dcr", (int)full, NXDN_LICH48_DCR);

    /* A half that checks only on its hard retry, against a failed FACCH2, still reads DCR. The clean DCR frame of
       make_dcr_false_facch2_field() with TCH A's bit 115 flipped at full reliability and the rest of TCH A at 34 (its
       soft decode follows the flip and fails; the hard retry corrects it), and TCH B's bits 204 + 12k (k = 0-11)
       flipped. */
    make_dcr_false_facch2_field(field);
    DSD_MEMSET(reliab, 255, sizeof(reliab));
    DSD_MEMSET(&reliab[60], 34, 144U);
    field[115] ^= 1U;
    reliab[115] = 255U;
    for (size_t k = 0U; k < 12U; k++) {
        field[204U + (12U * k)] ^= 1U;
    }
    const nxdn_lich48_reading retry = resolve_overlapping_field(field, reliab);
    rc |= expect_int("retry-half-facch2-fails", p->facch2.crc == p->facch2.check, 0);
    rc |= expect_int("retry-half-tch-a-passes", p->tch[0].crc == p->tch[0].check, 1);
    rc |= expect_int("retry-half-tch-a-not-soft", p->tch[0].soft_checked, 0);
    rc |= expect_int("retry-half-tch-b-fails", p->tch[1].crc == p->tch[1].check, 0);
    rc |= expect_int("retry-half-reads-dcr", (int)retry, NXDN_LICH48_DCR);

    /* Soft-checked halves still contest: the clean DCR frame with a false FACCH2 reads DCR. */
    make_dcr_false_facch2_field(field);
    DSD_MEMSET(reliab, 255, sizeof(reliab));
    const nxdn_lich48_reading clean = resolve_overlapping_field(field, reliab);
    rc |= expect_int("clean-dcr-soft-halves", p->tch[0].soft_checked && p->tch[1].soft_checked, 1);
    rc |= expect_int("clean-dcr-reads-dcr", (int)clean, NXDN_LICH48_DCR);
    return rc;
}

/* An erased bit (received with reliability 0) decides nothing. A TX_REL FACCH2 (RAN 9, source 9824, destination 21,
   the rest zero) with the low bit of field dibits 34-63 flipped and erased decodes as sent, and its second PICH/TCH
   half passes its CRC-12 by chance: the FACCH2 departs from its received bits only where they were erased (30 bits,
   no weight), half B from 12 of its 144 received at full reliability: FACCH2, the release read. Counted without the
   reliabilities, 30/348 against 12/144 read DCR. */
static int
test_lich48_erased_bits_decide_nothing(void) {
    uint8_t elements[184];
    uint8_t field[348];
    uint8_t reliab[348];
    DSD_MEMSET(elements, 0, sizeof(elements));
    write_bits_msb(elements, 2U, 6U, 9U);     /* RAN 9 */
    write_bits_msb(elements, 10U, 6U, 0x08U); /* TX_REL */
    write_bits_msb(elements, 32U, 16U, 9824U);
    write_bits_msb(elements, 48U, 16U, 21U);
    make_facch2_soft_bits(field, elements, 0);
    DSD_MEMSET(reliab, 255, sizeof(reliab));
    for (size_t dibit = 34U; dibit <= 63U; dibit++) {
        field[(2U * dibit) + 1U] ^= 1U;
        reliab[(2U * dibit) + 1U] = 0U;
    }
    int rc = 0;
    const nxdn_lich48_reading tx_rel = resolve_overlapping_field(field, reliab);
    const nxdn_lich48_probe* const p = &g_lich48_probe;
    rc |= expect_int("erased-tx-rel-facch2-passes", p->facch2.crc == p->facch2.check, 1);
    rc |= expect_int("erased-tx-rel-decodes-as-sent", memcmp(p->facch2.trellis, elements, 184U) == 0, 1);
    rc |= expect_int("erased-tx-rel-tch-a-fails", p->tch[0].crc == p->tch[0].check, 0);
    rc |= expect_int("erased-tx-rel-tch-b-passes", p->tch[1].crc == p->tch[1].check, 1);
    const nxdn_sent_bits_change f = nxdn_facch2_sent_bits_changed(&p->facch2, field, reliab);
    const nxdn_sent_bits_change b = nxdn_facch1_sent_bits_changed(&p->tch[1], &field[204], &reliab[204]);
    rc |= expect_int("erased-tx-rel-facch2-changed", (int)f.bits, 30);
    rc |= expect_int("erased-tx-rel-facch2-weight", (int)f.weight, 0);
    rc |= expect_int("erased-tx-rel-tch-b-changed", (int)b.bits, 12);
    rc |= expect_int("erased-tx-rel-reads-facch2", (int)tx_rel, NXDN_LICH48_FACCH2);

    /* The mirror: the clean DCR frame with a false FACCH2 (37 of 348 changed), 19 of the bits the FACCH2 departs from
       flipped to its values and erased (positions from a seeded search for ones that leave every decode as it was).
       The FACCH2 now departs from 18 received bits, DCR from the 19 erased ones. Counted, 18/348 against 19/348 read
       FACCH2; weighed, DCR departs only where it was erased: DCR. */
    static const uint16_t mirror_bits[19] = {
        8U, 10U, 44U, 72U, 75U, 93U, 115U, 169U, 186U, 201U, 236U, 263U, 276U, 281U, 307U, 311U, 324U, 337U, 340U,
    };
    make_dcr_false_facch2_field(field);
    DSD_MEMSET(reliab, 255, sizeof(reliab));
    (void)resolve_overlapping_field(field, reliab);
    static nxdn_lich48_probe clean;
    clean = g_lich48_probe;
    for (size_t i = 0U; i < 19U; i++) {
        field[mirror_bits[i]] ^= 1U;
        reliab[mirror_bits[i]] = 0U;
    }
    const nxdn_lich48_reading mirror = resolve_overlapping_field(field, reliab);
    rc |= expect_int("mirror-facch2-passes", p->facch2.crc == p->facch2.check, 1);
    rc |= expect_int("mirror-decodes-as-clean",
                     memcmp(&p->facch2, &clean.facch2, sizeof(clean.facch2)) == 0
                         && memcmp(p->tch, clean.tch, sizeof(clean.tch)) == 0
                         && memcmp(&p->sacch2, &clean.sacch2, sizeof(clean.sacch2)) == 0,
                     1);
    rc |= expect_int("mirror-tch-a-passes", p->tch[0].crc == p->tch[0].check, 1);
    rc |= expect_int("mirror-tch-b-passes", p->tch[1].crc == p->tch[1].check, 1);
    rc |= expect_int("mirror-sacch2-passes", p->sacch2.crc == p->sacch2.check, 1);
    const uint32_t dcr_bits = nxdn_facch1_sent_bits_changed(&p->tch[0], &field[60], &reliab[60]).bits
                              + nxdn_facch1_sent_bits_changed(&p->tch[1], &field[204], &reliab[204]).bits
                              + nxdn_sacch_sent_bits_changed(&p->sacch2, field, reliab).bits;
    rc |= expect_int("mirror-facch2-changed", (int)nxdn_facch2_sent_bits_changed(&p->facch2, field, reliab).bits, 18);
    rc |= expect_int("mirror-dcr-changed", (int)dcr_bits, 19);
    rc |= expect_int("mirror-reads-dcr", (int)mirror, NXDN_LICH48_DCR);
    return rc;
}

/* The 60 soft bits of an SCCH carrying @p payload's 25 bits: CRC-7 over them where the decoder reads its check (bits
 * 25-31), its last bit flipped when @p corrupt_crc (encode_field_soft_bits()). */
static void
make_scch_soft_bits(uint8_t bits[60], const uint8_t payload[25], int corrupt_crc) {
    uint8_t trellis[36];

    DSD_MEMSET(trellis, 0, sizeof(trellis));
    for (size_t i = 0U; i < 25U; i++) {
        trellis[i] = (uint8_t)(payload[i] & 1U);
    }
    uint8_t crc = crc7_scch(trellis, 25);
    if (corrupt_crc) {
        crc ^= 1U;
    }
    write_bits_msb(trellis, 25U, 7U, crc);
    encode_field_soft_bits(bits, trellis);
}

/* The 60 soft bits of a SACCH carrying @p sacch's 26 bits (structure, RAN, 18 element bits), its CRC-6 at bits 26-31
 * (encode_field_soft_bits()). */
static void
make_sacch_soft_bits(uint8_t bits[60], const uint8_t sacch[26]) {
    uint8_t trellis[36];
    DSD_MEMSET(trellis, 0, sizeof(trellis));
    DSD_MEMCPY(trellis, sacch, 26U);
    write_bits_msb(trellis, 26U, 6U, crc6(trellis, 26));
    encode_field_soft_bits(bits, trellis);
}

/*
 * A scrambled Type-D call's register is loaded from the key at each superframe's first SCCH and runs on across its four
 * frames (NXDN TS 1-F §16.4.2, Fig 16.4-1). Only an SCCH whose CRC-7 passed may say where in the superframe the frame
 * is: a damaged one that reads as the first (Structure 11) records no position. A verified one records its frame's
 * position, which the frame applies once its signalling chose the cipher and key (nxdn_frame()); the channel decoder
 * itself never touches the register. The placement the frame applies (nxdn_prepare_sacch_payload_seed()) puts the
 * register at the frame's start: the third frame two frames (eight VCH slots) on from the key.
 */
static int
test_scch_crc_gates_scrambler_reload(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    uint8_t payload[25];
    uint8_t bits[60];
    uint8_t reliab[60];
    int rc = 0;
    const unsigned long long key = 0x5A5AULL;

    DSD_MEMSET(reliab, 255, sizeof(reliab));
    DSD_MEMSET(payload, 0, sizeof(payload));
    payload[0] = 1U; /* Structure 11: INFO1, the superframe's first SCCH */
    payload[1] = 1U;
    write_bits_msb(payload, 3U, 5U, 2U);
    write_bits_msb(payload, 8U, 5U, 3U);

    for (int corrupt = 1; corrupt >= 0; corrupt--) {
        if (alloc_fixture(&opts, &state) != 0) {
            return 1;
        }
        state->R = key;
        state->nxdn_cipher_type = 1U;
        state->nxdn_payload_mi = 0x1234ULL; /* partway through the superframe */
        make_scch_soft_bits(bits, payload, corrupt);
        const nxdn_channel_result result = nxdn_deperm_scch_soft(opts, state, bits, reliab, 1U);
        rc |= expect_int(corrupt ? "scch-bad-crc-no-position" : "scch-good-crc-first-frame", result.seed_part,
                         corrupt ? 0 : 1);
        rc |= expect_int("scch-decoder-leaves-register", state->nxdn_payload_mi == 0x1234ULL ? 1 : 0, 1);
        free_fixture(opts, state);
    }

    /* A verified third SCCH (Structure 01, 3/4). */
    payload[0] = 0U;
    payload[1] = 1U;
    if (alloc_fixture(&opts, &state) != 0) {
        return 1;
    }
    state->R = key;
    state->nxdn_cipher_type = 1U;
    state->nxdn_payload_mi = 0x1234ULL;
    make_scch_soft_bits(bits, payload, 0);
    const nxdn_channel_result third = nxdn_deperm_scch_soft(opts, state, bits, reliab, 1U);
    rc |= expect_int("scch-good-crc-third-frame", third.seed_part, 3);
    nxdn_prepare_sacch_payload_seed(state, third.seed_part - 1);
    rc |= expect_int("scch-placement-two-frames-on",
                     state->nxdn_payload_mi == advance_nxdn_lfsr_seed(key, 2 * 4) ? 1 : 0, 1);
    free_fixture(opts, state);
    return rc;
}

/* One SCCH of test_scch_undefined_content_confirms_nothing(): its fields (NXDN TS 1-E §6.5) and whether TS 1-E defines
   that content. */
typedef struct {
    const char* tag;
    uint16_t id;       /* bits 13-23 */
    uint16_t site;     /* a site ID message: Site Type (2) and Site Code (8) over bits 3-12, else 0xFFFF */
    uint8_t structure; /* INFO4 0, INFO3 1, INFO2 2, INFO1 3 */
    uint8_t bits_3_7;  /* Repeater in Use / Go to / Free Repeater 1; Site Type in bits 3-4 */
    uint8_t bits_8_12; /* Home Repeater / Prefix, Free Repeater 2 or Pass Character; Site Code low bits */
    uint8_t bit_24;    /* G/U or Spare */
    uint8_t valid;
    uint8_t inbound; /* decoded as an inbound SCCH (the rest outbound) */
} scch_content_case;

static const scch_content_case k_scch_content_cases[] = {
    {"scch-reserved-prefix-confirms-nothing", 1234U, 0xFFFFU, 1U, 2U, 31U, 0U, 0U, 0U},
    {"scch-valid-confirms", 1234U, 0xFFFFU, 1U, 2U, 3U, 0U, 1U, 0U},
    {"scch-spare-info1-confirms", 0U, 0xFFFFU, 3U, 0U, 0U, 1U, 1U, 0U},
    {"scch-spare-info3-confirms", 1234U, 0xFFFFU, 1U, 2U, 3U, 1U, 1U, 0U},
    {"scch-site-code-0-confirms-nothing", 2041U, (1U << 8) | 0U, 0U, 0U, 0U, 0U, 0U, 0U},
    {"scch-site-code-251-confirms-nothing", 2041U, (1U << 8) | 251U, 0U, 0U, 0U, 0U, 0U, 0U},
    {"scch-site-type-00-confirms-nothing", 2041U, (0U << 8) | 17U, 0U, 0U, 0U, 0U, 0U, 0U},
    {"scch-site-id-confirms", 2041U, (1U << 8) | 17U, 0U, 0U, 0U, 0U, 1U, 0U},
    {"scch-info1-free-repeater-1-31-confirms-nothing", 0U, 0xFFFFU, 3U, 31U, 3U, 0U, 0U, 0U},
    {"scch-info1-free-repeater-2-31-confirms-nothing", 0U, 0xFFFFU, 3U, 2U, 31U, 0U, 0U, 0U},
    {"scch-info1-confirms", 0U, 0xFFFFU, 3U, 2U, 3U, 0U, 1U, 0U},
    {"scch-free-repeater-31-confirms-nothing", 2044U, 0xFFFFU, 0U, 31U, 3U, 0U, 0U, 0U},
    {"scch-info3-free-repeater-31-confirms-nothing", 1234U, 0xFFFFU, 1U, 31U, 3U, 0U, 0U, 0U},
    {"scch-info3-idle-code-confirms-nothing", 2046U, 0xFFFFU, 1U, 2U, 3U, 0U, 0U, 0U},
    {"scch-info3-all-units-confirms-nothing", 2047U, 0xFFFFU, 1U, 2U, 3U, 0U, 0U, 0U},
    {"scch-info2-reserved-id-confirms-nothing", 2001U, 0xFFFFU, 2U, 5U, 3U, 0U, 0U, 0U},
    {"scch-info4-reserved-id-confirms-nothing", 2040U, 0xFFFFU, 0U, 5U, 3U, 1U, 0U, 0U},
    {"scch-info2-id-31-confirms", 31U, 0xFFFFU, 2U, 5U, 3U, 0U, 1U, 0U},
    {"scch-info4-all-group-confirms", 2047U, 0xFFFFU, 0U, 5U, 3U, 0U, 1U, 0U},
    {"scch-info2-special-id-nonzero-prefix-confirms-nothing", 2043U, 0xFFFFU, 2U, 5U, 6U, 0U, 0U, 0U},
    {"scch-info4-special-id-nonzero-prefix-confirms-nothing", 2042U, 0xFFFFU, 0U, 5U, 6U, 0U, 0U, 0U},
    {"scch-info4-special-id-prefix-0-confirms", 2043U, 0xFFFFU, 0U, 5U, 0U, 0U, 1U, 0U},
    {"scch-inbound-info1-repeater-in-use-0-confirms-nothing", 0U, 0xFFFFU, 3U, 0U, 31U, 0U, 0U, 1U},
    {"scch-inbound-info1-repeater-in-use-31-confirms-nothing", 0U, 0xFFFFU, 3U, 31U, 31U, 0U, 0U, 1U},
    {"scch-inbound-info1-confirms", 0U, 0xFFFFU, 3U, 2U, 31U, 0U, 1U, 1U},
    {"scch-inbound-info3-repeater-in-use-0-confirms-nothing", 1234U, 0xFFFFU, 1U, 0U, 3U, 0U, 0U, 1U},
    {"scch-inbound-info3-confirms", 1234U, 0xFFFFU, 1U, 2U, 3U, 0U, 1U, 1U},
    {"scch-inbound-info4-repeater-in-use-0-confirms-nothing", 1234U, 0xFFFFU, 0U, 0U, 3U, 0U, 0U, 1U},
    {"scch-inbound-info2-repeater-in-use-0-confirms-nothing", 1234U, 0xFFFFU, 2U, 0U, 3U, 0U, 0U, 1U},
    {"scch-inbound-info4-eot-confirms", 1234U, 0xFFFFU, 0U, 31U, 3U, 0U, 1U, 1U},
    {"scch-inbound-info2-eot-confirms", 1234U, 0xFFFFU, 2U, 31U, 3U, 0U, 1U, 1U},
};

static void
make_scch_content_case(uint8_t payload[25], const scch_content_case* c) {
    DSD_MEMSET(payload, 0, 25U);
    write_bits_msb(payload, 0U, 2U, c->structure);
    if (c->site != 0xFFFFU) {
        write_bits_msb(payload, 3U, 2U, (uint32_t)(c->site >> 8));
        write_bits_msb(payload, 5U, 8U, (uint32_t)(c->site & 0xFFU));
    } else {
        write_bits_msb(payload, 3U, 5U, c->bits_3_7);
        write_bits_msb(payload, 8U, 5U, c->bits_8_12);
    }
    write_bits_msb(payload, 13U, 11U, c->id);
    payload[24] = c->bit_24;
}

/*
 * An outbound SCCH whose content NXDN TS 1-E does not define passes its CRC-7 but is no evidence of a transmission
 * (Table 9.1-1: a reserved value is not valid): frames of them alone never confirm one. The cases: the reserved prefix
 * 31 (Table 6.6-4); an inbound INFO1 or INFO3 whose Repeater in Use is 0 or 31 (Table 6.6-9); a site ID message's reserved Site Type 00 or Site Code 0, 251
 * (§6.6.4, §6.6.5); a reserved Free Repeater 31 (Table 6.6-8) in an INFO1, an INFO3 or the free repeater message; an
 * INFO3 sender naming a status code or All Units; a reserved ID 2001-2040 (Tables 6.6-5, 6.6-6); the special IDs 2042
 * and 2043 under a prefix other than 0 (§6.6.7, §6.6.8). Valid SCCHs confirm, an INFO1 with its Spare bit set included
 * (a receiver ignores a Spare bit; D2 refuses only its call option),
 * among them an INFO3 with its Spare bit set, which a receiver ignores, and the standard ID 31.
 */
static int
test_scch_undefined_content_confirms_nothing(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    uint8_t payload[25];
    uint8_t bits[60];
    uint8_t reliab[60];
    int rc = 0;
    DSD_MEMSET(reliab, 255, sizeof(reliab));
    for (size_t k = 0; k < sizeof(k_scch_content_cases) / sizeof(k_scch_content_cases[0]); k++) {
        const scch_content_case* c = &k_scch_content_cases[k];
        make_scch_content_case(payload, c);
        if (alloc_fixture(&opts, &state) != 0) {
            return 1;
        }
        state->synctype = DSD_SYNC_NXDN_POS;
        nxdn_confirm_reset(state);
        make_scch_soft_bits(bits, payload, 0);
        for (uint32_t frame = 0U; frame < 3U; frame++) {
            nxdn_confirm_note_frame_start(state, 1000U + (frame * 192U), frame == 0U ? 1 : 0, 0);
            nxdn_confirm_begin_frame(state);
            (void)nxdn_deperm_scch_soft(opts, state, bits, reliab, c->inbound ? 0U : 1U);
            nxdn_confirm_end_frame(opts, state);
        }
        rc |= expect_int(c->tag, nxdn_confirm_is_confirmed(state), (int)c->valid);
        free_fixture(opts, state);
    }
    return rc;
}

/*
 * An SCCH handed over with no frame decoding (nxdn_deperm_scch_soft(), dsd_state::nxdn_frame_channel NONE) leaves the
 * carrier's Type-D layout evidence (dsd_nxdn_type_d_layout_fresh()) only as the frame does (nxdn_decode_frame_channels(),
 * issue #903): of defined content, on a confirmed transmission. A reserved-prefix SCCH that passes its CRC-7 leaves none,
 * before the transmission is confirmed or after; one of defined content leaves it once the transmission is confirmed,
 * and not before.
 */
static int
test_standalone_scch_layout_evidence_is_gated(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    uint8_t payload[25];
    uint8_t bits[60];
    uint8_t reliab[60];
    int rc = 0;
    DSD_MEMSET(reliab, 255, sizeof(reliab));
    const scch_content_case* reserved = &k_scch_content_cases[0];
    const scch_content_case* valid = &k_scch_content_cases[1];
    for (int confirmed = 0; confirmed < 2; confirmed++) {
        for (int defined = 0; defined < 2; defined++) {
            if (alloc_fixture(&opts, &state) != 0) {
                return 1;
            }
            state->synctype = DSD_SYNC_NXDN_POS;
            nxdn_confirm_reset(state);
            if (confirmed) {
                make_scch_content_case(payload, valid);
                make_scch_soft_bits(bits, payload, 0);
                for (uint32_t frame = 0U; frame < 3U; frame++) {
                    nxdn_confirm_note_frame_start(state, 1000U + (frame * 192U), frame == 0U ? 1 : 0, 0);
                    nxdn_confirm_begin_frame(state);
                    (void)nxdn_deperm_scch_soft(opts, state, bits, reliab, 1U);
                    nxdn_confirm_end_frame(opts, state);
                }
                rc |= expect_int("standalone-scch-confirmed", nxdn_confirm_is_confirmed(state), 1);
                state->nxdn_location_category[0] = '\0'; // what the confirming SCCHs left is not this case's
            }
            make_scch_content_case(payload, defined ? valid : reserved);
            make_scch_soft_bits(bits, payload, 0);
            (void)nxdn_deperm_scch_soft(opts, state, bits, reliab, 1U);
            rc |= expect_int(defined ? "standalone-scch-defined-layout" : "standalone-scch-reserved-prefix-no-layout",
                             dsd_nxdn_type_d_layout_fresh(state), confirmed && defined);
            free_fixture(opts, state);
        }
    }
    return rc;
}

/* A VCALL (message type 0x01) of call type @p call_type and Voice Call Option @p voice_call_option, its other fields as
 * make_vcall_elements() writes them. */
static void
make_typed_vcall_elements(uint8_t bits[96], uint8_t call_type, uint8_t voice_call_option, uint16_t source,
                          uint16_t destination, uint8_t cipher, uint8_t key_id) {
    DSD_MEMSET(bits, 0, 96U);
    write_bits_msb(bits, 2U, 6U, 0x01U);
    write_bits_msb(bits, 16U, 3U, call_type);
    write_bits_msb(bits, 19U, 5U, voice_call_option);
    write_bits_msb(bits, 24U, 16U, source);
    write_bits_msb(bits, 40U, 16U, destination);
    write_bits_msb(bits, 56U, 2U, cipher);
    write_bits_msb(bits, 58U, 6U, key_id);
}

/* A VCALL's 80 elements: type, CC option, call type, voice call option, source, destination, cipher and key. */
static void
make_vcall_elements(uint8_t bits[96], uint8_t message_type, uint16_t source, uint16_t destination, uint8_t cipher,
                    uint8_t key_id) {
    make_typed_vcall_elements(bits, 1U, 2U, source, destination, cipher, key_id);
    write_bits_msb(bits, 2U, 6U, message_type);
}

/*
 * The MI a call publishes reaches the canonical call, event history and from there the API feed. An NXDN call's MI is
 * only an IV it received over the air: a scrambled call's (whose working register is the key itself, then key stream,
 * NXDN TS 1-F §16.4.2) is none; a DES call's is none until its VCALL_IV comes (here the working register holds the
 * key an assignment loaded, or the key stream a scrambled call before it left).
 */
static int
test_nxdn_history_mi_only_from_received_iv(void) {
    static Event_History_I histories[2];
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    uint8_t bits[96];
    int rc = 0;
    dsd_call_snapshot call;

    if (alloc_fixture(&opts, &state) != 0) {
        return 1;
    }
    init_sacch2_state(state, histories);
    state->nxdn_confirmed = 1;
    state->synctype = DSD_SYNC_NXDN_POS;
    state->R = 0x3039ULL;
    state->nxdn_payload_mi = state->R;
    make_vcall_elements(bits, 0x01U, 0x0123U, 0x0456U, 1U, 0x01U);
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    rc |= expect_int("history-mi-scramble-call", dsd_call_state_get(state, 0U, &call), 1);
    rc |= expect_int("history-mi-scramble-call-mi", call.mi == 0ULL ? 1 : 0, 1);
    rc |= expect_int("history-mi-scramble-event-mi", histories[0].Event_History_Items[0].mi == 0ULL ? 1 : 0, 1);
    free_fixture(opts, state);

    if (alloc_fixture(&opts, &state) != 0) {
        return 1;
    }
    init_sacch2_state(state, histories);
    state->nxdn_confirmed = 1;
    state->synctype = DSD_SYNC_NXDN_POS;
    state->R = 0x3039ULL; /* the DES key a followed assignment loaded, also in the working register */
    state->nxdn_payload_mi = state->R;
    make_vcall_elements(bits, 0x01U, 0x0123U, 0x0456U, 2U, 0x01U);
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    rc |= expect_int("history-mi-des-call", dsd_call_state_get(state, 0U, &call), 1);
    rc |= expect_int("history-mi-des-call-mi", call.mi == 0ULL ? 1 : 0, 1);
    rc |= expect_int("history-mi-des-event-mi", histories[0].Event_History_Items[0].mi == 0ULL ? 1 : 0, 1);
    DSD_MEMSET(bits, 0, sizeof(bits));
    write_bits_msb(bits, 2U, 6U, 0x03U); /* VCALL_IV, in the open call */
    write_bits_msb(bits, 8U, 32U, 0x11223344U);
    write_bits_msb(bits, 40U, 32U, 0x55667788U);
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    rc |= expect_int("history-mi-des-iv-call", dsd_call_state_get(state, 0U, &call), 1);
    rc |= expect_int("history-mi-des-iv-mi", call.mi == 0x1122334455667788ULL ? 1 : 0, 1);
    rc |= expect_int("history-mi-des-iv-event-mi",
                     histories[0].Event_History_Items[0].mi == 0x1122334455667788ULL ? 1 : 0, 1);
    rc |= expect_int("history-mi-des-iv-published-decryptable", call.crypto, DSD_CALL_CRYPTO_DECRYPTABLE);
    rc |= expect_int("history-mi-des-iv-armed", state->nxdn_session.iv_waits, 1);
    free_fixture(opts, state);

    /* A scrambled call ran its register on (LFSRN()); the call's cipher then reads DES: that key stream is no MI. */
    if (alloc_fixture(&opts, &state) != 0) {
        return 1;
    }
    init_sacch2_state(state, histories);
    state->nxdn_confirmed = 1;
    state->synctype = DSD_SYNC_NXDN_POS;
    state->R = 0x3039ULL;
    state->nxdn_payload_mi = 0x1122334455667788ULL;
    state->nxdn_iv_on_air = 1U; /* an IV an earlier call received */
    {
        const char in[49] = {0};
        char out[49];
        state->nxdn_payload_mi = state->R;
        LFSRN(in, out, state);
    }
    make_vcall_elements(bits, 0x01U, 0x0123U, 0x0456U, 2U, 0x01U);
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    rc |= expect_int("history-mi-after-scramble-call", dsd_call_state_get(state, 0U, &call), 1);
    rc |= expect_int("history-mi-after-scramble-mi", call.mi == 0ULL ? 1 : 0, 1);
    free_fixture(opts, state);
    return rc;
}

/*
 * NXDN keeps its working register to itself (dsd_state::nxdn_payload_mi). P25 Phase 2 and DMR keep slot 2's MI in
 * dsd_state::payload_miN, which P25 publishes as that slot's MI: no NXDN key load, placement, scrambler step, VCALL_IV
 * or DCR first block may write it (a key-loaded register there would be published as a P25 MI). And another protocol
 * writing payload_miN changes no NXDN MI: the call's MI stays the IV its VCALL_IV carried.
 */
static int
test_nxdn_keeps_the_shared_register(void) {
    static Event_History_I histories[2];
    static const uint8_t m_data[5] = {0};
    const unsigned long long p25_mi = 0x0A0B0C0D0E0F1011ULL;
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    uint8_t bits[96];
    uint8_t trellis[32];
    int rc = 0;
    dsd_call_snapshot call;

    if (alloc_fixture(&opts, &state) != 0) {
        return 1;
    }
    init_sacch2_state(state, histories);
    state->nxdn_confirmed = 1;
    state->synctype = DSD_SYNC_NXDN_POS;
    state->M = 1; /* forced Scramble (-4) */
    state->R = 0x3039ULL;
    state->nxdn_cipher_type = 1U;
    state->payload_miN = p25_mi;
    nxdn_reset_payload_seed_if_forced(state);
    nxdn_prepare_sacch_payload_seed(state, 2);
    {
        const char in[49] = {0};
        char out[49];
        LFSRN(in, out, state);
    }
    state->nxdn_iv_on_air = 1U;                  /* as if an IV had come */
    make_sacch2_trellis(trellis, 1U, 0U, 0x00U); /* a DCR first block */
    nxdn_handle_sacch2(opts, state, trellis, m_data, 0U, 0U);
    rc |= expect_int("shared-register-kept-by-the-scrambler", state->payload_miN == p25_mi ? 1 : 0, 1);
    rc |= expect_int("dcr-first-block-holds-no-iv", state->nxdn_iv_on_air, 0);

    state->M = 0;
    make_vcall_elements(bits, 0x01U, 0x0123U, 0x0456U, 2U, 0x01U);
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    DSD_MEMSET(bits, 0, sizeof(bits));
    write_bits_msb(bits, 2U, 6U, 0x03U); /* VCALL_IV */
    write_bits_msb(bits, 8U, 32U, 0x11223344U);
    write_bits_msb(bits, 40U, 32U, 0x55667788U);
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    rc |= expect_int("shared-register-kept-by-the-vcall-iv", state->payload_miN == p25_mi ? 1 : 0, 1);

    state->payload_miN = 0x99ULL; /* another protocol's slot-2 MI */
    make_vcall_elements(bits, 0x01U, 0x0123U, 0x0456U, 2U, 0x01U);
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    rc |= expect_int("nxdn-mi-call", dsd_call_state_get(state, 0U, &call), 1);
    rc |= expect_int("nxdn-mi-not-another-protocols", call.mi == 0x1122334455667788ULL ? 1 : 0, 1);
    free_fixture(opts, state);
    return rc;
}

/*
 * A Type-C superframe SACCH segment places nothing itself. A verified one gives its position to the frame, which places
 * the register once those messages chose the cipher and key (nxdn_frame()); a failed one gives none, and the register
 * runs on.
 */
static int
test_sacch_superframe_position_stays_with_the_frame(void) {
    static const uint8_t m_data[5] = {0};
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    uint8_t trellis[32];
    int rc = 0;

    static const struct {
        uint8_t structure;
        uint8_t seed_part;                                     /* expected for a verified segment */
    } k_segments[] = {{3U, 1U}, {2U, 2U}, {1U, 3U}, {0U, 4U}}; /* 1/4 .. 4/4 (TS 1-D) */

    for (size_t k = 0; k < sizeof(k_segments) / sizeof(k_segments[0]) * 2U; k++) {
        const int bad = (int)(k & 1U);
        if (alloc_fixture(&opts, &state) != 0) {
            return 1;
        }
        state->nxdn_sacch_non_superframe = 0;
        state->nxdn_cipher_type = 1U; /* a scrambled call, partway through its superframe */
        state->R = 0x3039ULL;
        state->nxdn_payload_mi = 0x1234ULL;
        make_sacch_trellis(trellis, k_segments[k / 2U].structure, 0x15U);
        const nxdn_channel_result result = nxdn_handle_sacch(opts, state, trellis, m_data, 0x2AU, bad ? 0x2BU : 0x2AU);
        rc |= expect_int(bad ? "sacch-sf-bad-crc-no-position" : "sacch-sf-position-for-the-frame", result.seed_part,
                         bad ? 0 : (int)k_segments[k / 2U].seed_part);
        /* The segment decoder never places the register itself: a failed one places nothing, and the frame places a
           verified one once, after its signalling. */
        rc |= expect_int(bad ? "sacch-sf-bad-crc-register-runs-on" : "sacch-sf-register-placed-by-the-frame",
                         state->nxdn_payload_mi == 0x1234ULL ? 1 : 0, 1);
        free_fixture(opts, state);
    }
    return rc;
}

/* An outbound INFO1 (direction 1) from free repeaters 6 and 3 naming @p cipher under key ID @p key_id. */
static void
send_outbound_info1(dsd_opts* opts, dsd_state* state, uint8_t cipher, uint8_t key_id) {
    uint8_t message[32];
    DSD_MEMSET(message, 0, sizeof(message));
    write_bits_msb(message, 0U, 2U, 3U);
    write_bits_msb(message, 3U, 5U, 6U);
    write_bits_msb(message, 8U, 5U, 3U);
    write_bits_msb(message, 16U, 2U, cipher);
    write_bits_msb(message, 18U, 6U, key_id);
    NXDN_decode_scch(opts, state, message, 1U);
}

/* An outbound SCCH (direction 1) from free repeaters 6 and 3: INFO1 (@p sf 3) naming the scrambler under key ID 5, else
 * an INFO3 (@p sf 1) naming source 03-0123. */
static void
send_outbound_scch(dsd_opts* opts, dsd_state* state, uint8_t sf) {
    if (sf == 3U) {
        send_outbound_info1(opts, state, 1U, 5U);
        return;
    }
    uint8_t message[32];
    DSD_MEMSET(message, 0, sizeof(message));
    write_bits_msb(message, 0U, 2U, sf);
    write_bits_msb(message, 3U, 5U, 6U);
    write_bits_msb(message, 8U, 5U, 3U);
    write_bits_msb(message, 13U, 11U, 123U);
    NXDN_decode_scch(opts, state, message, 1U);
}

/* A confirmed DCR call received with the scrambler (three SB0 frames), its carrier's voice live: the DCR call's
 * snapshot in @p dcr. */
static int
establish_scrambled_dcr_call(dsd_opts* opts, dsd_state* state, Event_History_I* histories, dsd_call_snapshot* dcr) {
    static const uint8_t m_data[5] = {0U};
    uint8_t trellis[32];
    init_sacch2_state(state, histories);
    dsd_decode_clock_test_set_ns(1000000000000ULL);
    state->R = 0x1234ULL;
    make_sacch2_trellis(trellis, 1U, 0U, 0x01U);
    write_bits_msb(trellis, 8U, 2U, 0x01U); // cipher: scrambler
    for (int i = 0; i < 3; i++) {
        nxdn_confirm_begin_frame(state);
        state->symbolcnt += 192U; /* the next frame */
        nxdn_handle_sacch2(opts, state, trellis, m_data, 0x2AU, 0x2AU);
    }
    state->last_vc_sync_time = dsd_decode_time(); /* the carrier's voice is live */
    int rc = expect_int("dcr-call", dsd_call_state_get(state, 0U, dcr), 1);
    rc |= expect_str("dcr-call-text", dcr->target_text, "JPN DCR");
    return rc;
}

/* A confirmed transmission's numbered call 0x0123 -> 0x0456 opened by two clear VCALLs, the clear cipher established. */
static void
open_clear_numbered_call(dsd_opts* opts, dsd_state* state, Event_History_I* histories) {
    init_sacch2_state(state, histories);
    state->nxdn_confirmed = 1;
    state->synctype = DSD_SYNC_NXDN_POS;
    uint8_t bits[96];
    make_vcall_elements(bits, 0x01U, 0x0123U, 0x0456U, 0U, 0U);
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
}

/*
 * An INFO1 key stays paired with the cipher the hysteresis keeps (issue #903): on a numbered call two INFO1s name the
 * scrambler under key ID 5, then one clear INFO1 under key ID 0 contradicts them once and is held back. The applied pair
 * stays the scrambler under key 5, and the call is published with that pair, never the scrambler under key 0 that no
 * INFO1 sent. The same for a VCALL's cipher and key.
 */
static int
test_quarantined_info1_keeps_the_applied_key(void) {
    static Event_History_I histories[2];
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (alloc_fixture(&opts, &state) != 0) {
        return 1;
    }
    open_clear_numbered_call(opts, state, histories);
    send_outbound_info1(opts, state, 1U, 5U);
    send_outbound_info1(opts, state, 1U, 5U);
    send_outbound_info1(opts, state, 0U, 0U);
    int rc = expect_int("applied-key-cipher-kept", (int)state->nxdn_cipher_type, 1);
    rc |= expect_int("applied-key-kept", (int)state->nxdn_key, 5);
    dsd_call_snapshot call;
    rc |= expect_int("applied-key-call", dsd_call_state_get(state, 0U, &call), 1);
    rc |= expect_int("applied-key-algid", (int)call.algid, 1);
    rc |= expect_int("applied-key-kid", (int)call.kid, 5);

    /* The same pairing for a VCALL's cipher and key: two scrambled VCALLs under key 5 establish them, a lone clear VCALL
       under key 0 is held back, and the call keeps the scrambler under key 5. */
    uint8_t bits[96];
    make_vcall_elements(bits, 0x01U, 0x0123U, 0x0456U, 1U, 5U);
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    make_vcall_elements(bits, 0x01U, 0x0123U, 0x0456U, 0U, 0U);
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    (void)dsd_call_state_get(state, 0U, &call);
    rc |= expect_int("applied-key-vcall-cipher-kept", (int)state->nxdn_cipher_type, 1);
    rc |= expect_int("applied-key-vcall-key-kept", (int)state->nxdn_key, 5);
    rc |= expect_int("applied-key-vcall-kid", (int)call.kid, 5);
    free_fixture(opts, state);
    return rc;
}

/*
 * With the keyloader on, a VCALL loads a key only for the cipher and key ID the hysteresis applies (issue #903): two
 * VCALLs naming the scrambler under key ID 5 load key 5; a lone contradicting VCALL naming DES under key ID 7 is held
 * back, and loads nothing, so the working key stays key 5. Its repeat applies DES under key 7, and loads key 7.
 */
static int
test_held_back_vcall_loads_no_key(void) {
    static Event_History_I histories[2];
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (alloc_fixture(&opts, &state) != 0) {
        return 1;
    }
    init_sacch2_state(state, histories);
    state->nxdn_confirmed = 1;
    state->synctype = DSD_SYNC_NXDN_POS;
    opts->frame_nxdn48 = 1; /* the scrambler's key is selected on NXDN48 */
    opts->frame_nxdn96 = 0;
    state->keyloader = 1;
    state->rkey_array[5] = 0x1111ULL;
    state->rkey_array[7] = 0x2222ULL;
    uint8_t bits[96];
    make_vcall_elements(bits, 0x01U, 0x0123U, 0x0456U, 1U, 5U);
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    int rc = expect_int("vcall-key-scrambler-applied", (int)state->nxdn_cipher_type, 1);
    rc |= expect_int("vcall-key-5-loaded", state->R == 0x1111ULL ? 1 : 0, 1);
    make_vcall_elements(bits, 0x01U, 0x0123U, 0x0456U, 2U, 7U);
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    rc |= expect_int("vcall-key-contradiction-held", (int)state->nxdn_cipher_type, 1);
    rc |= expect_int("vcall-key-held-back-loads-nothing", state->R == 0x1111ULL ? 1 : 0, 1);
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    rc |= expect_int("vcall-key-repeat-applies-des", (int)state->nxdn_cipher_type, 2);
    rc |= expect_int("vcall-key-repeat-loads-key-7", state->R == 0x2222ULL ? 1 : 0, 1);
    free_fixture(opts, state);
    return rc;
}

/* NXDN48 with the keyloader on, keys 5 = 0x7777 and 7 = 0x2222, and the working key 0x1234 a previous call left. */
static void
use_nxdn48_keyloader(dsd_opts* opts, dsd_state* state) {
    opts->frame_nxdn48 = 1; /* the scrambler's key is selected on NXDN48 */
    opts->frame_nxdn96 = 0;
    state->synctype = DSD_SYNC_NXDN_POS;
    state->keyloader = 1;
    state->rkey_array[5] = 0x7777ULL;
    state->rkey_array[7] = 0x2222ULL;
    state->R = 0x1234ULL;
}

/*
 * An INFO1 heard during a DCR call is neither applied nor kept (issue #903): it is not the DCR call's, and names a call
 * no SCCH has opened yet. A confirmed DCR call is received with the scrambler, the keyloader on NXDN48 holding keys 5
 * and 7. Two INFO1s naming the scrambler under key ID 5, then two naming DES under key ID 7, leave the DCR call's
 * cipher, key ID and working key as they were, and its published crypto too, a VCALL_IV's republication included. The
 * numbered call an INFO3 then opens is published with no crypto and no key loaded; the DCR call's scrambler carries
 * over through the hysteresis, as on main. Its own INFO1s then apply as on any call, loading no key.
 */
static int
test_info1_during_a_dcr_call_is_neither_applied_nor_held(void) {
    static Event_History_I histories[2];
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (alloc_fixture(&opts, &state) != 0) {
        return 1;
    }
    dsd_call_snapshot dcr;
    int rc = establish_scrambled_dcr_call(opts, state, histories, &dcr);
    use_nxdn48_keyloader(opts, state);
    send_outbound_info1(opts, state, 1U, 5U);
    send_outbound_info1(opts, state, 1U, 5U);
    send_outbound_info1(opts, state, 2U, 7U);
    send_outbound_info1(opts, state, 2U, 7U);
    dsd_call_snapshot call;
    (void)dsd_call_state_get(state, 0U, &call);
    rc |= expect_int("info1-during-dcr-still-the-dcr-call", call.epoch == dcr.epoch, 1);
    rc |= expect_int("info1-during-dcr-cipher-kept", (int)state->nxdn_cipher_type, 1);
    rc |= expect_int("info1-during-dcr-key-id-kept", (int)state->nxdn_key, 0);
    rc |= expect_int("info1-during-dcr-working-key-kept", state->R == 0x1234ULL ? 1 : 0, 1);
    rc |= expect_int("info1-during-dcr-crypto", (int)call.crypto, (int)dcr.crypto);
    rc |= expect_int("info1-during-dcr-algid", (int)call.algid, (int)dcr.algid);
    rc |= expect_int("info1-during-dcr-kid", (int)call.kid, (int)dcr.kid);

    uint8_t bits[96];
    DSD_MEMSET(bits, 0, sizeof(bits));
    write_bits_msb(bits, 2U, 6U, 0x03U); /* VCALL_IV */
    write_bits_msb(bits, 8U, 32U, 0x11223344U);
    write_bits_msb(bits, 40U, 32U, 0x55667788U);
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    (void)dsd_call_state_get(state, 0U, &call);
    rc |= expect_int("info1-during-dcr-iv-still-the-dcr-call", call.epoch == dcr.epoch, 1);
    rc |= expect_int("info1-during-dcr-iv-algid", (int)call.algid, (int)dcr.algid);
    rc |= expect_int("info1-during-dcr-iv-kid", (int)call.kid, (int)dcr.kid);
    rc |= expect_int("info1-during-dcr-iv-working-key-kept", state->R == 0x1234ULL ? 1 : 0, 1);

    send_outbound_scch(opts, state, 1U);
    (void)dsd_call_state_get(state, 0U, &call);
    rc |= expect_int("info1-during-dcr-numbered-call", call.epoch != dcr.epoch && call.ota_source_id == 123U, 1);
    rc |= expect_int("info1-during-dcr-numbered-no-crypto", (int)call.crypto, DSD_CALL_CRYPTO_UNKNOWN);
    rc |= expect_int("info1-during-dcr-numbered-no-algid", (int)call.algid, 0);
    rc |= expect_int("info1-during-dcr-numbered-no-kid", (int)call.kid, 0);
    rc |= expect_int("info1-during-dcr-dcr-scrambler-carried", (int)state->nxdn_cipher_type, 1);
    rc |= expect_int("info1-during-dcr-numbered-no-key-loaded", state->R == 0x1234ULL ? 1 : 0, 1);

    send_outbound_info1(opts, state, 1U, 7U);
    send_outbound_info1(opts, state, 1U, 7U);
    (void)dsd_call_state_get(state, 0U, &call);
    rc |= expect_int("info1-during-dcr-own-info1-cipher", (int)state->nxdn_cipher_type, 1);
    rc |= expect_int("info1-during-dcr-own-info1-kid", (int)call.kid, 7);
    rc |= expect_int("info1-during-dcr-own-info1-no-key-loaded", state->R == 0x1234ULL ? 1 : 0, 1);
    free_fixture(opts, state);
    dsd_decode_clock_use_system();
    return rc;
}

/*
 * A DCR call's publication carries only its own content (issue #903): on a numbered call two INFO1s apply DES under key
 * ID 6; that call ends, and the next transmission is a DCR call whose SB0 names the scrambler. The hysteresis holds
 * that lone scrambler back against the DES, as on main, so DES stays applied for now; but the DCR call is published
 * with its own scrambler, no key ID, no MI and its own key selection (the working key), its checked encryption
 * recorded, never DES under key 6. A VCALL_IV heard after it changes none of that.
 */
static int
test_no_other_cipher_is_published_on_a_dcr_call(void) {
    static Event_History_I histories[2];
    static const uint8_t m_data[5] = {0U};
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (alloc_fixture(&opts, &state) != 0) {
        return 1;
    }
    open_clear_numbered_call(opts, state, histories);
    send_outbound_info1(opts, state, 2U, 6U);
    send_outbound_info1(opts, state, 2U, 6U);
    int rc = expect_int("dcr-other-cipher-des-applied", (int)state->nxdn_cipher_type, 2);
    (void)dsd_call_state_end_ex(state, 0U, dsd_decode_now_mono_s(), DSD_CALL_END_EXPLICIT);

    uint8_t trellis[32];
    make_sacch2_trellis(trellis, 1U, 0U, 0x01U);
    write_bits_msb(trellis, 8U, 2U, 0x01U); // cipher: scrambler
    nxdn_confirm_begin_frame(state);
    state->symbolcnt += 192U; /* the next frame */
    nxdn_handle_sacch2(opts, state, trellis, m_data, 0x2AU, 0x2AU);
    dsd_call_snapshot call;
    rc |= expect_int("dcr-other-cipher-dcr-call", dsd_call_state_get(state, 0U, &call), 1);
    rc |= expect_str("dcr-other-cipher-dcr-text", call.target_text, "JPN DCR");
    rc |= expect_int("dcr-other-cipher-des-held-as-on-main", (int)state->nxdn_cipher_type, 2);
    rc |= expect_int("dcr-other-cipher-own-scrambler-published", (int)call.algid, 1);
    rc |= expect_int("dcr-other-cipher-no-kid", (int)call.kid, 0);
    rc |= expect_int("dcr-other-cipher-nothing-received", (int)call.crypto_received, 0);
    rc |= expect_int("dcr-other-cipher-encryption-received", (int)call.enc_received, DSD_CALL_ENC_OBSERVED_ENCRYPTED);
    rc |= expect_int("dcr-other-cipher-working-key", call.key_selection.source, DSD_CALL_KEY_DIRECT);
    rc |= expect_int("dcr-other-cipher-no-signalled-key", call.key_selection.signaled_id, 0);
    rc |= expect_int("dcr-other-cipher-no-effective-key", call.key_selection.effective_id, -1);

    uint8_t bits[96];
    DSD_MEMSET(bits, 0, sizeof(bits));
    write_bits_msb(bits, 2U, 6U, 0x03U); /* VCALL_IV */
    write_bits_msb(bits, 8U, 32U, 0x11223344U);
    write_bits_msb(bits, 40U, 32U, 0x55667788U);
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    (void)dsd_call_state_get(state, 0U, &call);
    rc |= expect_str("dcr-other-cipher-iv-still-dcr", call.target_text, "JPN DCR");
    rc |= expect_int("dcr-other-cipher-iv-no-des", (int)call.algid, 1);
    rc |= expect_int("dcr-other-cipher-iv-no-kid", (int)call.kid, 0);
    rc |= expect_int("dcr-other-cipher-iv-no-mi", call.mi == 0ULL ? 1 : 0, 1);
    free_fixture(opts, state);
    return rc;
}

/*
 * The DCR epoch withdraws what VCALLs naming no party left on it (issue #903): two checked DES VCALLs under key ID 7,
 * neither party named, open an unnamed epoch and record received ALG 2 and key ID 7 there. A scrambled DCR SB0 then
 * makes that epoch the DCR call ("JPN DCR"): its publication carries the DCR call's own scrambler, no key ID, no
 * received ALG or key ID, and its own key selection. A VCALL naming no party heard during it, clear this time, publishes
 * nothing on it: the DCR call keeps its scrambler, and the hysteresis holds the lone clear observation back, as on main.
 */
static int
test_dcr_epoch_withdraws_party_less_vcall_crypto(void) {
    static Event_History_I histories[2];
    static const uint8_t m_data[5] = {0U};
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (alloc_fixture(&opts, &state) != 0) {
        return 1;
    }
    init_sacch2_state(state, histories);
    dsd_decode_clock_test_set_ns(1000000000000ULL);
    state->nxdn_confirmed = 1;
    state->synctype = DSD_SYNC_NXDN_POS;
    uint8_t bits[96];
    make_vcall_elements(bits, 0x01U, 0U, 0U, 2U, 7U);
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    dsd_call_snapshot call;
    int rc = expect_int("unnamed-epoch-call", dsd_call_state_get(state, 0U, &call), 1);
    rc |= expect_int("unnamed-epoch-received-alg", (int)call.received_algid, 2);
    rc |= expect_int("unnamed-epoch-received-kid", (int)call.received_kid, 7);
    const uint64_t unnamed = call.epoch;

    uint8_t trellis[32];
    make_sacch2_trellis(trellis, 1U, 0U, 0x01U);
    write_bits_msb(trellis, 8U, 2U, 0x01U); // cipher: scrambler
    nxdn_confirm_begin_frame(state);
    state->symbolcnt += 192U; /* the next frame */
    nxdn_handle_sacch2(opts, state, trellis, m_data, 0x2AU, 0x2AU);
    rc |= expect_int("unnamed-epoch-dcr-call", dsd_call_state_get(state, 0U, &call), 1);
    rc |= expect_int("unnamed-epoch-dcr-same-epoch", call.epoch == unnamed, 1);
    rc |= expect_str("unnamed-epoch-dcr-text", call.target_text, "JPN DCR");
    rc |= expect_int("unnamed-epoch-dcr-algid", (int)call.algid, 1);
    rc |= expect_int("unnamed-epoch-dcr-kid", (int)call.kid, 0);
    rc |= expect_int("unnamed-epoch-dcr-nothing-received", (int)call.crypto_received, 0);
    rc |= expect_int("unnamed-epoch-dcr-no-received-alg", (int)call.received_algid, 0);
    rc |= expect_int("unnamed-epoch-dcr-no-received-kid", (int)call.received_kid, 0);
    rc |= expect_int("unnamed-epoch-dcr-working-key", call.key_selection.source, DSD_CALL_KEY_DIRECT);
    rc |= expect_int("unnamed-epoch-dcr-no-signalled-key", call.key_selection.signaled_id, 0);

    /* Two more SB0s establish the scrambler; then one clear VCALL naming no party. */
    for (int i = 0; i < 2; i++) {
        nxdn_confirm_begin_frame(state);
        state->symbolcnt += 192U; /* the next frame */
        nxdn_handle_sacch2(opts, state, trellis, m_data, 0x2AU, 0x2AU);
    }
    rc |= expect_int("unnamed-epoch-dcr-scrambler", (int)state->nxdn_cipher_type, 1);
    (void)dsd_call_state_get(state, 0U, &call);
    const dsd_call_snapshot dcr = call;
    make_vcall_elements(bits, 0x01U, 0U, 0U, 0U, 0U);
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    (void)dsd_call_state_get(state, 0U, &call);
    rc |= expect_int("party-less-clear-still-the-dcr-call", call.epoch == dcr.epoch, 1);
    rc |= expect_int("party-less-clear-scrambler-kept", (int)state->nxdn_cipher_type, 1);
    rc |= expect_int("party-less-clear-algid", (int)call.algid, (int)dcr.algid);
    rc |= expect_int("party-less-clear-crypto", (int)call.crypto, (int)dcr.crypto);
    rc |= expect_int("party-less-clear-encryption", (int)call.enc_received, (int)dcr.enc_received);
    free_fixture(opts, state);
    dsd_decode_clock_use_system();
    return rc;
}

/*
 * A DCR call's working key is reported as the key it decodes with, never as a signalled one (issue #903), by the DCR
 * call's own SACCH-2: DCR names no key ID and carries no VCALL_IV, and the key ID 0 its scrambler applies with is no
 * keyring entry. The scrambled DCR call's SB0 records the working key (direct, no effective ID) at once; with the
 * keyloader on NXDN48 and a scalar imported under key 0, its next SB0 still records the working key, not keyring
 * entry 0, and the working key stays as it was.
 */
static int
test_dcr_key_is_reported_as_the_working_key(void) {
    static Event_History_I histories[2];
    static const uint8_t m_data[5] = {0U};
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (alloc_fixture(&opts, &state) != 0) {
        return 1;
    }
    dsd_call_snapshot dcr;
    int rc = establish_scrambled_dcr_call(opts, state, histories, &dcr);
    rc |= expect_int("dcr-key-choice-recorded", dcr.key_selection.valid, 1);
    rc |= expect_int("dcr-key-source-direct", dcr.key_selection.source, DSD_CALL_KEY_DIRECT);
    rc |= expect_int("dcr-key-no-effective-id", dcr.key_selection.effective_id, -1);

    use_nxdn48_keyloader(opts, state);
    state->rkey_array[0] = 0x5555ULL;
    state->rkey_array_loaded[0] = 1U;
    state->scalar_key_present[0] = 1U;
    uint8_t trellis[32];
    make_sacch2_trellis(trellis, 1U, 0U, 0x01U);
    write_bits_msb(trellis, 8U, 2U, 0x01U); // cipher: scrambler
    nxdn_confirm_begin_frame(state);
    state->symbolcnt += 192U; /* the next frame */
    nxdn_handle_sacch2(opts, state, trellis, m_data, 0x2AU, 0x2AU);
    dsd_call_snapshot call;
    (void)dsd_call_state_get(state, 0U, &call);
    rc |= expect_int("dcr-key-keyloader-still-the-dcr-call", call.epoch == dcr.epoch, 1);
    rc |= expect_int("dcr-key-keyloader-choice-recorded", call.key_selection.valid, 1);
    rc |= expect_int("dcr-key-keyloader-source-direct", call.key_selection.source, DSD_CALL_KEY_DIRECT);
    rc |= expect_int("dcr-key-keyloader-no-effective-id", call.key_selection.effective_id, -1);
    rc |= expect_int("dcr-key-working-key-kept", state->R == 0x1234ULL ? 1 : 0, 1);
    free_fixture(opts, state);
    dsd_decode_clock_use_system();
    return rc;
}

/*
 * A VCALL_IV heard during a DCR call is another transmission's (issue #903): DCR carries no IV, and its frames no
 * FACCH1. On a scrambled DCR call it neither becomes the call's MI nor republishes its crypto, and the DCR call's
 * working register runs on untouched.
 */
static int
test_vcall_iv_during_a_dcr_call_is_not_the_dcr_calls(void) {
    static Event_History_I histories[2];
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (alloc_fixture(&opts, &state) != 0) {
        return 1;
    }
    dsd_call_snapshot dcr;
    int rc = establish_scrambled_dcr_call(opts, state, histories, &dcr);
    state->nxdn_payload_mi = 0x0BADULL; /* the scrambler's working register */
    uint8_t bits[96];
    DSD_MEMSET(bits, 0, sizeof(bits));
    write_bits_msb(bits, 2U, 6U, 0x03U); /* VCALL_IV */
    write_bits_msb(bits, 8U, 32U, 0x11223344U);
    write_bits_msb(bits, 40U, 32U, 0x55667788U);
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    dsd_call_snapshot call;
    (void)dsd_call_state_get(state, 0U, &call);
    rc |= expect_int("dcr-iv-still-the-dcr-call", call.epoch == dcr.epoch, 1);
    rc |= expect_int("dcr-iv-no-mi", call.mi == dcr.mi ? 1 : 0, 1);
    rc |= expect_int("dcr-iv-not-on-air", (int)state->nxdn_iv_on_air, 0);
    rc |= expect_int("dcr-iv-register-untouched", state->nxdn_payload_mi == 0x0BADULL ? 1 : 0, 1);
    rc |= expect_int("dcr-iv-algid", (int)call.algid, (int)dcr.algid);
    rc |= expect_int("dcr-iv-kid", (int)call.kid, (int)dcr.kid);
    free_fixture(opts, state);
    dsd_decode_clock_use_system();
    return rc;
}

/* Trunking with --enc-lockout, and no key at all. */
static void
use_enc_lockout(dsd_opts* opts, dsd_state* state) {
    opts->trunk_enable = 1;
    opts->trunk_tune_enc_calls = 0;
    state->R = 0ULL;
    state->scalar_key_present[0] = 0U;
}

/* The call to group @p target is the live call, still active, and not locked out: no session lockout entry, and no
   synthesized disconnect ended it. */
static int
expect_group_not_locked_out(const char* tag, dsd_state* state, uint32_t target) {
    dsd_call_snapshot call;
    char sub[96];
    DSD_SNPRINTF(sub, sizeof sub, "%s-call", tag);
    int rc = expect_int(sub, dsd_call_state_get(state, 0U, &call), 1);
    DSD_SNPRINTF(sub, sizeof sub, "%s-target", tag);
    rc |= expect_int(sub, (int)call.ota_target_id, (int)target);
    DSD_SNPRINTF(sub, sizeof sub, "%s-still-active", tag);
    rc |= expect_int(sub, call.phase == DSD_CALL_PHASE_ACTIVE, 1);
    DSD_SNPRINTF(sub, sizeof sub, "%s-no-lockout-entry", tag);
    rc |= expect_int(sub, dsd_enc_lockout_entry_active(state, target, 1), 0);
    return rc;
}

/*
 * A VCALL opening the next call after a DCR call meets the DCR call's scrambler in the hysteresis, as on main (issue
 * #903). Trunking with --enc-lockout, the keyloader on NXDN48 holding DES key 7 and no working key: during a scrambled
 * DCR call, a checked VCALL of group 0x0456 names DES under key ID 7. The lone contradiction is held back and loads no
 * key, but the call is not locked out: the cipher held is the DCR call's, not the one the VCALL named. Its repeat
 * applies DES and loads key 7, and the call is published decryptable, still not locked out.
 */
static int
test_vcall_after_a_dcr_call_takes_its_own_cipher(void) {
    static Event_History_I histories[2];
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (alloc_fixture(&opts, &state) != 0) {
        return 1;
    }
    dsd_call_snapshot dcr;
    int rc = establish_scrambled_dcr_call(opts, state, histories, &dcr);
    use_nxdn48_keyloader(opts, state);
    state->R = 0ULL; /* no working key: the DCR call's scrambler has none */
    state->scalar_key_present[0] = 0U;
    opts->trunk_enable = 1;
    opts->trunk_tune_enc_calls = 0; /* --enc-lockout */
    uint8_t bits[96];
    make_vcall_elements(bits, 0x01U, 0x0123U, 0x0456U, 2U, 7U);
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    dsd_call_snapshot call;
    rc |= expect_int("vcall-after-dcr-call", dsd_call_state_get(state, 0U, &call), 1);
    rc |= expect_int("vcall-after-dcr-another-call", call.epoch != dcr.epoch && call.ota_target_id == 0x0456U, 1);
    rc |= expect_int("vcall-after-dcr-scrambler-held", (int)state->nxdn_cipher_type, 1);
    rc |= expect_int("vcall-after-dcr-held-loads-nothing", state->R == 0ULL ? 1 : 0, 1);
    rc |= expect_group_not_locked_out("vcall-after-dcr-held", state, 0x0456U);

    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    (void)dsd_call_state_get(state, 0U, &call);
    rc |= expect_int("vcall-after-dcr-des-applied", (int)state->nxdn_cipher_type, 2);
    rc |= expect_int("vcall-after-dcr-key-id", (int)state->nxdn_key, 7);
    rc |= expect_int("vcall-after-dcr-key-loaded", state->R == 0x2222ULL ? 1 : 0, 1);
    rc |= expect_int("vcall-after-dcr-algid", (int)call.algid, 2);
    rc |= expect_int("vcall-after-dcr-kid", (int)call.kid, 7);
    rc |= expect_int("vcall-after-dcr-decryptable", (int)call.crypto, DSD_CALL_CRYPTO_DECRYPTABLE);
    rc |= expect_group_not_locked_out("vcall-after-dcr-applied", state, 0x0456U);
    free_fixture(opts, state);
    dsd_decode_clock_use_system();
    return rc;
}

/*
 * --enc-lockout locks a call out only on that call's own checked encryption indication (issue #903), never on a cipher
 * the hysteresis carries from an earlier call. During a scrambled DCR call, with no DES key, two checked VCALLs that
 * name neither party (they continue the DCR call) name DES under key ID 7, and establish it. A clear VCALL of group
 * 311 then opens the next call: its clear cipher is held back against the DES, as on main, but the call said clear, so
 * it is neither locked out nor disconnected.
 */
static int
test_party_less_vcalls_lock_out_no_next_call(void) {
    static Event_History_I histories[2];
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (alloc_fixture(&opts, &state) != 0) {
        return 1;
    }
    dsd_call_snapshot dcr;
    int rc = establish_scrambled_dcr_call(opts, state, histories, &dcr);
    use_enc_lockout(opts, state);
    uint8_t bits[96];
    make_vcall_elements(bits, 0x01U, 0U, 0U, 2U, 7U);
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    dsd_call_snapshot call;
    (void)dsd_call_state_get(state, 0U, &call);
    rc |= expect_int("party-less-still-the-dcr-call", call.epoch == dcr.epoch, 1);
    rc |= expect_int("party-less-des-established", nxdn_cipher_established_enc(state), 1);
    rc |= expect_int("party-less-des-applied", (int)state->nxdn_cipher_type, 2);

    make_vcall_elements(bits, 0x01U, 0x0123U, 311U, 0U, 0U);
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    rc |= expect_group_not_locked_out("party-less-clear-group", state, 311U);
    free_fixture(opts, state);
    dsd_decode_clock_use_system();
    return rc;
}

/*
 * The same for a clear numbered call after a scrambled DCR call with no key (issue #903): the scrambler the hysteresis
 * carries holds the clear VCALL of group 0x0789 back, as on main, but that call said clear, so it is neither locked out
 * nor disconnected. A keyless call whose own VCALLs say encrypted is still locked out.
 */
static int
test_clear_call_after_a_dcr_call_is_not_locked_out(void) {
    static Event_History_I histories[2];
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (alloc_fixture(&opts, &state) != 0) {
        return 1;
    }
    dsd_call_snapshot dcr;
    int rc = establish_scrambled_dcr_call(opts, state, histories, &dcr);
    rc |= expect_int("dcr-then-clear-scrambler-established", nxdn_cipher_established_enc(state), 1);
    use_enc_lockout(opts, state);
    uint8_t bits[96];
    make_vcall_elements(bits, 0x01U, 0x0123U, 0x0789U, 0U, 0U);
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    rc |= expect_group_not_locked_out("dcr-then-clear", state, 0x0789U);

    make_vcall_elements(bits, 0x01U, 0x0123U, 0x0456U, 2U, 7U);
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    rc |= expect_int("dcr-then-keyless-des-locked-out", dsd_enc_lockout_entry_active(state, 0x0456U, 1), 1);
    free_fixture(opts, state);
    dsd_decode_clock_use_system();
    return rc;
}

/*
 * A checked DCR End ends the call and leaves the cipher to the hysteresis, as on main (issue #903). Trunking with
 * --enc-lockout and no key: on a numbered call two INFO1s apply DES under key ID 6, and that call ends. A DCR call
 * follows, whose single SB0 names the scrambler (held back against the DES); its checked single-frame End, whose own
 * cipher field names @p end_cipher, ends the call. A checked VCALL of group 0x0789 then says clear: the cipher carried
 * holds it back, but the call said clear, so it is neither locked out nor disconnected.
 */
static int
dcr_end_leaves_the_cipher_to_the_hysteresis(uint8_t end_cipher) {
    static Event_History_I histories[2];
    static const uint8_t m_data[5] = {0U};
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (alloc_fixture(&opts, &state) != 0) {
        return 1;
    }
    open_clear_numbered_call(opts, state, histories);
    send_outbound_info1(opts, state, 2U, 6U);
    send_outbound_info1(opts, state, 2U, 6U);
    int rc = expect_int("dcr-end-des-applied", (int)state->nxdn_cipher_type, 2);
    (void)dsd_call_state_end_ex(state, 0U, dsd_decode_now_mono_s(), DSD_CALL_END_EXPLICIT);

    uint8_t trellis[32];
    make_sacch2_trellis(trellis, 1U, 0U, 0x01U);
    write_bits_msb(trellis, 8U, 2U, 0x01U); // cipher: scrambler
    nxdn_confirm_begin_frame(state);
    state->symbolcnt += 192U; /* the next frame */
    nxdn_handle_sacch2(opts, state, trellis, m_data, 0x2AU, 0x2AU);
    dsd_call_snapshot call;
    rc |= expect_int("dcr-end-dcr-call", dsd_call_state_get(state, 0U, &call), 1);
    rc |= expect_str("dcr-end-dcr-text", call.target_text, "JPN DCR");

    make_sacch2_trellis(trellis, 1U, 0U, 0x1EU); /* End */
    write_bits_msb(trellis, 8U, 2U, end_cipher);
    nxdn_confirm_begin_frame(state);
    state->symbolcnt += 192U; /* the next frame */
    nxdn_handle_sacch2(opts, state, trellis, m_data, 0x2AU, 0x2AU);
    rc |= expect_int("dcr-end-call", dsd_call_state_get(state, 0U, &call), 1);
    rc |= expect_int("dcr-end-call-ended", call.phase != DSD_CALL_PHASE_ACTIVE, 1);
    rc |= expect_int("dcr-end-cipher-carried", state->nxdn_cipher_type != 0U, 1);

    use_enc_lockout(opts, state);
    uint8_t bits[96];
    make_vcall_elements(bits, 0x01U, 0x0123U, 0x0789U, 0U, 0U);
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    rc |= expect_group_not_locked_out("dcr-end-clear-group", state, 0x0789U);
    free_fixture(opts, state);
    dsd_decode_clock_use_system();
    return rc;
}

static int
test_dcr_end_leaves_the_cipher_to_the_hysteresis(void) {
    return dcr_end_leaves_the_cipher_to_the_hysteresis(0U) | dcr_end_leaves_the_cipher_to_the_hysteresis(1U);
}

/* An outbound repeater status message (direction 1), INFO4 (@p sf 0) or INFO2 (@p sf 2), from repeaters 6 and 3: idle
 * (@p id 2046), halt (2045) or free repeater (2044). */
static void
send_outbound_repeater_status(dsd_opts* opts, dsd_state* state, uint8_t sf, uint16_t id) {
    uint8_t message[32];
    DSD_MEMSET(message, 0, sizeof(message));
    write_bits_msb(message, 0U, 2U, sf);
    write_bits_msb(message, 3U, 5U, 6U);
    write_bits_msb(message, 8U, 5U, 3U);
    write_bits_msb(message, 13U, 11U, id);
    NXDN_decode_scch(opts, state, message, 1U);
}

/*
 * A repeater status message neither names a party nor ends a call (issue #903): heard during a scrambled DCR call
 * (co-channel IDAS signalling), an INFO4 free repeater, INFO4 halt and INFO2 idle repeater message leave the DCR call's
 * scrambler applied and the call as it was.
 */
static int
test_repeater_status_keeps_the_dcr_cipher(void) {
    static Event_History_I histories[2];
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (alloc_fixture(&opts, &state) != 0) {
        return 1;
    }
    dsd_call_snapshot dcr;
    int rc = establish_scrambled_dcr_call(opts, state, histories, &dcr);
    send_outbound_repeater_status(opts, state, 0U, 2044U);
    send_outbound_repeater_status(opts, state, 0U, 2045U);
    send_outbound_repeater_status(opts, state, 2U, 2046U);
    dsd_call_snapshot call;
    (void)dsd_call_state_get(state, 0U, &call);
    rc |= expect_int("repeater-status-still-the-dcr-call", call.epoch == dcr.epoch, 1);
    rc |= expect_int("repeater-status-call-active", call.phase == DSD_CALL_PHASE_ACTIVE, 1);
    rc |= expect_int("repeater-status-scrambler-kept", (int)state->nxdn_cipher_type, 1);
    rc |= expect_int("repeater-status-established", nxdn_cipher_established_enc(state), 1);
    rc |= expect_int("repeater-status-algid", (int)call.algid, 1);
    free_fixture(opts, state);
    dsd_decode_clock_use_system();
    return rc;
}

/*
 * A DCR call's crypto carries no MI (issue #903): DCR carries no IV, and the IV a call before it received is that
 * call's. A DES call 0x0123 -> 0x0456 receives a VCALL_IV; the next transmission on the carrier is a DCR call whose
 * Call message spans four SACCH-2 frames (no frame starts a single-frame message, so none drops the received IV). The
 * DCR call is published with no MI.
 */
static int
test_dcr_publication_carries_no_preceding_iv(void) {
    static Event_History_I histories[2];
    static const uint8_t m_data[5] = {0U};
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (alloc_fixture(&opts, &state) != 0) {
        return 1;
    }
    open_clear_numbered_call(opts, state, histories);
    uint8_t bits[96];
    make_vcall_elements(bits, 0x01U, 0x0123U, 0x0456U, 2U, 6U);
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    DSD_MEMSET(bits, 0, sizeof(bits));
    write_bits_msb(bits, 2U, 6U, 0x03U); /* VCALL_IV */
    write_bits_msb(bits, 8U, 32U, 0x00000000U);
    write_bits_msb(bits, 40U, 32U, 0x000D0000U);
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    dsd_call_snapshot call;
    (void)dsd_call_state_get(state, 0U, &call);
    int rc = expect_int("dcr-no-iv-des-call-mi", call.mi == 0xD0000ULL ? 1 : 0, 1);

    uint8_t trellis[32];
    for (uint8_t sf_num = 4U; sf_num-- > 0U;) {
        make_sacch2_trellis(trellis, 0U, sf_num, 0x01U); /* part 4 - sf_num of a four-part Call, clear */
        nxdn_confirm_begin_frame(state);
        state->symbolcnt += 192U; /* the next frame */
        nxdn_handle_sacch2(opts, state, trellis, m_data, 0x2AU, 0x2AU);
    }
    rc |= expect_int("dcr-no-iv-call", dsd_call_state_get(state, 0U, &call), 1);
    rc |= expect_str("dcr-no-iv-dcr-text", call.target_text, "JPN DCR");
    rc |= expect_int("dcr-no-iv-published-clear", (int)call.crypto, DSD_CALL_CRYPTO_CLEAR);
    rc |= expect_int("dcr-no-iv-no-mi", call.mi == 0ULL ? 1 : 0, 1);
    free_fixture(opts, state);
    return rc;
}

/*
 * An INFO1 loads no key, as on main (issue #903): with the keyloader on, two INFO1s naming the scrambler under key ID 7
 * on a numbered call apply that cipher and key ID, and the working key stays the one a VCALL or an assignment loaded.
 * The call is published with the signalled key ID, but the INFO1 reports no key selection of its own: keyring entry 7
 * (0x2222), which no one loaded, is never named as the key that decrypts; nor by a VCALL held back that republishes the
 * pair. The call keeps the selection its VCALLs recorded.
 */
static int
test_info1_loads_no_key(void) {
    static Event_History_I histories[2];
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (alloc_fixture(&opts, &state) != 0) {
        return 1;
    }
    open_clear_numbered_call(opts, state, histories);
    use_nxdn48_keyloader(opts, state);
    send_outbound_info1(opts, state, 1U, 7U);
    send_outbound_info1(opts, state, 1U, 7U);
    int rc = expect_int("info1-key-cipher", (int)state->nxdn_cipher_type, 1);
    rc |= expect_int("info1-key-kid", (int)state->nxdn_key, 7);
    rc |= expect_int("info1-key-not-loaded", state->R == 0x1234ULL ? 1 : 0, 1);
    dsd_call_snapshot call;
    rc |= expect_int("info1-key-call", dsd_call_state_get(state, 0U, &call), 1);
    rc |= expect_int("info1-key-signalled-kid", (int)call.kid, 7);
    rc |= expect_int("info1-key-no-effective-selection", call.key_selection.effective_id, -1);
    rc |= expect_int("info1-key-no-signalled-source", call.key_selection.source == DSD_CALL_KEY_SIGNALED, 0);
    /* Nor does a VCALL the hysteresis holds back, which loads no key either: a lone clear VCALL republishes the INFO1's
       pair, and still reports no key selection for it. */
    uint8_t bits[96];
    make_vcall_elements(bits, 0x01U, 0x0123U, 0x0456U, 0U, 0U);
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    (void)dsd_call_state_get(state, 0U, &call);
    rc |= expect_int("info1-key-held-back-vcall-pair", (int)call.kid, 7);
    rc |= expect_int("info1-key-held-back-vcall-no-effective-selection", call.key_selection.effective_id, -1);
    rc |= expect_int("info1-key-held-back-vcall-not-loaded", state->R == 0x1234ULL ? 1 : 0, 1);
    free_fixture(opts, state);
    return rc;
}

/*
 * A VCALL reports the key selection its loader actually made, never one rerun against the snapshot (issue #903). With
 * the keyloader on NXDN48 and a key filed under destination 0x0456 (0x4444), a clear VCALL 0x0123 -> 0x0456 opens the
 * call; a scrambler VCALL from the same source to the null destination 0, naming the absent key ID 9, continues it.
 * Its loader finds neither key 9 nor a destination key (0 names no destination), so the working key stays 0x1234 and
 * no key is reported effective, though the call's target is still 0x0456, whose key was never loaded.
 */
static int
test_vcall_reports_the_loaders_choice(void) {
    static Event_History_I histories[2];
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (alloc_fixture(&opts, &state) != 0) {
        return 1;
    }
    open_clear_numbered_call(opts, state, histories);
    use_nxdn48_keyloader(opts, state);
    state->rkey_array[0x0456] = 0x4444ULL;
    uint8_t bits[96];
    make_vcall_elements(bits, 0x01U, 0x0123U, 0U, 1U, 9U);
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    dsd_call_snapshot call;
    int rc = expect_int("loader-choice-call", dsd_call_state_get(state, 0U, &call), 1);
    rc |= expect_int("loader-choice-target-kept", (int)call.ota_target_id, 0x0456);
    rc |= expect_int("loader-choice-scrambler-applied", (int)state->nxdn_cipher_type, 1);
    rc |= expect_int("loader-choice-nothing-loaded", state->R == 0x1234ULL ? 1 : 0, 1);
    rc |= expect_int("loader-choice-recorded", call.key_selection.valid, 1);
    rc |= expect_int("loader-choice-no-effective-key", call.key_selection.effective_id, -1);
    rc |= expect_int("loader-choice-not-the-destination", call.key_selection.source == DSD_CALL_KEY_DESTINATION, 0);
    free_fixture(opts, state);
    return rc;
}

/*
 * The held call keeps the source a naming message gave it (issue #903): under trunking, a Type-C VCALL (a composite
 * control channel frame's FACCH1) from 291 to group 0x0456 binds the held call with source 291; an INFO3 (an RTCH2
 * frame's SCCH) then names talker 03-0123 on the live call, which only the live call takes. A Type-C VCALL of the same
 * group naming no source (0) reconciles the held call again: it keeps 291, the source its own messages named, and the
 * bound call is judged with 291, never with the INFO3's 123.
 */
static int
test_info3_source_stays_out_of_the_held_call(void) {
    static Event_History_I histories[2];
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (alloc_fixture(&opts, &state) != 0) {
        return 1;
    }
    open_clear_numbered_call(opts, state, histories);
    dsd_decode_clock_test_set_ns(1000000000000ULL);
    opts->trunk_enable = 1;
    uint8_t bits[96];
    make_vcall_elements(bits, 0x01U, 291U, 0x0456U, 0U, 0U);
    state->nxdn_frame_channel = (uint8_t)NXDN_FRAME_CHANNEL_COMPOSITE;
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    int rc = expect_int("held-source-bound", (int)state->nxdn_call.valid, 1);
    rc |= expect_int("held-source-verified", (int)state->nxdn_call.source, 291);

    state->last_vc_sync_time = dsd_decode_time(); /* the carrier's voice is live */
    state->nxdn_frame_channel = (uint8_t)NXDN_FRAME_CHANNEL_TYPE_D;
    state->nxdn_frame_type_d = 1U;
    send_outbound_scch(opts, state, 1U);
    dsd_call_snapshot call;
    (void)dsd_call_state_get(state, 0U, &call);
    rc |= expect_int("held-source-info3-names-the-live-talker", (int)call.ota_source_id, 123);

    make_vcall_elements(bits, 0x01U, 0U, 0x0456U, 0U, 0U);
    state->nxdn_frame_channel = (uint8_t)NXDN_FRAME_CHANNEL_COMPOSITE;
    state->nxdn_frame_type_d = 0U;
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    (void)dsd_call_state_get(state, 0U, &call);
    rc |= expect_int("held-source-same-group", (int)state->nxdn_call.target, 0x0456);
    rc |= expect_int("held-source-kept", (int)state->nxdn_call.source, 291);
    rc |= expect_int(
        "held-source-judged-by-its-own",
        (int)nxdn_held_call_policy_source(opts, state, dsd_call_snapshot_transmission(&call), call.ota_source_id), 291);
    free_fixture(opts, state);
    dsd_decode_clock_use_system();
    return rc;
}

/* No SACCH segment held and no RAN decoded yet. */
static void
prepare_sacch_entry_state(dsd_state* state) {
    DSD_MEMSET(state->nxdn_sacch_frame_segment, 1, sizeof(state->nxdn_sacch_frame_segment));
    DSD_MEMSET(state->nxdn_sacch_frame_segcrc, 1, sizeof(state->nxdn_sacch_frame_segcrc));
    state->nxdn_last_ran = (unsigned int)-1;
}

/*
 * The public SACCH entry point (nxdn_deperm.h) decodes the field and commits it at once: what it leaves, and returns,
 * is what the frame decoder's split decode and commit leave, for a superframe segment whose CRC-6 passes (the first of
 * four, RAN 33) and for a field whose CRC fails.
 */
static int
test_sacch_public_entry_decodes_then_commits(void) {
    dsd_opts* opts = NULL;
    dsd_state* entry = NULL;
    dsd_opts* split_opts = NULL;
    dsd_state* split = NULL;
    uint8_t bits[60];
    uint8_t reliab[60];
    uint8_t sacch[26];
    int rc = 0;
    DSD_MEMSET(sacch, 0, sizeof(sacch));
    write_bits_msb(sacch, 0U, 2U, 3U);    /* the first of four segments */
    write_bits_msb(sacch, 2U, 6U, 0x21U); /* RAN 33 */
    write_bits_msb(sacch, 8U, 6U, 0x10U); /* IDLE */
    for (int pattern = 0; pattern < 2; pattern++) {
        if (alloc_fixture(&opts, &entry) != 0) {
            return 1;
        }
        if (alloc_fixture(&split_opts, &split) != 0) {
            free_fixture(opts, entry);
            return 1;
        }
        prepare_sacch_entry_state(entry);
        prepare_sacch_entry_state(split);
        make_sacch_soft_bits(bits, sacch);
        if (pattern == 1) {
            bits[7] ^= 1U;
            bits[19] ^= 1U;
            bits[33] ^= 1U;
            bits[50] ^= 1U;
        }
        DSD_MEMSET(reliab, 200, sizeof(reliab));
        const nxdn_channel_result got = nxdn_deperm_sacch_soft(opts, entry, bits, reliab);
        const nxdn_field_decode field = nxdn_sacch_decode_soft(bits, reliab);
        const nxdn_channel_result want =
            nxdn_handle_sacch(split_opts, split, field.trellis, field.m_data, field.crc, field.check);
        rc |= expect_int("sacch-entry-seed-part", got.seed_part, want.seed_part);
        rc |= expect_int("sacch-entry-ran", (int)entry->nxdn_last_ran, (int)split->nxdn_last_ran);
        rc |=
            expect_int("sacch-entry-segment-crc", entry->nxdn_sacch_frame_segcrc[0], split->nxdn_sacch_frame_segcrc[0]);
        rc |=
            expect_int("sacch-entry-evidence", entry->nxdn_confirm_frame_evidence, split->nxdn_confirm_frame_evidence);
        if (pattern == 0) {
            rc |= expect_int("sacch-entry-checked", field.crc == field.check, 1);
        }
        free_fixture(opts, entry);
        free_fixture(split_opts, split);
    }
    return rc;
}

/*
 * The public SACCH entry point breaks the superframe being assembled at a foreign segment, as the frame decoder does
 * (issue #903): three local segments (1/4 to 3/4) are held, then a CRC-valid superframe segment of another channel's
 * control traffic (dsd_state::nxdn_frame_foreign) arrives. None of the held segments, nor their part index, survives
 * it, so a later local 4/4 can splice no message across the interruption.
 */
static int
test_sacch_public_entry_breaks_the_superframe_at_a_foreign_segment(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    uint8_t bits[60];
    uint8_t reliab[60];
    uint8_t sacch[26];
    if (alloc_fixture(&opts, &state) != 0) {
        return 1;
    }
    prepare_sacch_entry_state(state);
    state->nxdn_sacch_non_superframe = 0;
    DSD_MEMSET(reliab, 200, sizeof(reliab));
    static const uint8_t k_structure[3] = {3U, 2U, 1U}; /* 1/4 .. 3/4 (TS 1-D) */
    for (int i = 0; i < 3; i++) {
        DSD_MEMSET(sacch, 0, sizeof(sacch));
        write_bits_msb(sacch, 0U, 2U, k_structure[i]);
        write_bits_msb(sacch, 2U, 6U, 0x21U); /* RAN 33 */
        write_bits_msb(sacch, 8U, 18U, 0x2AAAAU);
        make_sacch_soft_bits(bits, sacch);
        (void)nxdn_deperm_sacch_soft(opts, state, bits, reliab);
    }
    int rc = expect_int("sacch-foreign-local-segments-held", state->nxdn_sacch_frame_segcrc[2], 0);
    rc |= expect_int("sacch-foreign-local-part-index", state->nxdn_part_of_frame, 2);
    DSD_MEMSET(sacch, 0, sizeof(sacch));
    write_bits_msb(sacch, 0U, 2U, 0U); /* 4/4 of the other channel */
    write_bits_msb(sacch, 2U, 6U, 0x05U);
    make_sacch_soft_bits(bits, sacch);
    state->nxdn_frame_foreign = 1U;
    (void)nxdn_deperm_sacch_soft(opts, state, bits, reliab);
    state->nxdn_frame_foreign = 0U;
    for (int i = 0; i < 4; i++) {
        rc |= expect_int("sacch-foreign-segment-dropped", state->nxdn_sacch_frame_segcrc[i], 1);
    }
    rc |= expect_int("sacch-foreign-part-index-reset", state->nxdn_part_of_frame, 0);
    free_fixture(opts, state);
    return rc;
}

/* What decoding the VCALL @p bits printed, into @p out (empty when nothing was captured). Returns 1, saying so, when
   stderr could not be captured or read back: the caller then inspects nothing. */
static int
capture_vcall_print(dsd_opts* opts, dsd_state* state, const uint8_t bits[96], char* out, size_t out_size) {
    out[0] = '\0';
    dsd_test_capture_stderr cap;
    if (dsd_test_capture_stderr_begin(&cap, "dsdneo_nxdn_vcall_key") != 0) {
        DSD_FPRINTF(stderr, "vcall-print: stderr capture failed\n");
        return 1;
    }
    NXDN_Elements_Content_decode(opts, state, bits, 96U);
    if (dsd_test_capture_stderr_end(&cap) != 0 || dsd_test_capture_stderr_read(&cap, out, out_size) != 0) {
        out[0] = '\0';
        DSD_FPRINTF(stderr, "vcall-print: stderr capture failed\n");
        return 1;
    }
    return 0;
}

/*
 * With --show-keys, a VCALL whose cipher and key ID the hysteresis held back is printed with them, but not with a key
 * value: the working key stays the applied pair's, which is not the key the VCALL named (issue #903). Two VCALLs naming
 * the scrambler under key ID 5 load key 5; a lone VCALL naming DES under key ID 7 prints DES and key ID 7 and no value;
 * its repeat, applied, prints key 7's value.
 */
static int
test_held_back_vcall_prints_no_key_value(void) {
    static Event_History_I histories[2];
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    char out[2048];
    if (alloc_fixture(&opts, &state) != 0) {
        return 1;
    }
    init_sacch2_state(state, histories);
    state->nxdn_confirmed = 1;
    use_nxdn48_keyloader(opts, state);
    state->rkey_array[5] = 0x1111ULL;
    opts->show_keys = 1;
    uint8_t bits[96];
    make_vcall_elements(bits, 0x01U, 0x0123U, 0x0456U, 1U, 5U);
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    int rc = expect_int("vcall-print-key-5-loaded", state->R == 0x1111ULL ? 1 : 0, 1);
    make_vcall_elements(bits, 0x01U, 0x0123U, 0x0456U, 2U, 7U);
    if (capture_vcall_print(opts, state, bits, out, sizeof(out)) != 0) {
        free_fixture(opts, state);
        return 1;
    }
    rc |= expect_int("vcall-print-held-back-names-des-7", strstr(out, "DES - Key ID 7") != NULL, 1);
    rc |= expect_int("vcall-print-held-back-no-value", strstr(out, "Value:") != NULL, 0);
    rc |= expect_int("vcall-print-held-back-no-key-5", strstr(out, "0000000000001111") != NULL, 0);
    if (capture_vcall_print(opts, state, bits, out, sizeof(out)) != 0) {
        free_fixture(opts, state);
        return 1;
    }
    rc |= expect_int("vcall-print-applied-value", strstr(out, "Value: 0000000000002222") != NULL, 1);
    free_fixture(opts, state);
    return rc;
}

/* The last conventional scan activity report (dsd_trunk_scan_hook_nxdn_conventional_activity()). */
static struct {
    int reports;
    uint32_t target;
    uint32_t source;
    int is_private;
    int encrypted;
} g_scan_report;

static void
capture_scan_report(const dsd_opts* opts, const dsd_state* state, uint32_t target, uint32_t source, int is_private,
                    int encrypted, int data_call) {
    (void)opts;
    (void)state;
    (void)data_call;
    g_scan_report.reports++;
    g_scan_report.target = target;
    g_scan_report.source = source;
    g_scan_report.is_private = is_private;
    g_scan_report.encrypted = encrypted;
}

/* Decode the VCALL @p bits and expect one scan report from it, encrypted when @p want_encrypted. */
static int
expect_vcall_scan_encryption(const char* tag, dsd_opts* opts, dsd_state* state, const uint8_t* bits,
                             int want_encrypted) {
    char sub[96];
    g_scan_report.reports = 0;
    NXDN_Elements_Content_decode(opts, state, bits, 96U);
    DSD_SNPRINTF(sub, sizeof sub, "%s-reported", tag);
    int rc = expect_int(sub, g_scan_report.reports, 1);
    DSD_SNPRINTF(sub, sizeof sub, "%s-encrypted", tag);
    rc |= expect_int(sub, g_scan_report.encrypted, want_encrypted);
    return rc;
}

/*
 * The conventional scan activity report judges a VCALL's encryption as --enc-lockout does (issue #903): by the call's
 * own checked indication, never by a cipher the hysteresis carries from an earlier call. After a scrambled DCR call
 * with no key, a clear VCALL of group 0x0789 is held back against the scrambler, as on main, but the call said clear,
 * so it is reported clear and policy may hold the channel for it. A keyless DES call's first VCALL, held back in turn,
 * is not yet reported encrypted; its repeat, once DES is the cipher applied, is.
 */
static int
test_scan_report_takes_the_calls_own_encryption(void) {
    static Event_History_I histories[2];
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (alloc_fixture(&opts, &state) != 0) {
        return 1;
    }
    dsd_call_snapshot dcr;
    int rc = establish_scrambled_dcr_call(opts, state, histories, &dcr);
    use_enc_lockout(opts, state);
    const dsd_trunk_scan_hooks hooks = {.nxdn_conventional_activity = capture_scan_report};
    dsd_trunk_scan_hooks_set(&hooks);
    uint8_t bits[96];
    make_vcall_elements(bits, 0x01U, 0x0123U, 0x0789U, 0U, 0U);
    rc |= expect_vcall_scan_encryption("scan-clear-after-dcr", opts, state, bits, 0);
    rc |= expect_int("scan-clear-after-dcr-scrambler-held", (int)state->nxdn_cipher_type, 1);

    make_vcall_elements(bits, 0x01U, 0x0123U, 0x0456U, 2U, 7U);
    rc |= expect_vcall_scan_encryption("scan-des-held-back", opts, state, bits, 0);
    rc |= expect_vcall_scan_encryption("scan-des-applied", opts, state, bits, 1);
    dsd_trunk_scan_hooks_set(NULL);
    free_fixture(opts, state);
    dsd_decode_clock_use_system();
    return rc;
}

/*
 * The conventional scan activity report names a VCALL's source only when the VCALL names one (issue #903), as the call
 * publication and the held call take it (nxdn_vcall_source()): an interconnect (110) or speed dial (111) call whose
 * Voice Call Option (4) says the source field carries none is reported with source 0, so a radio list row matching
 * those bits never holds or refuses the channel. The same call with Voice Call Option 2 reports its source.
 */
static int
test_scan_report_names_only_a_named_source(void) {
    static Event_History_I histories[2];
    static const uint8_t call_types[2] = {6U, 7U};
    const dsd_trunk_scan_hooks hooks = {.nxdn_conventional_activity = capture_scan_report};
    int rc = 0;
    for (size_t i = 0U; i < sizeof(call_types); i++) {
        for (uint8_t option = 2U; option <= 4U; option = (uint8_t)(option + 2U)) {
            dsd_opts* opts = NULL;
            dsd_state* state = NULL;
            if (alloc_fixture(&opts, &state) != 0) {
                return 1;
            }
            init_sacch2_state(state, histories);
            state->nxdn_confirmed = 1;
            state->synctype = DSD_SYNC_NXDN_POS;
            dsd_trunk_scan_hooks_set(&hooks);
            uint8_t bits[96];
            make_typed_vcall_elements(bits, call_types[i], option, 0x0321U, 0x0456U, 0U, 0U);
            g_scan_report.reports = 0;
            NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
            char tag[64];
            DSD_SNPRINTF(tag, sizeof tag, "scan-source-type-%u-option-%u", (unsigned)call_types[i], (unsigned)option);
            rc |= expect_int(tag, g_scan_report.reports, 1);
            rc |= expect_int(tag, g_scan_report.is_private, 1);
            rc |= expect_int(tag, (int)g_scan_report.source, option < 4U ? 0x0321 : 0);
            dsd_trunk_scan_hooks_set(NULL);
            free_fixture(opts, state);
        }
    }
    return rc;
}

/*
 * The held call's source is the one a checked VCALL named for the transmission (issue #903), learned even before its
 * target: under trunking, a Type-C VCALL from 291 to the null destination 0 names no target to hold; a Type-C VCALL
 * naming no source (0) then names group 1111 on the same call. The held call is group 1111 from 291, and is judged
 * with 291. With @p info3 an INFO3 naming talker 03-0123 comes between them: the live call takes it, the held call
 * never does.
 */
static int
vcall_source_learned_before_its_target(int info3) {
    static Event_History_I histories[2];
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (alloc_fixture(&opts, &state) != 0) {
        return 1;
    }
    init_sacch2_state(state, histories);
    state->nxdn_confirmed = 1;
    state->synctype = DSD_SYNC_NXDN_POS;
    dsd_decode_clock_test_set_ns(1000000000000ULL);
    opts->trunk_enable = 1;
    uint8_t bits[96];
    make_vcall_elements(bits, 0x01U, 291U, 0U, 0U, 0U);
    state->nxdn_frame_channel = (uint8_t)NXDN_FRAME_CHANNEL_COMPOSITE;
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    const char* tag = info3 ? "source-before-target-info3" : "source-before-target";
    char sub[96];
    DSD_SNPRINTF(sub, sizeof sub, "%s-nothing-held", tag);
    int rc = expect_int(sub, (int)state->nxdn_call.valid, 0);
    if (info3) {
        state->last_vc_sync_time = dsd_decode_time(); /* the carrier's voice is live */
        state->nxdn_frame_channel = (uint8_t)NXDN_FRAME_CHANNEL_TYPE_D;
        state->nxdn_frame_type_d = 1U;
        send_outbound_scch(opts, state, 1U);
        dsd_call_snapshot live;
        (void)dsd_call_state_get(state, 0U, &live);
        DSD_SNPRINTF(sub, sizeof sub, "%s-live-talker", tag);
        rc |= expect_int(sub, (int)live.ota_source_id, 123);
        state->nxdn_frame_channel = (uint8_t)NXDN_FRAME_CHANNEL_COMPOSITE;
        state->nxdn_frame_type_d = 0U;
    }

    make_vcall_elements(bits, 0x01U, 0U, 1111U, 0U, 0U);
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    dsd_call_snapshot call;
    (void)dsd_call_state_get(state, 0U, &call);
    DSD_SNPRINTF(sub, sizeof sub, "%s-held-group", tag);
    rc |= expect_int(sub, (int)state->nxdn_call.valid && state->nxdn_call.target == 1111U, 1);
    DSD_SNPRINTF(sub, sizeof sub, "%s-held-source", tag);
    rc |= expect_int(sub, (int)state->nxdn_call.source, 291);
    DSD_SNPRINTF(sub, sizeof sub, "%s-judged-by-the-vcall-source", tag);
    rc |= expect_int(
        sub, (int)nxdn_held_call_policy_source(opts, state, dsd_call_snapshot_transmission(&call), call.ota_source_id),
        291);
    free_fixture(opts, state);
    dsd_decode_clock_use_system();
    return rc;
}

static int
test_vcall_source_learned_before_its_target(void) {
    return vcall_source_learned_before_its_target(0) | vcall_source_learned_before_its_target(1);
}

/* Two checked DES VCALLs under key ID 7 naming neither party, with the keyloader on NXDN48: they open an unnamed
 * epoch, apply DES and load keyring entry 7, which the epoch reports as the effective key. */
static int
open_party_less_des_epoch(dsd_opts* opts, dsd_state* state, Event_History_I* histories, dsd_call_snapshot* call) {
    init_sacch2_state(state, histories);
    dsd_decode_clock_test_set_ns(1000000000000ULL);
    state->nxdn_confirmed = 1;
    use_nxdn48_keyloader(opts, state);
    uint8_t bits[96];
    make_vcall_elements(bits, 0x01U, 0U, 0U, 2U, 7U);
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    int rc = expect_int("party-less-des-epoch", dsd_call_state_get(state, 0U, call), 1);
    rc |= expect_int("party-less-des-epoch-algid", (int)call->algid, 2);
    rc |= expect_int("party-less-des-epoch-effective-key", call->key_selection.effective_id, 7);
    rc |= expect_int("party-less-des-epoch-key-loaded", state->R == 0x2222ULL ? 1 : 0, 1);
    return rc;
}

/*
 * The epoch a DCR call takes over is withdrawn from what VCALLs naming no party published on it (issue #903) as soon
 * as the first checked Call segment names it "JPN DCR", before the event layer sees the DCR call: the first of a
 * four-part scrambled Call publishes no ALG ID, key ID, received field, effective key, classification or audio
 * permission of the DES VCALLs, though the decoder still applies DES and its key (the working cipher carries, as on
 * main). A single-frame Call naming a reserved cipher leaves no effective key either.
 */
static int
test_dcr_identification_withdraws_inherited_crypto(void) {
    static Event_History_I histories[2];
    static const uint8_t m_data[5] = {0U};
    int rc = 0;
    for (int reserved = 0; reserved <= 1; reserved++) {
        dsd_opts* opts = NULL;
        dsd_state* state = NULL;
        if (alloc_fixture(&opts, &state) != 0) {
            return 1;
        }
        dsd_call_snapshot call;
        rc |= open_party_less_des_epoch(opts, state, histories, &call);
        const uint64_t unnamed = call.epoch;
        uint8_t trellis[32];
        if (reserved) {
            make_sacch2_trellis(trellis, 1U, 0U, 0x01U);
            write_bits_msb(trellis, 8U, 2U, 0x03U); // cipher: reserved
        } else {
            make_sacch2_trellis(trellis, 0U, 3U, 0x01U); /* the first of a four-part Call */
            write_bits_msb(trellis, 8U, 2U, 0x01U);      // cipher: scrambler
        }
        nxdn_confirm_begin_frame(state);
        state->symbolcnt += 192U; /* the next frame */
        nxdn_handle_sacch2(opts, state, trellis, m_data, 0x2AU, 0x2AU);
        const char* tag = reserved ? "dcr-reserved" : "dcr-first-segment";
        char sub[96];
        DSD_SNPRINTF(sub, sizeof sub, "%s-call", tag);
        rc |= expect_int(sub, dsd_call_state_get(state, 0U, &call), 1);
        DSD_SNPRINTF(sub, sizeof sub, "%s-same-epoch", tag);
        rc |= expect_int(sub, call.epoch == unnamed, 1);
        DSD_SNPRINTF(sub, sizeof sub, "%s-text", tag);
        rc |= expect_str(sub, call.target_text, "JPN DCR");
        DSD_SNPRINTF(sub, sizeof sub, "%s-algid", tag);
        rc |= expect_int(sub, (int)call.algid, reserved ? 3 : 0);
        DSD_SNPRINTF(sub, sizeof sub, "%s-no-kid", tag);
        rc |= expect_int(sub, (int)call.kid, 0);
        DSD_SNPRINTF(sub, sizeof sub, "%s-nothing-received", tag);
        rc |= expect_int(sub, (int)call.crypto_received, 0);
        DSD_SNPRINTF(sub, sizeof sub, "%s-no-signalled-key", tag);
        rc |= expect_int(sub, call.key_selection.signaled_id, 0);
        DSD_SNPRINTF(sub, sizeof sub, "%s-no-effective-key", tag);
        rc |= expect_int(sub, call.key_selection.effective_id, -1);
        DSD_SNPRINTF(sub, sizeof sub, "%s-no-inherited-class", tag);
        rc |= expect_int(sub, (int)call.crypto, DSD_CALL_CRYPTO_UNKNOWN);
        DSD_SNPRINTF(sub, sizeof sub, "%s-no-inherited-permission", tag);
        rc |= expect_int(sub, (int)call.audio_permitted, 0);
        DSD_SNPRINTF(sub, sizeof sub, "%s-des-still-applied", tag);
        rc |= expect_int(sub, (int)state->nxdn_cipher_type, 2);
        DSD_SNPRINTF(sub, sizeof sub, "%s-key-still-loaded", tag);
        rc |= expect_int(sub, state->R == 0x2222ULL ? 1 : 0, 1);
        free_fixture(opts, state);
    }
    dsd_decode_clock_use_system();
    return rc;
}

/*
 * A DCR call's classification and audio permission describe the cipher the decoder applies (issue #903,
 * dsd_nxdn_voice_crypto_class()), its ALG ID the Call's own field: when a Call names the scrambler while the hysteresis
 * still applies the DES a party-less VCALL established, with its key loaded, the call is the scrambler's (ALG 1), and
 * decryptable, audio permitted, as the vocoder plays it.
 */
static int
test_dcr_audio_follows_the_applied_cipher(void) {
    static Event_History_I histories[2];
    static const uint8_t m_data[5] = {0U};
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (alloc_fixture(&opts, &state) != 0) {
        return 1;
    }
    dsd_call_snapshot call;
    int rc = open_party_less_des_epoch(opts, state, histories, &call);
    rc |= expect_int("dcr-audio-des-key-present", dsd_key_scalar_present(state, 0), 1);
    uint8_t trellis[32];
    make_sacch2_trellis(trellis, 1U, 0U, 0x01U);
    write_bits_msb(trellis, 8U, 2U, 0x01U); // cipher: scrambler
    nxdn_confirm_begin_frame(state);
    state->symbolcnt += 192U; /* the next frame */
    nxdn_handle_sacch2(opts, state, trellis, m_data, 0x2AU, 0x2AU);
    (void)dsd_call_state_get(state, 0U, &call);
    rc |= expect_str("dcr-audio-text", call.target_text, "JPN DCR");
    rc |= expect_int("dcr-audio-des-applied", (int)state->nxdn_cipher_type, 2);
    rc |= expect_int("dcr-audio-own-algid", (int)call.algid, 1);
    rc |= expect_int("dcr-audio-decryptable", (int)call.crypto, DSD_CALL_CRYPTO_DECRYPTABLE);
    rc |= expect_int("dcr-audio-permitted", (int)call.audio_permitted, 1);
    free_fixture(opts, state);
    dsd_decode_clock_use_system();
    return rc;
}

/*
 * A VCALL_IV publishes no key ID of a released call (issue #903): a DES call under key ID 7 ends at a checked release,
 * and voice opens the next call before its VCALL, and a VCALL_IV arrives. No message of the new call named a key ID,
 * so the IV is published with none, whatever cipher the decoder carries: a TX_REL (@p release 0x08) resets the cipher
 * as on main and leaves the key ID; a TX_REL_EX (0x07) leaves both; a forced scrambler (@p forced) re-applies a cipher
 * with no key ID observed.
 */
static int
vcall_iv_publishes_no_released_key_id(uint8_t release, int forced) {
    static Event_History_I histories[2];
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (alloc_fixture(&opts, &state) != 0) {
        return 1;
    }
    char tag[64];
    DSD_SNPRINTF(tag, sizeof tag, "released-kid-%02X%s", release, forced ? "-forced" : "");
    char sub[96];
    open_clear_numbered_call(opts, state, histories);
    uint8_t bits[96];
    make_vcall_elements(bits, 0x01U, 0x0123U, 0x0456U, 2U, 7U);
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    DSD_SNPRINTF(sub, sizeof sub, "%s-des-applied", tag);
    int rc = expect_int(sub, (int)state->nxdn_cipher_type, 2);
    make_vcall_elements(bits, release, 0x0123U, 0x0456U, 0U, 0U);
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    dsd_call_snapshot call;
    (void)dsd_call_state_get(state, 0U, &call);
    DSD_SNPRINTF(sub, sizeof sub, "%s-call-ended", tag);
    rc |= expect_int(sub, call.phase != DSD_CALL_PHASE_ACTIVE, 1);
    if (release == 0x08U) {
        DSD_SNPRINTF(sub, sizeof sub, "%s-cipher-reset", tag);
        rc |= expect_int(sub, (int)state->nxdn_cipher_type, 0);
    }
    if (forced) {
        state->M = 1;
        nxdn_cipher_force(state, 0x1U); /* -4, as the frame decoder applies it */
    }

    /* The vocoder opens an identity-less call for the next transmission's voice (mark_vocoder_call_media()). */
    const dsd_call_observation voice = {.protocol = DSD_SYNC_NXDN_POS, .slot = 0U, .kind = DSD_CALL_KIND_VOICE};
    DSD_SNPRINTF(sub, sizeof sub, "%s-voice-call", tag);
    rc |= expect_int(sub, dsd_call_state_observe(state, &voice, DSD_CALL_BOUNDARY_BEGIN), 1);
    DSD_MEMSET(bits, 0, sizeof(bits));
    write_bits_msb(bits, 2U, 6U, 0x03U); /* VCALL_IV */
    write_bits_msb(bits, 8U, 32U, 0x00000000U);
    write_bits_msb(bits, 40U, 32U, 0x000D0000U);
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    (void)dsd_call_state_get(state, 0U, &call);
    DSD_SNPRINTF(sub, sizeof sub, "%s-new-call", tag);
    rc |= expect_int(sub, call.phase == DSD_CALL_PHASE_ACTIVE, 1);
    DSD_SNPRINTF(sub, sizeof sub, "%s-iv-published", tag);
    rc |= expect_int(sub, call.mi == 0xD0000ULL ? 1 : 0, 1);
    if (release == 0x08U && !forced) {
        DSD_SNPRINTF(sub, sizeof sub, "%s-algid", tag);
        rc |= expect_int(sub, (int)call.algid, 0);
    }
    DSD_SNPRINTF(sub, sizeof sub, "%s-no-kid", tag);
    rc |= expect_int(sub, (int)call.kid, 0);
    DSD_SNPRINTF(sub, sizeof sub, "%s-no-signalled-key", tag);
    rc |= expect_int(sub, call.key_selection.signaled_id, 0);
    free_fixture(opts, state);
    return rc;
}

/* The VCALL_IV of the call a DES VCALL under key ID 7 named publishes that key ID (the positive control). */
static int
vcall_iv_publishes_its_calls_key_id(void) {
    static Event_History_I histories[2];
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (alloc_fixture(&opts, &state) != 0) {
        return 1;
    }
    open_clear_numbered_call(opts, state, histories);
    uint8_t bits[96];
    make_vcall_elements(bits, 0x01U, 0x0123U, 0x0456U, 2U, 7U);
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    DSD_MEMSET(bits, 0, sizeof(bits));
    write_bits_msb(bits, 2U, 6U, 0x03U); /* VCALL_IV */
    write_bits_msb(bits, 40U, 32U, 0x000D0000U);
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    dsd_call_snapshot call;
    (void)dsd_call_state_get(state, 0U, &call);
    int rc = expect_int("own-kid-iv-published", call.mi == 0xD0000ULL ? 1 : 0, 1);
    rc |= expect_int("own-kid-algid", (int)call.algid, 2);
    rc |= expect_int("own-kid-kid", (int)call.kid, 7);
    rc |= expect_int("own-kid-signalled-key", call.key_selection.signaled_id, 7);
    free_fixture(opts, state);
    return rc;
}

static int
test_vcall_iv_publishes_no_released_key_id(void) {
    return vcall_iv_publishes_no_released_key_id(0x08U, 0) | vcall_iv_publishes_no_released_key_id(0x07U, 0)
           | vcall_iv_publishes_no_released_key_id(0x08U, 1) | vcall_iv_publishes_its_calls_key_id();
}

/*
 * The epoch a DCR call takes over keeps no class or service a VCALL naming no party gave it (issue #903): two checked
 * private emergency VCALLs naming neither party open an unnamed private emergency epoch, and the first checked segment
 * of a four-part DCR Call makes it the DCR call, a generic voice call with no service metadata. A further such VCALL
 * heard during the DCR call gives it neither back.
 */
static int
test_dcr_identification_withdraws_inherited_class_and_service(void) {
    static Event_History_I histories[2];
    static const uint8_t m_data[5] = {0U};
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (alloc_fixture(&opts, &state) != 0) {
        return 1;
    }
    init_sacch2_state(state, histories);
    dsd_decode_clock_test_set_ns(1000000000000ULL);
    state->nxdn_confirmed = 1;
    state->synctype = DSD_SYNC_NXDN_POS;
    uint8_t bits[96];
    make_typed_vcall_elements(bits, 4U, 2U, 0U, 0U, 0U, 0U); /* a private call naming neither party */
    write_bits_msb(bits, 8U, 8U, 0x80U);                     /* CC option: emergency */
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    dsd_call_snapshot call;
    int rc = expect_int("party-less-private-call", dsd_call_state_get(state, 0U, &call), 1);
    rc |= expect_int("party-less-private-kind", (int)call.kind, DSD_CALL_KIND_PRIVATE_VOICE);
    rc |= expect_int("party-less-private-emergency", (int)call.emergency, 1);
    const uint64_t unnamed = call.epoch;

    uint8_t trellis[32];
    make_sacch2_trellis(trellis, 0U, 3U, 0x01U); /* the first of a four-part Call */
    nxdn_confirm_begin_frame(state);
    state->symbolcnt += 192U; /* the next frame */
    nxdn_handle_sacch2(opts, state, trellis, m_data, 0x2AU, 0x2AU);
    rc |= expect_int("dcr-takeover-call", dsd_call_state_get(state, 0U, &call), 1);
    rc |= expect_int("dcr-takeover-same-epoch", call.epoch == unnamed, 1);
    rc |= expect_str("dcr-takeover-text", call.target_text, "JPN DCR");
    rc |= expect_int("dcr-takeover-generic-voice", (int)call.kind, DSD_CALL_KIND_VOICE);
    rc |= expect_int("dcr-takeover-no-emergency", (int)call.emergency, 0);
    rc |= expect_int("dcr-takeover-no-service-options", (int)call.service_options, 0);
    rc |= expect_int("dcr-takeover-no-service-metadata", (int)call.has_service_metadata, 0);

    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    rc |= expect_int("dcr-party-less-vcall-call", dsd_call_state_get(state, 0U, &call), 1);
    rc |= expect_int("dcr-party-less-vcall-same-epoch", call.epoch == unnamed, 1);
    rc |= expect_int("dcr-party-less-vcall-generic-voice", (int)call.kind, DSD_CALL_KIND_VOICE);
    rc |= expect_int("dcr-party-less-vcall-no-emergency", (int)call.emergency, 0);
    rc |= expect_int("dcr-party-less-vcall-no-service-metadata", (int)call.has_service_metadata, 0);
    free_fixture(opts, state);
    dsd_decode_clock_use_system();
    return rc;
}

/*
 * A DCR call a sync loss ended and the next checked Call segment reopens is the same transmission (issue #903): it
 * keeps the crypto its own Call published, the scrambler received, which only a DCR call newly taking over an epoch
 * withdraws.
 */
static int
test_reacquired_dcr_call_keeps_its_crypto(void) {
    static Event_History_I histories[2];
    static const uint8_t m_data[5] = {0U};
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (alloc_fixture(&opts, &state) != 0) {
        return 1;
    }
    dsd_call_snapshot dcr;
    int rc = establish_scrambled_dcr_call(opts, state, histories, &dcr);
    rc |= expect_int("reacquired-dcr-algid-before", (int)dcr.algid, 1);
    rc |= expect_int("reacquired-dcr-encrypted-before", (int)dcr.enc_received, 1);
    (void)dsd_call_state_end_ex(state, 0U, dsd_decode_now_mono_s(), DSD_CALL_END_SYNC_LOSS);
    dsd_decode_clock_test_set_ns(1000200000000ULL); /* 0.2 s later: inside the reacquisition window */
    uint8_t trellis[32];
    make_sacch2_trellis(trellis, 0U, 3U, 0x01U); /* the first of a four-part Call */
    nxdn_confirm_begin_frame(state);
    state->symbolcnt += 192U; /* the next frame */
    nxdn_handle_sacch2(opts, state, trellis, m_data, 0x2AU, 0x2AU);
    dsd_call_snapshot call;
    rc |= expect_int("reacquired-dcr-call", dsd_call_state_get(state, 0U, &call), 1);
    rc |= expect_int("reacquired-dcr-active", call.phase == DSD_CALL_PHASE_ACTIVE, 1);
    rc |= expect_int("reacquired-dcr-same-transmission",
                     dsd_call_snapshot_transmission(&call) == dsd_call_snapshot_transmission(&dcr), 1);
    rc |= expect_int("reacquired-dcr-algid", (int)call.algid, 1);
    rc |= expect_int("reacquired-dcr-encrypted", (int)call.enc_received, 1);
    rc |= expect_int("reacquired-dcr-crypto", (int)call.crypto, (int)dcr.crypto);
    free_fixture(opts, state);
    dsd_decode_clock_use_system();
    return rc;
}

/*
 * A DCR call's key availability is the applied cipher's (issue #903), as its classification is: with an AES call
 * established by two party-less AES VCALLs, a complete AES key and no scalar key, a single-frame Call naming the
 * scrambler is held at AES. It is decryptable, audio permitted, and its working key is available.
 */
static int
test_dcr_key_availability_follows_the_applied_cipher(void) {
    static Event_History_I histories[2];
    static const uint8_t m_data[5] = {0U};
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (alloc_fixture(&opts, &state) != 0) {
        return 1;
    }
    init_sacch2_state(state, histories);
    dsd_decode_clock_test_set_ns(1000000000000ULL);
    state->nxdn_confirmed = 1;
    state->synctype = DSD_SYNC_NXDN_POS;
    state->A1[0] = 0x1111111111111111ULL;
    state->A2[0] = 0x2222222222222222ULL;
    state->A3[0] = 0x3333333333333333ULL;
    state->A4[0] = 0x4444444444444444ULL;
    state->aes_key_loaded[0] = 1;
    state->aes_key_segments[0] = 4U;
    uint8_t bits[96];
    make_vcall_elements(bits, 0x01U, 0U, 0U, 3U, 7U);
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    NXDN_Elements_Content_decode(opts, state, bits, sizeof(bits));
    int rc = expect_int("dcr-aes-applied", (int)state->nxdn_cipher_type, 3);
    rc |= expect_int("dcr-aes-no-scalar", dsd_key_scalar_present(state, 0), 0);
    uint8_t trellis[32];
    make_sacch2_trellis(trellis, 1U, 0U, 0x01U);
    write_bits_msb(trellis, 8U, 2U, 0x01U); // cipher: scrambler
    nxdn_confirm_begin_frame(state);
    state->symbolcnt += 192U; /* the next frame */
    nxdn_handle_sacch2(opts, state, trellis, m_data, 0x2AU, 0x2AU);
    dsd_call_snapshot call;
    (void)dsd_call_state_get(state, 0U, &call);
    rc |= expect_str("dcr-aes-text", call.target_text, "JPN DCR");
    rc |= expect_int("dcr-aes-held", (int)state->nxdn_cipher_type, 3);
    rc |= expect_int("dcr-aes-decryptable", (int)call.crypto, DSD_CALL_CRYPTO_DECRYPTABLE);
    rc |= expect_int("dcr-aes-permitted", (int)call.audio_permitted, 1);
    rc |= expect_int("dcr-aes-key-available", call.key_selection.available, 1);
    free_fixture(opts, state);
    dsd_decode_clock_use_system();
    return rc;
}

int
main(void) {
    int rc = 0;

    rc |= test_depermute_matrices();
    rc |= test_depuncture_12_5();
    rc |= test_depuncture_16_9();
    rc |= test_depuncture_12_group();
    rc |= test_crc_helpers();
    rc |= test_bit_window_and_state_helpers();
    rc |= test_sacch_state_update();
    rc |= test_sacch2_state_update();
    rc |= test_sacch2_dcr_and_named_calls_stay_apart();
    rc |= test_sacch2_dcr_and_source_only_calls_stay_apart();
    rc |= test_sacch2_release_ends_an_nxdn_call_only();
    rc |= test_ran_after_dcr_stand_in_is_an_access_code();
    rc |= test_cac_crc_failure_reset();
    rc |= test_cac_fail_run_on_conventional_scan_keeps_anchor();
    rc |= test_pich_tch_dcr_csm_alias_state();
    rc |= test_dcr_end_leaves_a_named_calls_voice();
    rc |= test_facch1_crc_gates_element_decode();
    rc |= test_facch1_copy_that_confirms_publishes();
    rc |= test_facch2_udch_crc_state_update();
    rc |= test_confirming_frame_reports_its_ran_to_search();
    rc |= test_facch3_udch2_crc_state_update();
    rc |= test_facch3_udch2_public_entry_decodes_then_commits();
    rc |= test_sacch_public_entry_decodes_then_commits();
    rc |= test_sacch_public_entry_breaks_the_superframe_at_a_foreign_segment();
    rc |= test_facch3_udch2_split_block_storage_and_crc_gate();
    rc |= test_scch_crc_gates_scrambler_reload();
    rc |= test_scch_undefined_content_confirms_nothing();
    rc |= test_standalone_scch_layout_evidence_is_gated();
    rc |= test_nxdn_history_mi_only_from_received_iv();
    rc |= test_sacch_superframe_position_stays_with_the_frame();
    rc |= test_nxdn_keeps_the_shared_register();
    rc |= test_quarantined_info1_keeps_the_applied_key();
    rc |= test_held_back_vcall_loads_no_key();
    rc |= test_info1_during_a_dcr_call_is_neither_applied_nor_held();
    rc |= test_info1_loads_no_key();
    rc |= test_vcall_reports_the_loaders_choice();
    rc |= test_info3_source_stays_out_of_the_held_call();
    rc |= test_no_other_cipher_is_published_on_a_dcr_call();
    rc |= test_dcr_epoch_withdraws_party_less_vcall_crypto();
    rc |= test_dcr_key_is_reported_as_the_working_key();
    rc |= test_vcall_iv_during_a_dcr_call_is_not_the_dcr_calls();
    rc |= test_vcall_after_a_dcr_call_takes_its_own_cipher();
    rc |= test_party_less_vcalls_lock_out_no_next_call();
    rc |= test_clear_call_after_a_dcr_call_is_not_locked_out();
    rc |= test_dcr_end_leaves_the_cipher_to_the_hysteresis();
    rc |= test_repeater_status_keeps_the_dcr_cipher();
    rc |= test_dcr_publication_carries_no_preceding_iv();
    rc |= test_held_back_vcall_prints_no_key_value();
    rc |= test_scan_report_takes_the_calls_own_encryption();
    rc |= test_scan_report_names_only_a_named_source();
    rc |= test_vcall_source_learned_before_its_target();
    rc |= test_dcr_identification_withdraws_inherited_crypto();
    rc |= test_dcr_audio_follows_the_applied_cipher();
    rc |= test_vcall_iv_publishes_no_released_key_id();
    rc |= test_dcr_identification_withdraws_inherited_class_and_service();
    rc |= test_reacquired_dcr_call_keeps_its_crypto();
    rc |= test_dcr_key_availability_follows_the_applied_cipher();
    rc |= test_lich48_reading_by_checked_content();
    rc |= test_lich48_probes_decode_in_any_order();
    rc |= test_nxdn_conv_encode_round_trips();
    rc |= test_sent_bits_changed_counts_flips();
    rc |= test_lich48_pick_compares_shares();
    rc |= test_lich48_both_readings_check();
    rc |= test_lich48_erased_bits_decide_nothing();
    rc |= test_lich48_soft_checked_fields_contest();
    rc |= test_soft_costs_left_for_a_hard_decode();
    rc |= test_facch2_after_an_odd_length_decode();
    rc |= test_dcr_superframe_interruptions();
    rc |= test_data_header_keeps_the_sacch_superframe();

    if (rc == 0) {
        printf("NXDN_DEPERM_PRIMITIVES: OK\n");
    }
    return rc;
}
