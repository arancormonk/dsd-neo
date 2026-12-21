// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* The DMR RAS burst signature: under -F a burst is accepted as RAS only when its BPTC decodes to a codeword within
 * distance 4 whose reserved bits are set and whose standard check fails, with the per-layout Hytera exclusion; the
 * accepted payload is that codeword's. A signature burst of a confirmed layout whose keyed check matches under the
 * default access key is checked content instead, with or without -F. Bursts go through the real burst handler,
 * BPTC-encoded. */

#include <dsd-neo/core/bit_packing.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/crc_provenance.h>
#include <dsd-neo/core/enc_lockout.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/received_identity.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/fec/block_codes.h>
#include <dsd-neo/fec/bptc.h>
#include <dsd-neo/protocol/dmr/dmr.h>
#include <dsd-neo/protocol/dmr/dmr_utils_api.h>
#include <dsd-neo/runtime/signal_search_hooks.h>
#include <dsd-neo/runtime/trunk_scan_hooks.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dmr_bptc_test_encoder.h"
#include "dmr_crc_provenance.h"
#include "dmr_ras_mac.h"
#include "dmr_rs_test_encoder.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/state_fwd.h"
#include "test_support.h"

static int
check(int ok, const char* expression, const char* tag, int line) {
    if (!ok) {
        DSD_FPRINTF(stderr, "FAIL line %d (%s): %s\n", line, tag, expression);
    }
    return !ok;
}

#define CHECK(tag, expression) (failed |= check((expression), #expression, (tag), __LINE__))

/* Connect Plus adjacent-sites CSBK from the dmr_t3_cc fixture: its CRC passes with R = 0. Dispatched as a checked (or
   RAS-accepted) CSBK it prints the site list, so the line shows which payload reached the decoder. */
static const uint8_t k_csbk[12] = {0x81, 0x06, 0x04, 0x05, 0x07, 0x0C, 0x0D, 0x00, 0x00, 0x02, 0xA7, 0xC7};
static const char k_csbk_sites[] = "Connect Plus Adjacent Sites: 4; 5; 7; 12; 13;";

static const uint8_t k_r_none[3] = {0, 0, 0};
static const uint8_t k_r_ras[3] = {0, 0, 1}; // BPTC reserved bits = 4, the value RAS systems send

typedef struct {
    dsd_opts* opts;
    dsd_state* state;
    char out[8192];
} burst_rig;

static int
rig_open(burst_rig* rig, int relaxed) {
    rig->opts = calloc(1, sizeof(*rig->opts));
    rig->state = calloc(1, sizeof(*rig->state));
    if (rig->opts == NULL || rig->state == NULL) {
        free(rig->opts);
        free(rig->state);
        return 1;
    }
    // -F clears aggressive_framesync and sets the relaxed default; strict CRC is the default configuration.
    rig->opts->aggressive_framesync = relaxed ? 0 : 1;
    rig->opts->dmr_crc_relaxed_default = relaxed ? 1 : 0;
    rig->state->dmr_stereo = 1;
    rig->state->lastsynctype = DSD_SYNC_DMR_BS_VOICE_POS;
    rig->state->dmr_color_code = 16;
    rig->out[0] = '\0';
    return 0;
}

static void
rig_close(burst_rig* rig) {
    dsd_state_ext_free_all(rig->state);
    free(rig->opts);
    free(rig->state);
    rig->opts = NULL;
    rig->state = NULL;
}

/* Flips deinterleaved bit @p bit (0..195) in the interleaved burst. */
static void
flip_deinterleaved(uint8_t info[196], size_t bit) {
    for (size_t i = 0; i < 196U; i++) {
        if (BPTCDeInterleavingIndex[i] == bit) {
            info[i] ^= 1U;
            return;
        }
    }
}

/* Sends @p bytes with reserved bits @p r as a BPTC burst of type @p databurst, the listed deinterleaved bits flipped,
   and captures what the handler printed. */
static int
rig_send(burst_rig* rig, const uint8_t bytes[12], const uint8_t r[3], const size_t* flips, size_t flip_count,
         uint8_t databurst) {
    uint8_t bits[96];
    uint8_t info[196];
    dsd_unpack_bytes_to_bits(bytes, 12U, bits, sizeof bits, 12U);
    dmr_test_encode_bptc_196x96(bits, r, info);
    for (size_t i = 0; i < flip_count; i++) {
        flip_deinterleaved(info, flips[i]);
    }
    dsd_test_capture_stderr cap;
    if (dsd_test_capture_stderr_begin(&cap, "dmr_ras_sig") != 0) {
        return 1;
    }
    dmr_data_burst_handler(rig->opts, rig->state, info, databurst, NULL);
    if (dsd_test_capture_stderr_end(&cap) != 0) {
        return 1;
    }
    if (dsd_test_capture_stderr_read(&cap, rig->out, sizeof rig->out) != 0) {
        return 1;
    }
    (void)remove(cap.path);
    return 0;
}

/* Opens a rig and sends one burst through it; on failure nothing is left open. */
static int
rig_start(burst_rig* rig, int relaxed, const uint8_t bytes[12], const uint8_t r[3], const size_t* flips,
          size_t flip_count, uint8_t databurst) {
    if (rig_open(rig, relaxed) != 0) {
        return 1;
    }
    if (rig_send(rig, bytes, r, flips, flip_count, databurst) != 0) {
        rig_close(rig);
        return 1;
    }
    return 0;
}

/* Rewrites the 16-bit CRC (bytes 10..11) under @p mask, broken by one bit when @p broken. */
static void
set_crc16(uint8_t bytes[12], uint16_t mask, int broken) {
    uint8_t bits[96];
    dsd_unpack_bytes_to_bits(bytes, 12U, bits, sizeof bits, 12U);
    uint16_t crc = (uint16_t)(ComputeCrcCCITT(bits) ^ mask);
    if (broken) {
        crc ^= 0x0001U;
    }
    bytes[10] = (uint8_t)(crc >> 8);
    bytes[11] = (uint8_t)crc;
}

static int
has(const burst_rig* rig, const char* needle) {
    return strstr(rig->out, needle) != NULL;
}

/* One error per row and column (matrix bit = 1 + 15 * row + column): the codeword decoder reaches the original at
   distance n. */
static const size_t k_scattered[5] = {4, 20, 36, 52, 68};

/* Noise on a non-RAS control channel: a clean CSBK (R = 0) with four errors. Bits 1/12/31/42 lead the decoder to a
   codeword at distance 5 with R = 4 and a failed CRC; 1/2/16/17 to one at distance 5 with R = 6. Neither is RAS, and the
   CSBK is not dispatched. Bits 1/12/136/162 (two of them in the column-parity rows, which the decoder corrects) reach the
   original codeword: an ordinary CSBK whose CRC passes, never RAS. */
static int
test_noise_csbk_not_ras(void) {
    static const size_t far_bits[4] = {1, 12, 31, 42};
    static const size_t wrong[4] = {1, 2, 16, 17};
    static const size_t recovered[4] = {1, 12, 136, 162};
    const size_t* patterns[2] = {far_bits, wrong};
    static const char* tags[2] = {"noise 1/12/31/42", "noise 1/2/16/17"};
    int failed = 0;
    for (size_t p = 0; p < 2; p++) {
        burst_rig rig;
        if (rig_start(&rig, 1, k_csbk, k_r_none, patterns[p], 4U, 0x03) != 0) {
            return 1;
        }
        CHECK(tags[p], !has(&rig, "-RAS"));
        CHECK(tags[p], has(&rig, "(CRC ERR)"));
        CHECK(tags[p], !has(&rig, "Connect Plus Adjacent Sites"));
        rig_close(&rig);
    }
    burst_rig rig;
    if (rig_start(&rig, 1, k_csbk, k_r_none, recovered, 4U, 0x03) != 0) {
        return 1;
    }
    CHECK("noise 1/12/136/162", !has(&rig, "-RAS"));
    CHECK("noise 1/12/136/162", !has(&rig, "(CRC ERR)"));
    CHECK("noise 1/12/136/162 recovered", has(&rig, k_csbk_sites));
    rig_close(&rig);
    return failed;
}

/* A RAS CSBK: the CRC fails against the standard mask, R = 4. Under -F it is accepted from a clean codeword or one at
   distance 1 to 4, and the payload dispatched is the codeword's: with bits 29/74/75/90 flipped the ordinary extractor
   returns payload bits 18/51/62 wrong (adjacent site 36 for 4) while the codeword is the original at distance 4. At
   distance 5 it is not accepted, and without -F nothing is. The scattered errors (one per row and column) are each
   corrected by their row, so every distance 0..4 lands on the original codeword. */
static int
test_ras_csbk_distance_gate(void) {
    static const size_t adversarial[4] = {29, 74, 75, 90};
    uint8_t ras[12];
    DSD_MEMCPY(ras, k_csbk, sizeof ras);
    ras[11] ^= 0x01U;
    int failed = 0;

    static const char* const distance_tags[5] = {"RAS CSBK clean", "RAS CSBK distance 1", "RAS CSBK distance 2",
                                                 "RAS CSBK distance 3", "RAS CSBK distance 4"};
    for (size_t n = 0; n <= 4; n++) {
        burst_rig rig;
        if (rig_start(&rig, 1, ras, k_r_ras, k_scattered, n, 0x03) != 0) {
            return 1;
        }
        CHECK(distance_tags[n], has(&rig, "-RAS"));
        CHECK(distance_tags[n], has(&rig, k_csbk_sites));
        CHECK(distance_tags[n], !has(&rig, "(CRC ERR)"));
        rig_close(&rig);
    }

    burst_rig rig;
    if (rig_start(&rig, 1, ras, k_r_ras, adversarial, 4U, 0x03) != 0) {
        return 1;
    }
    CHECK("RAS CSBK 29/74/75/90", has(&rig, "-RAS"));
    CHECK("RAS CSBK 29/74/75/90 dispatches the codeword payload", has(&rig, k_csbk_sites));
    rig_close(&rig);

    if (rig_start(&rig, 1, ras, k_r_ras, k_scattered, 5U, 0x03) != 0) {
        return 1;
    }
    CHECK("RAS CSBK distance 5", !has(&rig, "-RAS"));
    CHECK("RAS CSBK distance 5", has(&rig, "(CRC ERR)"));
    CHECK("RAS CSBK distance 5 not dispatched", !has(&rig, "Connect Plus Adjacent Sites"));
    rig_close(&rig);

    if (rig_start(&rig, 0, ras, k_r_ras, NULL, 0U, 0x03) != 0) {
        return 1;
    }
    CHECK("RAS CSBK strict", !has(&rig, "-RAS"));
    CHECK("RAS CSBK strict", has(&rig, "(CRC ERR)"));
    CHECK("RAS CSBK strict not dispatched", !has(&rig, "Connect Plus Adjacent Sites"));
    rig_close(&rig);
    return failed;
}

/* A CSBK that passes its standard CRC is an ordinary checked CSBK whatever its R. With bits 7/14/21/104/170 flipped the
   decoder reaches the original codeword at distance 5, beyond the RAS radius; its CRC passes, so it dispatches with no
   error and is not RAS, with or without -F. The radius gates only a burst whose check failed. */
static int
test_far_codeword_checked_by_crc(void) {
    static const size_t far_bits[5] = {7, 14, 21, 104, 170};
    int failed = 0;
    for (int relaxed = 0; relaxed <= 1; relaxed++) {
        burst_rig rig;
        if (rig_start(&rig, relaxed, k_csbk, k_r_ras, far_bits, 5U, 0x03) != 0) {
            return 1;
        }
        const char* tag = relaxed ? "far codeword, -F" : "far codeword, strict";
        CHECK(tag, !has(&rig, "-RAS"));
        CHECK(tag, !has(&rig, "(FEC ERR)"));
        CHECK(tag, !has(&rig, "(CRC ERR)"));
        CHECK(tag, has(&rig, k_csbk_sites));
        rig_close(&rig);
    }
    return failed;
}

/* Voice LC A (group 2002, source 1001) sent with the RS(12,9) parity of LC B, which differs from A in one target byte,
   and R = 4 inside a clean BPTC codeword: a RAS LC whose private parity lies one RS symbol from B's ordinary parity.
   Ordinary RS correction would "correct" it into B and report it valid. With R set it is never RS-corrected: without
   -F it is a failure and publishes nothing; under -F it is RAS, and the LC dispatched is A. Neither proves TDMA. */
static void
make_adversarial_lc(uint8_t word[12]) {
    static const uint8_t lc_a[9] = {0, 0, 0, 0, 0x07, 0xD2, 0, 0x03, 0xE9};
    uint8_t lc_b[9];
    DSD_MEMCPY(lc_b, lc_a, sizeof lc_b);
    lc_b[4] = 0x08; // target 0x0008D2 (2258)
    DSD_MEMCPY(word, lc_a, sizeof lc_a);
    dmr_test_encode_rs_12_9(lc_b, word + 9);
    for (size_t i = 9; i < 12; ++i) {
        word[i] ^= 0x96U; // voice LC header mask
    }
}

static int
test_ras_lc_never_rs_corrected(void) {
    int failed = 0;
    uint8_t word[12];
    make_adversarial_lc(word);

    for (int relaxed = 0; relaxed <= 1; relaxed++) {
        const char* tag = relaxed ? "adversarial VLC -F" : "adversarial VLC strict";
        burst_rig rig;
        if (rig_start(&rig, relaxed, word, k_r_ras, NULL, 0U, 0x01) != 0) {
            return 1;
        }
        dsd_call_snapshot call = {0};
        const int has_call = dsd_call_state_get(rig.state, 0, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE;
        if (relaxed) {
            CHECK(tag, has(&rig, "-RAS"));
            CHECK(tag, has_call);
            CHECK(tag, call.ota_target_id == 2002U && call.ota_source_id == 1001U);
        } else {
            CHECK(tag, !has(&rig, "-RAS"));
            CHECK(tag, has(&rig, "(CRC ERR)"));
            CHECK(tag, !has_call);
        }
        CHECK(tag, call.ota_target_id != 2258U);
        CHECK(tag, rig.state->tdma_carrier == 0U);
        rig_close(&rig);
    }
    return failed;
}

/* Byte 1 is a FID/MFID only in some layouts: 0x68 (Hytera) excludes a CSBK and a proprietary (DPF 15) data header, but
   not a USBD or an ordinary data header, whose byte 1 is payload. A PI qualifies only with FID 0x10, and an MBC
   continuation, which has no check of its own, never does. Every burst here is clean, R = 4, standard check failed. */
static int
test_layout_rules(void) {
    static const struct {
        const char* tag;
        uint8_t databurst;
        uint16_t mask;
        uint8_t byte0;
        uint8_t byte1;
        int ras;
    } cases[] = {
        {"USBD byte1 0x68", 0x0B, 0x3333U, 0x10, 0x68, 1},
        {"ordinary data header byte1 0x68", 0x06, 0xCCCCU, 0x02, 0x68, 1},
        {"proprietary data header MFID 0x68", 0x06, 0xCCCCU, 0x1F, 0x68, 0},
        {"proprietary data header MFID 0x10", 0x06, 0xCCCCU, 0x1F, 0x10, 1},
        {"CSBK FID 0x68", 0x03, 0xA5A5U, 0x81, 0x68, 0},
        {"MBC header FID 0x68", 0x04, 0xAAAAU, 0x31, 0x68, 0},
        {"PI FID 0x10", 0x00, 0x6969U, 0x01, 0x10, 1},
        {"PI FID 0x0A", 0x00, 0x6969U, 0x01, 0x0A, 0},
        {"PI FID 0x68", 0x00, 0x6969U, 0x01, 0x68, 0},
        {"MBC continuation", 0x05, 0x0000U, 0x00, 0x00, 0},
    };

    int failed = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        uint8_t bytes[12] = {cases[i].byte0, cases[i].byte1, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0, 0};
        if (cases[i].mask != 0U) {
            set_crc16(bytes, cases[i].mask, 1);
        }
        burst_rig rig;
        if (rig_start(&rig, 1, bytes, k_r_ras, NULL, 0U, cases[i].databurst) != 0) {
            return 1;
        }
        CHECK(cases[i].tag, has(&rig, "-RAS") == (cases[i].ras != 0));
        rig_close(&rig);
    }
    return failed;
}

/* The signature itself, per layout: eligible types, nonzero R (any value), distance gate 4, failed standard check, and
   the FID rules. */
static int
test_signature_rules(void) {
    int failed = 0;
    uint8_t bytes[12] = {0x02, 0x50, 0, 0, 0x2A, 0, 0, 0x18, 0x81, 0, 0, 0};
    static const uint8_t eligible[] = {0x01, 0x02, 0x03, 0x04, 0x06, 0x0B};
    for (size_t i = 0; i < sizeof eligible; i++) {
        CHECK("eligible R=4", dmr_ras_signature(eligible[i], 0, bytes, 4, 0, 0) == 1);
        CHECK("eligible distance 4",
              dmr_ras_signature(eligible[i], 0, bytes, 4, DSD_BPTC_196x96_UNIQUE_RADIUS, 0) == 1);
        CHECK("distance 5", dmr_ras_signature(eligible[i], 0, bytes, 4, DSD_BPTC_196x96_UNIQUE_RADIUS + 1U, 0) == 0);
        CHECK("R=0", dmr_ras_signature(eligible[i], 0, bytes, 0, 0, 0) == 0);
        CHECK("check passed", dmr_ras_signature(eligible[i], 0, bytes, 4, 0, 1) == 0);
        for (uint8_t r = 1; r <= 7; r++) {
            CHECK("any nonzero R", dmr_ras_signature(eligible[i], 0, bytes, r, 0, 0) == 1);
        }
    }
    static const uint8_t never[] = {0x05, 0x08, 0x09, 0x0A, 0x0C, 0xEB};
    for (size_t i = 0; i < sizeof never; i++) {
        CHECK("ineligible type", dmr_ras_signature(never[i], 0, bytes, 4, 0, 0) == 0);
        CHECK("ineligible type", dmr_ras_signature(never[i], 1, bytes, 4, 0, 0) == 0);
    }
    CHECK("confirmed rate-1/2 block", dmr_ras_signature(0x07, 1, bytes, 4, 0, 0) == 1);
    CHECK("unconfirmed rate-1/2 block", dmr_ras_signature(0x07, 0, bytes, 4, 0, 0) == 0);
    CHECK("no payload", dmr_ras_signature(0x03, 0, NULL, 4, 0, 0) == 0);

    bytes[1] = 0x68;
    static const uint8_t hytera_fid[] = {0x00, 0x01, 0x02, 0x03, 0x04};
    for (size_t i = 0; i < sizeof hytera_fid; i++) {
        CHECK("Hytera FID", dmr_ras_signature(hytera_fid[i], 0, bytes, 4, 0, 0) == 0);
    }
    CHECK("USBD byte 1 0x68", dmr_ras_signature(0x0B, 0, bytes, 4, 0, 0) == 1);
    CHECK("ordinary data header byte 1 0x68", dmr_ras_signature(0x06, 0, bytes, 4, 0, 0) == 1);
    CHECK("confirmed block byte 1 0x68", dmr_ras_signature(0x07, 1, bytes, 4, 0, 0) == 1);
    bytes[0] = 0x1F; // DPF 15
    CHECK("proprietary data header MFID 0x68", dmr_ras_signature(0x06, 0, bytes, 4, 0, 0) == 0);
    bytes[1] = 0x10;
    CHECK("proprietary data header MFID 0x10", dmr_ras_signature(0x06, 0, bytes, 4, 0, 0) == 1);
    CHECK("PI FID 0x10", dmr_ras_signature(0x00, 0, bytes, 4, 0, 0) == 1);
    bytes[1] = 0x0A;
    CHECK("PI FID 0x0A", dmr_ras_signature(0x00, 0, bytes, 4, 0, 0) == 0);
    CHECK("CSBK FID 0x0A", dmr_ras_signature(0x03, 0, bytes, 4, 0, 0) == 1);
    return failed;
}

/* Errors that the ordinary extractor turns into reserved bits read set (R = 4) and a wrong payload octet (bits
   1/12/102/151), while the codeword decoder returns the original R = 0 codeword at distance 4. The nearest codeword
   decides, whatever the extractor's reserved bits said:
   - a non-RAS CSBK whose CRC passes on that codeword is an ordinary checked burst: dispatched without -F, marked
     neither RAS nor failed, and it proves the carrier two-slot TDMA;
   - a voice LC header with one RS(12,9) symbol error is an R == 0 burst again, so ordinary RS correction repairs it
     and the call is published, with or without -F, never as RAS;
   - a CSBK whose CRC fails on that codeword is a plain failure under -F, not RAS. */
static int
test_nearest_codeword_adoption(void) {
    static const size_t flips[4] = {1, 12, 102, 151};
    int failed = 0;

    burst_rig rig;
    if (rig_start(&rig, 0, k_csbk, k_r_none, flips, 4U, 0x03) != 0) {
        return 1;
    }
    CHECK("nearest codeword CSBK strict", has(&rig, k_csbk_sites));
    CHECK("nearest codeword CSBK strict", !has(&rig, "-RAS"));
    CHECK("nearest codeword CSBK strict", !has(&rig, "(CRC ERR)"));
    CHECK("nearest codeword CSBK strict", rig.state->tdma_carrier == 1U);
    rig_close(&rig);

    static const uint8_t lc[9] = {0, 0, 0, 0, 0x07, 0xD2, 0, 0x03, 0xE9};
    uint8_t word[12];
    DSD_MEMCPY(word, lc, sizeof lc);
    dmr_test_encode_rs_12_9(lc, word + 9);
    for (size_t i = 9; i < 12; ++i) {
        word[i] ^= 0x96U;
    }
    word[4] ^= 0x55U; // one RS symbol error: correctable, so the check fails until corrected
    for (int relaxed = 0; relaxed <= 1; relaxed++) {
        const char* tag = relaxed ? "nearest codeword R=0 VLC -F" : "nearest codeword R=0 VLC strict";
        if (rig_start(&rig, relaxed, word, k_r_none, flips, 4U, 0x01) != 0) {
            return 1;
        }
        dsd_call_snapshot call = {0};
        const int has_call = dsd_call_state_get(rig.state, 0, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE;
        CHECK(tag, has_call);
        CHECK(tag, call.ota_target_id == 2002U && call.ota_source_id == 1001U);
        CHECK(tag, call.crc_invalid == 0U);
        CHECK(tag, !has(&rig, "-RAS"));
        CHECK(tag, !has(&rig, "(CRC ERR)"));
        rig_close(&rig);
    }

    uint8_t broken[12];
    DSD_MEMCPY(broken, k_csbk, sizeof broken);
    broken[11] ^= 0x01U;
    if (rig_start(&rig, 1, broken, k_r_none, flips, 4U, 0x03) != 0) {
        return 1;
    }
    CHECK("nearest codeword R=0 failed CSBK -F", !has(&rig, "-RAS"));
    CHECK("nearest codeword R=0 failed CSBK -F", has(&rig, "(CRC ERR)"));
    CHECK("nearest codeword R=0 failed CSBK -F", !has(&rig, "Connect Plus Adjacent Sites"));
    rig_close(&rig);
    return failed;
}

/* A Capacity Max control channel's FID 0x10 C_ALOHA (system 2101) as received: R = 4, the standard CRC fails, the keyed
   check under the default key matches. With one check bit changed it is a RAS burst whose key is not the default. */
static const uint8_t k_keyed_aloha[12] = {0x99, 0x10, 0x09, 0x00, 0xF6, 0x84, 0x05, 0x00, 0x00, 0x00, 0x16, 0xA3};
static const char k_keyed_aloha_line[] =
    "C_ALOHA_SYS_PARMS: Large; Net ID: 1; Site ID: 1; Cat: A; SYS: 2101; Capacity Max";

enum { MODE_STRICT, MODE_RELAXED, MODE_RELAXED_DEFAULT_ONLY };

/* Opens a rig in @p mode: strict CRC, -F (aggressive_framesync 0 and the relaxed default), or the relaxed default alone
   with aggressive_framesync left on, as a scan row may leave it. */
static int
rig_open_mode(burst_rig* rig, int mode) {
    if (rig_open(rig, mode == MODE_RELAXED) != 0) {
        return 1;
    }
    if (mode == MODE_RELAXED_DEFAULT_ONLY) {
        rig->opts->dmr_crc_relaxed_default = 1;
    }
    return 0;
}

static int
rig_start_mode(burst_rig* rig, int mode, const uint8_t bytes[12], const uint8_t r[3], const size_t* flips,
               size_t flip_count, uint8_t databurst) {
    if (rig_open_mode(rig, mode) != 0) {
        return 1;
    }
    if (rig_send(rig, bytes, r, flips, flip_count, databurst) != 0) {
        rig_close(rig);
        return 1;
    }
    return 0;
}

static int
site_noted(const burst_rig* rig) {
    return (rig->state->rx_id.valid & DSD_RXID_DMR_T3_SYSCODE) != 0U;
}

/* The keyed C_ALOHA is a checked CSBK in every CRC mode: dispatched, unmarked, it proves the carrier TDMA and notes the
   site in the received identity record (which no RAS acceptance does), and it still counts as a RAS signature. Its
   miss is today's RAS burst: refused in strict mode and with the relaxed default alone, accepted as RAS under -F with no
   site noted. A failure flag the scope already carried stays as it was. */
static int
test_keyed_csbk_modes(void) {
    int failed = 0;
    uint8_t miss[12];
    DSD_MEMCPY(miss, k_keyed_aloha, sizeof miss);
    miss[11] ^= 0x01U;
    static const char* const tags[3] = {"keyed CSBK strict", "keyed CSBK -F", "keyed CSBK relaxed default only"};
    for (int mode = MODE_STRICT; mode <= MODE_RELAXED_DEFAULT_ONLY; mode++) {
        burst_rig rig;
        if (rig_start_mode(&rig, mode, k_keyed_aloha, k_r_ras, NULL, 0U, 0x03) != 0) {
            return 1;
        }
        CHECK(tags[mode], has(&rig, k_keyed_aloha_line));
        CHECK(tags[mode], !has(&rig, "-RAS"));
        CHECK(tags[mode], !has(&rig, "(CRC ERR)"));
        CHECK(tags[mode], rig.state->tdma_carrier == 1U);
        CHECK(tags[mode], site_noted(&rig));
        CHECK(tags[mode], rig.state->dmr_ras_signatures == 1U);
        rig_close(&rig);

        if (rig_start_mode(&rig, mode, miss, k_r_ras, NULL, 0U, 0x03) != 0) {
            return 1;
        }
        CHECK(tags[mode], rig.state->dmr_ras_signatures == 1U);
        CHECK(tags[mode], rig.state->tdma_carrier == 0U);
        CHECK(tags[mode], !site_noted(&rig));
        if (mode == MODE_RELAXED) {
            CHECK("keyed CSBK miss -F accepted as RAS", has(&rig, "-RAS"));
            CHECK("keyed CSBK miss -F dispatched", has(&rig, "C_ALOHA_SYS_PARMS"));
        } else {
            CHECK(tags[mode], !has(&rig, "-RAS"));
            CHECK(tags[mode], has(&rig, "(CRC ERR)"));
            CHECK(tags[mode], !has(&rig, "C_ALOHA_SYS_PARMS"));
        }
        rig_close(&rig);
    }

    burst_rig rig;
    if (rig_open(&rig, 0) != 0) {
        return 1;
    }
    rig.state->event_crc_invalid[0] = DSD_CRC_FAILED;
    if (rig_send(&rig, k_keyed_aloha, k_r_ras, NULL, 0U, 0x03) != 0) {
        rig_close(&rig);
        return 1;
    }
    CHECK("keyed CSBK keeps an outer failure flag", rig.state->event_crc_invalid[0] == DSD_CRC_FAILED);
    // Inside that failed scope the C_ALOHA still decodes, but notes no site and recognises nothing: the scope's failure
    // is not cleared.
    CHECK("keyed CSBK under a failed scope decodes", has(&rig, "C_ALOHA_SYS_PARMS"));
    CHECK("keyed CSBK under a failed scope recognises nothing", !has(&rig, "Capacity Max"));
    CHECK("keyed CSBK under a failed scope notes no site", !site_noted(&rig));
    rig_close(&rig);
    return failed;
}

/* The keyed check is over the decoded codeword: channel errors the BPTC corrects (one per row and column, distance 1 to
   4) still verify; a payload bit changed before encoding does not; beyond the signature's distance 4, or with R = 0, a
   matching check is never tried. */
static int
test_keyed_fec_boundary(void) {
    int failed = 0;
    static const char* const distance_tags[4] = {"keyed distance 1", "keyed distance 2", "keyed distance 3",
                                                 "keyed distance 4"};
    for (size_t n = 1; n <= 4; n++) {
        burst_rig rig;
        if (rig_start(&rig, 0, k_keyed_aloha, k_r_ras, k_scattered, n, 0x03) != 0) {
            return 1;
        }
        CHECK(distance_tags[n - 1U], has(&rig, k_keyed_aloha_line));
        CHECK(distance_tags[n - 1U], !has(&rig, "(CRC ERR)"));
        rig_close(&rig);
    }
    uint8_t changed[12];
    DSD_MEMCPY(changed, k_keyed_aloha, sizeof changed);
    changed[3] ^= 0x10U;
    for (int relaxed = 0; relaxed <= 1; relaxed++) {
        const char* tag = relaxed ? "keyed payload bit changed -F" : "keyed payload bit changed strict";
        burst_rig rig;
        if (rig_start(&rig, relaxed, changed, k_r_ras, NULL, 0U, 0x03) != 0) {
            return 1;
        }
        CHECK(tag, has(&rig, relaxed ? "-RAS" : "(CRC ERR)"));
        CHECK(tag, !site_noted(&rig));
        rig_close(&rig);

        tag = relaxed ? "keyed distance 5 -F" : "keyed distance 5 strict";
        if (rig_start(&rig, relaxed, k_keyed_aloha, k_r_ras, k_scattered, 5U, 0x03) != 0) {
            return 1;
        }
        CHECK(tag, has(&rig, "(CRC ERR)"));
        CHECK(tag, !has(&rig, "-RAS"));
        CHECK(tag, !has(&rig, "C_ALOHA_SYS_PARMS"));
        rig_close(&rig);

        tag = relaxed ? "keyed R=0 -F" : "keyed R=0 strict";
        if (rig_start(&rig, relaxed, k_keyed_aloha, k_r_none, NULL, 0U, 0x03) != 0) {
            return 1;
        }
        CHECK(tag, has(&rig, "(CRC ERR)"));
        CHECK(tag, !has(&rig, "-RAS"));
        CHECK(tag, !has(&rig, "C_ALOHA_SYS_PARMS"));
        CHECK(tag, rig.state->dmr_ras_signatures == 0U);
        rig_close(&rig);
    }
    return failed;
}

/* Writes the default key's keyed check of @p bytes into its check field under @p mask: type 1 (24 bits, RS) when
   @p lc, else type 0 (16 bits, CRC-CCITT). The layouts below must not verify although this check would match. */
static void
set_keyed_check(uint8_t bytes[12], int lc, uint32_t mask) {
    if (lc) {
        const uint32_t check = dmr_ras_mac_type1(bytes) ^ mask;
        bytes[9] = (uint8_t)(check >> 16);
        bytes[10] = (uint8_t)(check >> 8);
        bytes[11] = (uint8_t)check;
    } else {
        const uint16_t check = (uint16_t)(dmr_ras_mac_type0(bytes) ^ mask);
        bytes[10] = (uint8_t)(check >> 8);
        bytes[11] = (uint8_t)check;
    }
}

/* Layouts the keyed check does not cover, each with a check field the default key's check would match: a PI of another
   MFID, a Hytera-FID CSBK or voice LC (no signature at all: a failure in either mode), and a CSBK or voice LC of another
   vendor's FID (0x08), a terminator LC of the Motorola or FID 0x08 FID or keyed under the voice header's mask, MBC
   header, data headers of a reserved (4, 12) or the proprietary (15) format and USBD (a signature: a failure in strict
   mode, RAS under -F). An excluded data header keeps its RAS provenance under -F and arms nothing in strict mode. */
static int
test_keyed_exclusions(void) {
    static const struct {
        const char* tag;
        int lc;
        uint32_t mask;
        int signature;
        uint8_t databurst;
        uint8_t byte0;
        uint8_t byte1;
    } cases[] = {
        {"PI MFID 0x0A", 0, 0x6969U, 0, 0x00, 0x21, 0x0A},
        {"PI MFID 0x68", 0, 0x6969U, 0, 0x00, 0x01, 0x68},
        {"CSBK FID 0x68", 0, 0xA5A5U, 0, 0x03, 0x99, 0x68},
        {"voice LC FID 0x68", 1, 0x969696U, 0, 0x01, 0x00, 0x68},
        {"CSBK FID 0x08", 0, 0xA5A5U, 1, 0x03, 0x99, 0x08},
        {"voice LC FID 0x08", 1, 0x969696U, 1, 0x01, 0x00, 0x08},
        {"terminator LC FID 0x10", 1, 0x999999U, 1, 0x02, 0x00, 0x10},
        {"terminator LC FID 0x08", 1, 0x999999U, 1, 0x02, 0x00, 0x08},
        {"terminator LC under the header mask", 1, 0x969696U, 1, 0x02, 0x00, 0x00},
        {"MBC header", 0, 0xAAAAU, 1, 0x04, 0x31, 0x00},
        {"data header DPF 4", 0, 0xCCCCU, 1, 0x06, 0x44, 0x50},
        {"data header DPF 12", 0, 0xCCCCU, 1, 0x06, 0x4C, 0x50},
        {"data header DPF 15", 0, 0xCCCCU, 1, 0x06, 0x0F, 0x10},
        {"USBD", 0, 0x3333U, 1, 0x0B, 0x00, 0x10},
    };

    int failed = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        uint8_t bytes[12] = {cases[i].byte0, cases[i].byte1, 0x00, 0x00, 0x07, 0xD2, 0x00, 0x03, 0xE9, 0x81, 0, 0};
        set_keyed_check(bytes, cases[i].lc, cases[i].mask);
        for (int relaxed = 0; relaxed <= 1; relaxed++) {
            burst_rig rig;
            if (rig_start(&rig, relaxed, bytes, k_r_ras, NULL, 0U, cases[i].databurst) != 0) {
                return 1;
            }
            const int ras = relaxed && cases[i].signature;
            CHECK(cases[i].tag, has(&rig, "-RAS") == ras);
            CHECK(cases[i].tag, has(&rig, "(CRC ERR)") == !ras);
            CHECK(cases[i].tag, rig.state->tdma_carrier == 0U);
            CHECK(cases[i].tag, rig.state->dmr_ras_signatures == (uint8_t)cases[i].signature);
            // A proprietary (DPF 15) header alone extends no packet, so it stores no header provenance of its own.
            if (cases[i].databurst == 0x06 && (cases[i].byte0 & 0x0FU) != 0x0FU) {
                if (relaxed) {
                    CHECK("data header provenance", rig.state->data_header_crc_invalid[0] == DSD_CRC_RAS_UNVERIFIED);
                } else {
                    CHECK("strict data header arms nothing", rig.state->data_header_valid[0] == 0U);
                }
            }
            rig_close(&rig);
        }
    }
    return failed;
}

/* A Motorola PI header (made up: ARC4, key 5, MI 0x12345678, group 2002) whose check field is keyed under the default
   key (computed by an independent reference implementation): a checked PI in strict mode, which trusts the slot's
   cipher; one bit off, refused in strict mode and untrusted when -F accepts it as RAS. */
static int
test_keyed_pi(void) {
    static const uint8_t k_pi[12] = {0x21, 0x10, 0x05, 0x12, 0x34, 0x56, 0x78, 0x00, 0x07, 0xD2, 0xDB, 0xB9};
    int failed = 0;
    burst_rig rig;
    if (rig_start(&rig, 0, k_pi, k_r_ras, NULL, 0U, 0x00) != 0) {
        return 1;
    }
    CHECK("keyed PI strict", !has(&rig, "(CRC ERR)"));
    CHECK("keyed PI strict", rig.state->payload_keyid == 5);
    CHECK("keyed PI strict", rig.state->payload_mi == 0x12345678ULL);
    CHECK("keyed PI strict trusted", rig.state->dmr_crypto_pi_verified[0] == 1U);
    rig_close(&rig);

    uint8_t miss[12];
    DSD_MEMCPY(miss, k_pi, sizeof miss);
    miss[11] ^= 0x01U;
    for (int relaxed = 0; relaxed <= 1; relaxed++) {
        const char* tag = relaxed ? "PI miss -F" : "PI miss strict";
        if (rig_start(&rig, relaxed, miss, k_r_ras, NULL, 0U, 0x00) != 0) {
            return 1;
        }
        CHECK(tag, rig.state->dmr_crypto_pi_verified[0] == 0U);
        CHECK(tag, has(&rig, relaxed ? "-RAS" : "(CRC ERR)"));
        CHECK(tag, rig.state->payload_keyid == (relaxed ? 5 : 0));
        rig_close(&rig);
    }
    return failed;
}

/* Voice LC headers (made up: group 2002 from 1001, clear and encrypted) whose RS check field is keyed under the default
   key (computed by an independent reference implementation): checked in strict mode, publishing the call unmarked, and
   the encrypted one locks its talkgroup out under the encryption lockout. One bit off, strict mode publishes and locks
   out nothing, and -F publishes the call marked RAS. */
static int
test_keyed_voice_lc(void) {
    static const uint8_t k_clear[12] = {0x00, 0x00, 0x00, 0x00, 0x07, 0xD2, 0x00, 0x03, 0xE9, 0x27, 0xAB, 0x0B};
    static const uint8_t k_enc[12] = {0x00, 0x00, 0x40, 0x00, 0x07, 0xD2, 0x00, 0x03, 0xE9, 0xA7, 0x75, 0xDC};
    int failed = 0;
    for (int encrypted = 0; encrypted <= 1; encrypted++) {
        const uint8_t* lc = encrypted ? k_enc : k_clear;
        uint8_t miss[12];
        DSD_MEMCPY(miss, lc, sizeof miss);
        miss[11] ^= 0x01U;
        for (int variant = 0; variant < 3; variant++) {
            // 0: keyed, strict; 1: one bit off, strict; 2: one bit off, -F.
            const int relaxed = variant == 2;
            burst_rig rig;
            if (rig_open(&rig, relaxed) != 0) {
                return 1;
            }
            rig.opts->trunk_enable = 1;
            rig.opts->trunk_tune_enc_calls = 0;
            if (rig_send(&rig, variant == 0 ? lc : miss, k_r_ras, NULL, 0U, 0x01) != 0) {
                rig_close(&rig);
                return 1;
            }
            const char* tag = variant == 0 ? "keyed VLC strict" : (variant == 1 ? "VLC miss strict" : "VLC miss -F");
            dsd_call_snapshot call = {0};
            const int has_call = dsd_call_state_get(rig.state, 0, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE;
            if (variant == 1) {
                CHECK(tag, !has_call);
                CHECK(tag, has(&rig, "(CRC ERR)"));
                CHECK(tag, !dsd_enc_lockout_entry_active(rig.state, 2002U, 1));
            } else {
                CHECK(tag, has_call);
                CHECK(tag, call.ota_target_id == 2002U && call.ota_source_id == 1001U);
                CHECK(tag, call.crc_invalid == (variant == 0 ? 0U : DSD_CRC_RAS_UNVERIFIED));
                CHECK(tag, has(&rig, "-RAS") == (variant == 2));
                if (variant == 0) {
                    CHECK(tag, dsd_enc_lockout_entry_active(rig.state, 2002U, 1) == encrypted);
                    CHECK(tag, rig.state->tdma_carrier == 1U);
                }
            }
            rig_close(&rig);
        }
    }
    return failed;
}

/* A confirmed data header (made up: 2002 to 1001, SAP 4) and a data terminator, TD_LC (FID 0x00), whose check fields are
   keyed under the default key (computed by an independent reference implementation; issue #1139): each is checked
   content in strict mode and under -F, unmarked, the header armed with clean provenance, and each counts once as a RAS
   signature. One check bit off, strict mode refuses it and -F accepts it as RAS, as before. */
static int
test_keyed_header_and_terminator(void) {
    static const uint8_t k_header[12] = {0x43, 0x40, 0x00, 0x03, 0xE9, 0x00, 0x07, 0xD2, 0x83, 0x58, 0xC7, 0x97};
    static const uint8_t k_td_lc[12] = {0x30, 0x00, 0x00, 0x03, 0xE9, 0x00, 0x07, 0xD2, 0x08, 0x43, 0xB4, 0x95};
    int failed = 0;
    for (int terminator = 0; terminator <= 1; terminator++) {
        const uint8_t* bytes = terminator ? k_td_lc : k_header;
        const uint8_t databurst = terminator ? 0x02 : 0x06;
        uint8_t miss[12];
        DSD_MEMCPY(miss, bytes, sizeof miss);
        miss[11] ^= 0x01U;
        for (int variant = 0; variant < 4; variant++) {
            // 0: keyed, strict; 1: keyed, -F; 2: one bit off, strict; 3: one bit off, -F.
            const int relaxed = variant & 1;
            const int keyed = variant < 2;
            const char* tag =
                terminator ? (keyed ? "keyed TD_LC" : "TD_LC miss") : (keyed ? "keyed header" : "header miss");
            burst_rig rig;
            if (rig_start(&rig, relaxed, keyed ? bytes : miss, k_r_ras, NULL, 0U, databurst) != 0) {
                return 1;
            }
            CHECK(tag, has(&rig, "-RAS") == (!keyed && relaxed));
            CHECK(tag, has(&rig, "(CRC ERR)") == (!keyed && !relaxed));
            CHECK(tag, rig.state->dmr_ras_signatures == 1U);
            if (terminator) {
                // A readable TD_LC is named whatever its check says; only the marks above tell its verdict.
                CHECK(tag, has(&rig, "Data Terminator (TD_LC)"));
            } else if (keyed) {
                CHECK(tag, rig.state->data_header_valid[0] == 1U);
                CHECK(tag, rig.state->data_header_crc_invalid[0] == 0U);
                CHECK(tag, rig.state->tdma_carrier == 1U);
            } else if (relaxed) {
                CHECK(tag, rig.state->data_header_crc_invalid[0] == DSD_CRC_RAS_UNVERIFIED);
            } else {
                CHECK(tag, rig.state->data_header_valid[0] == 0U);
            }
            rig_close(&rig);
        }
    }
    return failed;
}

/* Voice terminators (issue #1139). A voice LC header (made up, group 2002 from 1001) accepted as RAS under -F (its
   check one bit off the default key's) opens the slot's call without proving its group; a terminator LC of FID 0x00
   keyed under the default key is then a checked terminator, as on a system without RAS: it ends the call with the
   final terminator reason and proves the group, but only the group the open call names; with no call open it opens
   none; one check bit off it proves nothing. In strict mode a keyed header and its keyed terminator end the call with
   the final reason too. */
static int
test_keyed_voice_terminator(void) {
    static const uint8_t k_header[12] = {0x00, 0x00, 0x00, 0x00, 0x07, 0xD2, 0x00, 0x03, 0xE9, 0x27, 0xAB, 0x0B};
    // The same LC as a terminator, its check keyed under the terminator mask by the reference implementation.
    static const uint8_t k_terminator[12] = {0x00, 0x00, 0x00, 0x00, 0x07, 0xD2, 0x00, 0x03, 0xE9, 0x28, 0xA4, 0x04};
    static const char* const tags[] = {"keyed terminator", "keyed terminator, another group",
                                       "keyed terminator, no call", "terminator miss", "keyed pair, strict"};
    int failed = 0;
    for (int variant = 0; variant < 5; variant++) {
        uint8_t header[12];
        uint8_t term[12];
        DSD_MEMCPY(header, k_header, sizeof header);
        DSD_MEMCPY(term, k_terminator, sizeof term);
        const int strict = variant == 4;
        if (!strict) {
            header[11] ^= 0x01U;
        }
        if (variant == 1) {
            term[5] = 0xD3; // group 2003
            set_keyed_check(term, 1, 0x999999U);
        } else if (variant == 3) {
            term[11] ^= 0x01U;
        }
        burst_rig rig;
        if (rig_open(&rig, !strict) != 0) {
            return 1;
        }
        if (variant != 2 && rig_send(&rig, header, k_r_ras, NULL, 0U, 0x01) != 0) {
            rig_close(&rig);
            return 1;
        }
        dsd_call_snapshot call;
        DSD_MEMSET(&call, 0, sizeof call);
        if (variant != 2 && !strict) {
            CHECK(tags[variant], dsd_call_state_get(rig.state, 0, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE);
            CHECK(tags[variant], call.heard_noted == 0U);
        }
        if (rig_send(&rig, term, k_r_ras, NULL, 0U, 0x02) != 0) {
            rig_close(&rig);
            return 1;
        }
        DSD_MEMSET(&call, 0, sizeof call);
        const int has_call = dsd_call_state_get(rig.state, 0, &call) > 0;
        CHECK(tags[variant], has(&rig, "-RAS") == (variant == 3));
        CHECK(tags[variant], !has(&rig, "(CRC ERR)"));
        if (variant == 2) {
            CHECK(tags[variant], !has_call || call.phase != DSD_CALL_PHASE_ACTIVE);
            CHECK(tags[variant], call.heard_noted == 0U);
        } else {
            CHECK(tags[variant], has_call && call.phase == DSD_CALL_PHASE_ENDED);
        }
        if (variant == 0 || variant == 4) {
            CHECK(tags[variant], call.end_reason == (uint8_t)DSD_CALL_END_TERMINATOR);
            CHECK(tags[variant], call.heard_noted == 1U && call.heard_id == 2002U);
        } else if (variant != 2) {
            CHECK(tags[variant], call.heard_noted == 0U);
        }
        CHECK(tags[variant], !dsd_enc_lockout_entry_active(rig.state, 2002U, 1));
        rig_close(&rig);
    }
    return failed;
}

/* Keyed terminators and the encryption lockout (issue #1139), with the lockout policy on (trunking, encrypted calls not
   followed): an encrypted voice LC header keyed under the default key locks group 2002 out, and the call's keyed clear
   terminator leaves that entry standing; a keyed terminator whose service options say encrypted, with no call open,
   locks nothing out. */
static int
test_keyed_terminator_lockout(void) {
    static const uint8_t k_enc_header[12] = {0x00, 0x00, 0x40, 0x00, 0x07, 0xD2, 0x00, 0x03, 0xE9, 0xA7, 0x75, 0xDC};
    static const uint8_t k_clear_terminator[12] = {0x00, 0x00, 0x00, 0x00, 0x07, 0xD2,
                                                   0x00, 0x03, 0xE9, 0x28, 0xA4, 0x04};
    int failed = 0;
    for (int variant = 0; variant < 2; variant++) {
        burst_rig rig;
        if (rig_open(&rig, 0) != 0) {
            return 1;
        }
        rig.opts->trunk_enable = 1;
        rig.opts->trunk_tune_enc_calls = 0;
        uint8_t term[12];
        DSD_MEMCPY(term, k_clear_terminator, sizeof term);
        if (variant == 0) {
            if (rig_send(&rig, k_enc_header, k_r_ras, NULL, 0U, 0x01) != 0) {
                rig_close(&rig);
                return 1;
            }
            CHECK("keyed encrypted header locks out", dsd_enc_lockout_entry_active(rig.state, 2002U, 1));
        } else {
            term[2] = 0x40U;
            set_keyed_check(term, 1, 0x999999U);
        }
        if (rig_send(&rig, term, k_r_ras, NULL, 0U, 0x02) != 0) {
            rig_close(&rig);
            return 1;
        }
        CHECK(variant == 0 ? "clear terminator keeps the lockout" : "encrypted terminator alone locks nothing out",
              dsd_enc_lockout_entry_active(rig.state, 2002U, 1) == (variant == 0));
        CHECK("keyed terminator unmarked", !has(&rig, "-RAS") && !has(&rig, "(CRC ERR)"));
        rig_close(&rig);
    }
    return failed;
}

/* A proprietary header after an armed packet (issue #1139): a checked unconfirmed SAP 9 header (24 to 42, two blocks
   to follow), then Motorola's MNIS header (DPF 15) with the RAS reserved bits and a check the default key would give
   it. The keyed check covers no proprietary header, so the extension stays unverified: strict mode refuses it (CRC
   ERR, the packet no longer armed) and -F accepts it as RAS, the packet's provenance then RAS. */
static int
test_keyed_proprietary_on_armed_packet(void) {
    int failed = 0;
    for (int relaxed = 0; relaxed <= 1; relaxed++) {
        uint8_t hdr[12] = {0x02, 0x90, 0x00, 0x00, 42, 0x00, 0x00, 24, 0x82, 0x00, 0, 0};
        uint8_t ext[12] = {0x1F, 0x10, 0x02, 0x01, 0x11, 0xF7, 0x32, 0x00, 0x00, 0x00, 0, 0};
        set_crc16(hdr, 0xCCCCU, 0);
        set_keyed_check(ext, 0, 0xCCCCU);
        burst_rig rig;
        if (rig_open(&rig, relaxed) != 0) {
            return 1;
        }
        rig.state->symbol_clock += 288U;
        if (rig_send(&rig, hdr, k_r_none, NULL, 0U, 0x06) != 0) {
            rig_close(&rig);
            return 1;
        }
        const char* tag = relaxed ? "keyed proprietary on an armed packet -F" : "keyed proprietary on an armed packet";
        CHECK(tag, rig.state->data_header_valid[0] == 1U && rig.state->data_header_crc_invalid[0] == 0U);
        rig.state->symbol_clock += 288U;
        if (rig_send(&rig, ext, k_r_ras, NULL, 0U, 0x06) != 0) {
            rig_close(&rig);
            return 1;
        }
        CHECK(tag, has(&rig, "-RAS") == relaxed);
        CHECK(tag, has(&rig, "(CRC ERR)") == !relaxed);
        if (relaxed) {
            CHECK(tag, rig.state->data_header_crc_invalid[0] == DSD_CRC_RAS_UNVERIFIED);
        } else {
            CHECK(tag, rig.state->data_header_valid[0] == 0U);
        }
        rig_close(&rig);
    }
    return failed;
}

/* A voice LC (header or terminator) of @p flco and @p so, @p target from @p source, FID 0x00, with its check keyed under
   the default key (@p keyed), keyed and one bit off (@p keyed 2), or the standard RS(12,9) check (@p keyed 0). */
static void
build_lc(uint8_t bytes[12], int terminator, uint8_t flco, uint8_t so, uint32_t target, uint32_t source, int keyed) {
    const uint32_t mask = terminator ? 0x999999U : 0x969696U;
    DSD_MEMSET(bytes, 0, 12U);
    bytes[0] = flco;
    bytes[2] = so;
    bytes[3] = (uint8_t)(target >> 16);
    bytes[4] = (uint8_t)(target >> 8);
    bytes[5] = (uint8_t)target;
    bytes[6] = (uint8_t)(source >> 16);
    bytes[7] = (uint8_t)(source >> 8);
    bytes[8] = (uint8_t)source;
    if (keyed) {
        set_keyed_check(bytes, 1, mask);
        if (keyed == 2) {
            bytes[11] ^= 0x01U;
        }
        return;
    }
    dmr_test_encode_rs_12_9(bytes, bytes + 9);
    bytes[9] ^= (uint8_t)(mask >> 16);
    bytes[10] ^= (uint8_t)(mask >> 8);
    bytes[11] ^= (uint8_t)mask;
}

static int g_scan_calls;
static uint32_t g_scan_target;
static uint32_t g_scan_source;
static int g_scan_private;

static void
capture_scan(const dsd_opts* opts, const dsd_state* state, uint32_t target, uint32_t source, int is_private,
             int encrypted, int data_call) {
    (void)opts;
    (void)state;
    (void)encrypted;
    (void)data_call;
    g_scan_calls++;
    g_scan_target = target;
    g_scan_source = source;
    g_scan_private = is_private;
}

/* Keyed terminators that prove no group (issue #1139, D7): a call opened by a RAS-accepted header under -F (group 2002
   from 1001, its group unproved) and ended by a keyed terminator of the same group from another source, of a
   unit-to-unit call, or protected (PF set: the LC cannot vouch for itself, so the end is recoverable). */
static int
test_keyed_terminator_proves_nothing_else(void) {
    static const char* const tags[] = {"keyed terminator, another source", "keyed terminator, unit to unit",
                                       "keyed terminator, protected"};
    int failed = 0;
    for (int variant = 0; variant < 3; variant++) {
        const uint8_t flco = variant == 1 ? 0x03U : 0x00U;
        uint8_t header[12];
        uint8_t term[12];
        build_lc(header, 0, flco, 0x00U, 2002U, 1001U, 2);
        build_lc(term, 1, flco, 0x00U, 2002U, variant == 0 ? 1003U : 1001U, 1);
        if (variant == 2) {
            term[0] |= 0x80U;
            set_keyed_check(term, 1, 0x999999U);
        }
        burst_rig rig;
        if (rig_open(&rig, 1) != 0) {
            return 1;
        }
        if (rig_send(&rig, header, k_r_ras, NULL, 0U, 0x01) != 0
            || rig_send(&rig, term, k_r_ras, NULL, 0U, 0x02) != 0) {
            rig_close(&rig);
            return 1;
        }
        dsd_call_snapshot call;
        DSD_MEMSET(&call, 0, sizeof call);
        CHECK(tags[variant], dsd_call_state_get(rig.state, 0, &call) > 0 && call.phase == DSD_CALL_PHASE_ENDED);
        CHECK(tags[variant], call.heard_noted == 0U);
        CHECK(tags[variant], !has(&rig, "-RAS") || variant == 2);
        if (variant == 2) {
            CHECK(tags[variant], call.end_reason == (uint8_t)DSD_CALL_END_UNVERIFIED_TERMINATOR);
        }
        rig_close(&rig);
    }
    return failed;
}

static int g_search_calls;
static uint32_t g_search_target;
static uint32_t g_search_source;

static void
capture_search(const dsd_state* state, const char* protocol, int sync, int slot, uint32_t target, uint32_t source,
               const char* access) {
    (void)state;
    (void)protocol;
    (void)sync;
    (void)slot;
    (void)access;
    g_search_calls++;
    g_search_target = target;
    g_search_source = source;
}

/* The scan evidence a keyed voice header and terminator give (strict mode) is what the same header and terminator
   with their standard RS checks give: the same conventional scan activity and Signal Search evidence, call for call
   (issue #1139, D7). Inside a failed enclosing scope the keyed terminator gives Signal Search no identity, and the
   scope is left as it was. */
static int
test_keyed_terminator_scan_evidence(void) {
    int failed = 0;
    int calls[3] = {0, 0, 0};
    uint32_t targets[3] = {0, 0, 0};
    uint32_t sources[3] = {0, 0, 0};
    int privates[3] = {0, 0, 0};
    int search_calls[3] = {0, 0, 0};
    uint32_t search_targets[3] = {0, 0, 0};
    uint32_t search_sources[3] = {0, 0, 0};
    for (int run = 0; run < 3; run++) {
        // 0: standard checks; 1: keyed; 2: keyed, the terminator inside a failed enclosing scope.
        const int keyed = run != 0;
        uint8_t header[12];
        uint8_t term[12];
        build_lc(header, 0, 0x00U, 0x00U, 2002U, 1001U, keyed);
        build_lc(term, 1, 0x00U, 0x00U, 2002U, 1001U, keyed);
        burst_rig rig;
        if (rig_open(&rig, 0) != 0) {
            return 1;
        }
        if (rig_send(&rig, header, keyed ? k_r_ras : k_r_none, NULL, 0U, 0x01) != 0) {
            rig_close(&rig);
            return 1;
        }
        g_scan_calls = 0;
        g_scan_target = 0;
        g_scan_source = 0;
        g_scan_private = 0;
        g_search_calls = 0;
        g_search_target = 0;
        g_search_source = 0;
        dsd_trunk_scan_hooks hooks = {0};
        hooks.dmr_conventional_activity = capture_scan;
        dsd_trunk_scan_hooks_set(&hooks);
        dsd_signal_search_evidence_set(capture_search);
        if (run == 2) {
            rig.state->event_crc_invalid[0] = DSD_CRC_FAILED;
        }
        const int sent = rig_send(&rig, term, keyed ? k_r_ras : k_r_none, NULL, 0U, 0x02);
        dsd_signal_search_evidence_set(NULL);
        dsd_trunk_scan_hooks_set(NULL);
        if (sent != 0) {
            rig_close(&rig);
            return 1;
        }
        CHECK(keyed ? "keyed terminator checked" : "standard terminator checked",
              !has(&rig, "-RAS") && !has(&rig, "(CRC ERR)"));
        if (run == 2) {
            CHECK("failed enclosing scope left as it was", rig.state->event_crc_invalid[0] == DSD_CRC_FAILED);
        }
        calls[run] = g_scan_calls;
        targets[run] = g_scan_target;
        sources[run] = g_scan_source;
        privates[run] = g_scan_private;
        search_calls[run] = g_search_calls;
        search_targets[run] = g_search_target;
        search_sources[run] = g_search_source;
        rig_close(&rig);
    }
    CHECK("standard terminator gives scan activity", calls[0] >= 1 && search_calls[0] >= 1);
    CHECK("standard terminator gives Signal Search its identity",
          search_targets[0] == 2002U && search_sources[0] == 1001U);
    CHECK("keyed terminator scan evidence",
          calls[1] == calls[0] && targets[1] == targets[0] && sources[1] == sources[0] && privates[1] == privates[0]);
    CHECK("keyed terminator Signal Search evidence", search_calls[1] == search_calls[0]
                                                         && search_targets[1] == search_targets[0]
                                                         && search_sources[1] == search_sources[0]);
    CHECK("failed scope gives Signal Search no identity",
          search_calls[2] == 0 || (search_targets[2] == 0U && search_sources[2] == 0U));
    return failed;
}

int
main(void) {
    InitAllFecFunction();
    if (!dmr_test_check_reference_burst()) {
        DSD_FPRINTF(stderr, "FAIL: BPTC test encoder does not reproduce the reference burst\n");
        return 1;
    }
    int failed = 0;
    failed |= test_signature_rules();
    failed |= test_noise_csbk_not_ras();
    failed |= test_ras_csbk_distance_gate();
    failed |= test_far_codeword_checked_by_crc();
    failed |= test_ras_lc_never_rs_corrected();
    failed |= test_layout_rules();
    failed |= test_nearest_codeword_adoption();
    failed |= test_keyed_csbk_modes();
    failed |= test_keyed_fec_boundary();
    failed |= test_keyed_exclusions();
    failed |= test_keyed_pi();
    failed |= test_keyed_voice_lc();
    failed |= test_keyed_header_and_terminator();
    failed |= test_keyed_voice_terminator();
    failed |= test_keyed_terminator_lockout();
    failed |= test_keyed_terminator_proves_nothing_else();
    failed |= test_keyed_terminator_scan_evidence();
    failed |= test_keyed_proprietary_on_armed_packet();
    if (failed == 0) {
        printf("DMR_RAS_SIGNATURE: OK\n");
    }
    return failed;
}
