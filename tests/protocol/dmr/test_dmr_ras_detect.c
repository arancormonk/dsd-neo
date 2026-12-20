// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* RAS on the DMR carrier: two signature bursts, with or without -F, confirm it; the received identity shows it
 * (DSD_RXID_DMR_RAS) without moving its epoch, and while relaxed CRC is off the console says once that -F decodes
 * what the carrier sends. A burst that is no signature, or one of no carrier, counts for nothing, and the DMR RAS
 * reset and a base station colour-code relock forget the evidence. Bursts go through the real burst handler. */

#include <dsd-neo/core/access_code.h>
#include <dsd-neo/core/bit_packing.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/received_identity.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/fec/block_codes.h>
#include <dsd-neo/fec/bptc.h>
#include <dsd-neo/protocol/dmr/dmr.h>
#include <dsd-neo/runtime/colors.h>
#include <dsd-neo/runtime/frame_sync_hooks.h>
#include <dsd-neo/runtime/scan_mode.h>
#include <dsd-neo/runtime/scan_options.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dmr_bptc_test_encoder.h"
#include "dmr_confidence.h"
#include "dmr_ras_mac.h"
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

static const char k_notice[] =
    "DMR RAS (Restricted Access to System) detected: control and data fail the standard CRC; -F decodes them";
/* With -F configured, under a scan row's own --strict-crc: pressing F there would turn -F off. */
static const char k_notice_row_strict[] = "DMR RAS (Restricted Access to System) detected: control and data fail the "
                                          "standard CRC; -F decodes them, but this channel sets strict CRC itself";

/* Connect Plus adjacent-sites CSBK from the dmr_t3_cc fixture: its CRC passes with R = 0. */
static const uint8_t k_csbk[12] = {0x81, 0x06, 0x04, 0x05, 0x07, 0x0C, 0x0D, 0x00, 0x00, 0x02, 0xA7, 0xC7};
static const char k_csbk_sites[] = "Connect Plus Adjacent Sites: 4; 5; 7; 12; 13;";

static const uint8_t k_r_none[3] = {0, 0, 0};
static const uint8_t k_r_ras[3] = {0, 0, 1}; // BPTC reserved bits = 4, the value RAS systems send

/* One error per row and column: five of them put the codeword beyond the unique decoding radius. */
static const size_t k_scattered[5] = {4, 20, 36, 52, 68};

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
        rig->opts = NULL;
        rig->state = NULL;
        return 1;
    }
    dsd_opts_set_relaxed_crc(rig->opts, relaxed);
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
rig_send_type(burst_rig* rig, const uint8_t bytes[12], const uint8_t r[3], const size_t* flips, size_t flip_count,
              uint8_t databurst) {
    uint8_t bits[96];
    uint8_t info[196];
    dsd_unpack_bytes_to_bits(bytes, 12U, bits, sizeof bits, 12U);
    dmr_test_encode_bptc_196x96(bits, r, info);
    for (size_t i = 0; i < flip_count; i++) {
        flip_deinterleaved(info, flips[i]);
    }
    dsd_test_capture_stderr cap;
    if (dsd_test_capture_stderr_begin(&cap, "dmr_ras_detect") != 0) {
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

/* rig_send_type() for a CSBK. */
static int
rig_send(burst_rig* rig, const uint8_t bytes[12], const uint8_t r[3], const size_t* flips, size_t flip_count) {
    return rig_send_type(rig, bytes, r, flips, flip_count, 0x03);
}

/* The RAS CSBK: its CRC fails against the standard mask, R = 4, a clean codeword. */
static void
ras_csbk(uint8_t out[12]) {
    DSD_MEMCPY(out, k_csbk, 12U);
    out[11] ^= 0x01U;
}

static int
send_ras(burst_rig* rig) {
    uint8_t ras[12];
    ras_csbk(ras);
    return rig_send(rig, ras, k_r_ras, NULL, 0U);
}

static size_t
count(const char* haystack, const char* needle) {
    size_t n = 0;
    for (const char* p = strstr(haystack, needle); p != NULL; p = strstr(p + 1, needle)) {
        n++;
    }
    return n;
}

static int
has_ras_part(const dsd_state* state) {
    return state->rx_id.family == (uint8_t)DSD_RXID_FAMILY_DMR && (state->rx_id.valid & DSD_RXID_DMR_RAS) != 0U;
}

/* Strict CRC (the default): one signature is not enough; the second confirms RAS, sets the part without moving the
   record's epoch, and prints the notice once. Nothing is dispatched, and the third burst says nothing more. */
static int
test_two_signatures_confirm(void) {
    int failed = 0;
    burst_rig rig;
    if (rig_open(&rig, 0) != 0) {
        return 1;
    }
    dsd_rxid_note_access(rig.state, DSD_RXID_FAMILY_DMR, (uint8_t)DSD_ACCESS_CODE_COLOR_CODE, 1U);
    const uint32_t epoch = rig.state->rx_id.epoch;

    if (send_ras(&rig) != 0) {
        rig_close(&rig);
        return 1;
    }
    CHECK("first signature", !dmr_ras_confirmed(rig.state));
    CHECK("first signature", !has_ras_part(rig.state));
    CHECK("first signature", count(rig.out, k_notice) == 0U);
    CHECK("first signature is not accepted without -F", !strstr(rig.out, k_csbk_sites));

    if (send_ras(&rig) != 0) {
        rig_close(&rig);
        return 1;
    }
    CHECK("second signature", dmr_ras_confirmed(rig.state));
    CHECK("second signature", has_ras_part(rig.state));
    CHECK("second signature", (rig.state->rx_id.fresh & DSD_RXID_DMR_RAS) != 0U);
    CHECK("second signature keeps the colour code", (rig.state->rx_id.valid & DSD_RXID_ACCESS) != 0U);
    CHECK("second signature does not move the epoch", rig.state->rx_id.epoch == epoch);
    CHECK("second signature prints the notice once", count(rig.out, k_notice) == 1U);
    char exact[192];
    DSD_SNPRINTF(exact, sizeof exact, "\n%s%s%s", KYEL, k_notice, KNRM);
    CHECK("the notice is its own line, exactly the text between the colour codes", strstr(rig.out, exact) != NULL);
    CHECK("second signature is not accepted without -F", !strstr(rig.out, k_csbk_sites));

    if (send_ras(&rig) != 0) {
        rig_close(&rig);
        return 1;
    }
    CHECK("third signature", has_ras_part(rig.state));
    CHECK("third signature says nothing more", count(rig.out, k_notice) == 0U);
    CHECK("third signature", rig.state->rx_id.epoch == epoch);
    rig_close(&rig);
    return failed;
}

/* Under -F the same two bursts confirm RAS and are accepted as RAS; -F already decodes them, so no notice. */
static int
test_relaxed_confirms_without_notice(void) {
    int failed = 0;
    burst_rig rig;
    if (rig_open(&rig, 1) != 0) {
        return 1;
    }
    char both[16384];
    both[0] = '\0';
    for (int i = 0; i < 2; i++) {
        if (send_ras(&rig) != 0) {
            rig_close(&rig);
            return 1;
        }
        DSD_SNPRINTF(both + strlen(both), sizeof both - strlen(both), "%s", rig.out);
    }
    CHECK("-F", dmr_ras_confirmed(rig.state));
    CHECK("-F", has_ras_part(rig.state));
    CHECK("-F accepts them as RAS", count(both, "-RAS") == 2U && count(both, k_csbk_sites) == 2U);
    CHECK("-F prints no notice", count(both, k_notice) == 0U);
    rig_close(&rig);
    return failed;
}

/* A scan row's own --strict-crc over a configured -F: the notice says the channel keeps strict CRC rather than that -F
   decodes, since -F is on already. Over the strict default -F would still decode the next channel, so the hint
   stands. */
static int
test_strict_row_notice(void) {
    int failed = 0;
    for (int configured = 0; configured <= 1; configured++) {
        burst_rig rig;
        if (rig_open(&rig, configured) != 0) {
            return 1;
        }
        rig.opts->audio_in_type = AUDIO_IN_WAV;
        rig.opts->wav_sample_rate = 48000;
        const dsd_scan_option_values row = {.present = DSD_SCAN_OPT_CRC, .strict_crc = 1};
        if (dsd_scan_mode_enter(rig.opts, rig.state, DSD_SCAN_MODE_DMR) != 0
            || dsd_scan_mode_options(rig.opts, rig.state, &row) != 0) {
            rig_close(&rig);
            return 1;
        }
        rig.state->dmr_stereo = 1;
        rig.state->lastsynctype = DSD_SYNC_DMR_BS_VOICE_POS;
        CHECK("the row keeps strict CRC", !dsd_opts_relaxed_crc(rig.opts));
        char both[16384];
        both[0] = '\0';
        for (int i = 0; i < 2; i++) {
            if (send_ras(&rig) != 0) {
                rig_close(&rig);
                return 1;
            }
            DSD_SNPRINTF(both + strlen(both), sizeof both - strlen(both), "%s", rig.out);
        }
        char plain[192];
        char row_strict[192];
        DSD_SNPRINTF(plain, sizeof plain, "%s%s", k_notice, KNRM);
        DSD_SNPRINTF(row_strict, sizeof row_strict, "%s%s", k_notice_row_strict, KNRM);
        const char* tag = configured ? "strict row over -F" : "strict row over the default";
        CHECK(tag, dmr_ras_confirmed(rig.state));
        CHECK(tag, count(both, configured ? row_strict : plain) == 1U);
        CHECK(tag, count(both, configured ? plain : row_strict) == 0U);
        CHECK("not accepted under the strict row", !strstr(both, k_csbk_sites));
        dsd_scan_mode_leave(rig.opts, rig.state);
        rig_close(&rig);
    }
    return failed;
}

/* Bursts without the signature never confirm: a clean R = 0 CSBK, an R = 0 one whose CRC failed, an R = 4 one five
   errors from its codeword, and a Hytera (FID 0x68) one. */
static int
test_non_signatures_never_confirm(void) {
    int failed = 0;
    uint8_t failed_crc[12];
    DSD_MEMCPY(failed_crc, k_csbk, sizeof failed_crc);
    failed_crc[11] ^= 0x01U;
    uint8_t hytera[12];
    ras_csbk(hytera);
    hytera[1] = 0x68;
    static const char* const tags[4] = {"clean R=0", "failed R=0", "R=4 at distance 5", "Hytera FID"};
    for (int kind = 0; kind < 4; kind++) {
        for (int relaxed = 0; relaxed <= 1; relaxed++) {
            burst_rig rig;
            if (rig_open(&rig, relaxed) != 0) {
                return 1;
            }
            for (int i = 0; i < 3; i++) {
                int rc = 0;
                switch (kind) {
                    case 0: rc = rig_send(&rig, k_csbk, k_r_none, NULL, 0U); break;
                    case 1: rc = rig_send(&rig, failed_crc, k_r_none, NULL, 0U); break;
                    case 2: rc = rig_send(&rig, failed_crc, k_r_ras, k_scattered, 5U); break;
                    default: rc = rig_send(&rig, hytera, k_r_ras, NULL, 0U); break;
                }
                if (rc != 0) {
                    rig_close(&rig);
                    return 1;
                }
                CHECK(tags[kind], count(rig.out, k_notice) == 0U);
            }
            CHECK(tags[kind], !dmr_ras_confirmed(rig.state));
            CHECK(tags[kind], !has_ras_part(rig.state));
            rig_close(&rig);
        }
    }
    return failed;
}

/* A signature in a frame read across a carrier boundary, or cut by an input interruption, is no carrier's. */
static int
test_bursts_of_no_carrier_do_not_count(void) {
    int failed = 0;
    burst_rig rig;
    if (rig_open(&rig, 0) != 0) {
        return 1;
    }
    if (send_ras(&rig) != 0) {
        rig_close(&rig);
        return 1;
    }
    rig.state->frame_dispatch_active = 1;
    rig.state->frame_dispatch_carrier_seq = rig.state->carrier_seq;
    rig.state->carrier_seq++;
    if (send_ras(&rig) != 0) {
        rig_close(&rig);
        return 1;
    }
    CHECK("frame read across a boundary", !dmr_ras_confirmed(rig.state) && !has_ras_part(rig.state));
    rig.state->frame_dispatch_active = 0;
    rig.state->input_interrupted = 1;
    if (send_ras(&rig) != 0) {
        rig_close(&rig);
        return 1;
    }
    CHECK("frame cut by an interruption", !dmr_ras_confirmed(rig.state) && !has_ras_part(rig.state));
    rig.state->input_interrupted = 0;
    if (send_ras(&rig) != 0) {
        rig_close(&rig);
        return 1;
    }
    CHECK("the carrier's second signature", dmr_ras_confirmed(rig.state) && has_ras_part(rig.state));
    CHECK("the carrier's second signature", count(rig.out, k_notice) == 1U);
    rig_close(&rig);
    return failed;
}

/* dmr_ras_reset(): one signature, the reset, one more does not confirm; after a confirmation the reset drops the
   part, keeps the epoch and the other parts, and the next confirmation prints the notice again. */
static int
test_reset_forgets_the_evidence(void) {
    int failed = 0;
    burst_rig rig;
    if (rig_open(&rig, 0) != 0) {
        return 1;
    }
    dsd_rxid_note_access(rig.state, DSD_RXID_FAMILY_DMR, (uint8_t)DSD_ACCESS_CODE_COLOR_CODE, 1U);
    if (send_ras(&rig) != 0) {
        rig_close(&rig);
        return 1;
    }
    dmr_ras_reset(rig.state);
    if (send_ras(&rig) != 0) {
        rig_close(&rig);
        return 1;
    }
    CHECK("signature, reset, signature", !dmr_ras_confirmed(rig.state) && !has_ras_part(rig.state));
    if (send_ras(&rig) != 0) {
        rig_close(&rig);
        return 1;
    }
    CHECK("two after the reset", dmr_ras_confirmed(rig.state) && has_ras_part(rig.state));
    const uint32_t epoch = rig.state->rx_id.epoch;
    dmr_ras_reset(rig.state);
    CHECK("reset after a confirmation", !dmr_ras_confirmed(rig.state) && !has_ras_part(rig.state));
    CHECK("reset after a confirmation", (rig.state->rx_id.fresh & DSD_RXID_DMR_RAS) == 0U);
    CHECK("reset keeps the epoch", rig.state->rx_id.epoch == epoch);
    CHECK("reset keeps the colour code", (rig.state->rx_id.valid & DSD_RXID_ACCESS) != 0U);
    if (send_ras(&rig) != 0) {
        rig_close(&rig);
        return 1;
    }
    CHECK("one after the reset", !has_ras_part(rig.state) && count(rig.out, k_notice) == 0U);
    if (send_ras(&rig) != 0) {
        rig_close(&rig);
        return 1;
    }
    CHECK("the next confirmation tells again", has_ras_part(rig.state) && count(rig.out, k_notice) == 1U);
    rig_close(&rig);
    return failed;
}

/* Locks the BS confidence gate, from an acquisition reset, onto @p color_code. */
static void
lock_colour_code(dsd_state* state, unsigned int color_code) {
    dmr_confidence_reset(state);
    for (int i = 0; i < 2; i++) {
        (void)dmr_confidence_note_data_burst(NULL, state, color_code);
    }
}

/* A base station colour-code change is another system on the carrier: the evidence of the last one goes, before and
   after a confirmation, whether the locked gate relocks or an acquisition reset on the same carrier (a burst error,
   a no-carrier pass that left the identity step) unlocks it and it locks onto another code. The carrier's first lock
   (colour code 16, not decoded, as a carrier boundary leaves it) and a lock back onto the same code keep it. */
static int
test_bs_colour_relock_resets(void) {
    int failed = 0;
    burst_rig rig;
    if (rig_open(&rig, 0) != 0) {
        return 1;
    }
    /* A signature before the carrier's first lock still counts. */
    if (send_ras(&rig) != 0) {
        rig_close(&rig);
        return 1;
    }
    lock_colour_code(rig.state, 1U);
    CHECK("locked on colour code 1", rig.state->dmr_confidence_locked == 1U && rig.state->dmr_color_code == 1U);
    CHECK("the carrier's first lock keeps the evidence", rig.state->dmr_ras_signatures == 1U);
    (void)dmr_confidence_note_data_burst(NULL, rig.state, 1U);
    if (send_ras(&rig) != 0) {
        rig_close(&rig);
        return 1;
    }
    CHECK("the locked colour code keeps the evidence", dmr_ras_confirmed(rig.state) && has_ras_part(rig.state));

    for (int i = 0; i < 4; i++) {
        (void)dmr_confidence_note_data_burst(NULL, rig.state, 2U);
    }
    CHECK("relocked on colour code 2", rig.state->dmr_confidence_color_code == 2U);
    CHECK("the relock drops the confirmation", !dmr_ras_confirmed(rig.state) && !has_ras_part(rig.state));
    if (send_ras(&rig) != 0) {
        rig_close(&rig);
        return 1;
    }
    for (int i = 0; i < 4; i++) {
        (void)dmr_confidence_note_data_burst(NULL, rig.state, 3U);
    }
    CHECK("relocked on colour code 3", rig.state->dmr_confidence_color_code == 3U);
    if (send_ras(&rig) != 0) {
        rig_close(&rig);
        return 1;
    }
    CHECK("signature, relock, signature", !dmr_ras_confirmed(rig.state) && !has_ras_part(rig.state));

    /* An acquisition reset keeps dmr_color_code: a first lock onto another code is the change (the header would read
       the new code with the last system's RAS), one onto the same code is the same system. */
    for (int round = 0; round < 2; round++) {
        if (send_ras(&rig) != 0) {
            rig_close(&rig);
            return 1;
        }
        CHECK("confirmed on colour code 3", dmr_ras_confirmed(rig.state) && has_ras_part(rig.state));
        lock_colour_code(rig.state, 3U);
        CHECK("a lock back onto colour code 3 keeps the confirmation",
              dmr_ras_confirmed(rig.state) && has_ras_part(rig.state));
        lock_colour_code(rig.state, 2U);
        CHECK("an unlocked gate's lock onto colour code 2", rig.state->dmr_color_code == 2U);
        CHECK("drops the confirmation", !dmr_ras_confirmed(rig.state) && !has_ras_part(rig.state));
        if (send_ras(&rig) != 0) {
            rig_close(&rig);
            return 1;
        }
        lock_colour_code(rig.state, 3U);
        if (send_ras(&rig) != 0) {
            rig_close(&rig);
            return 1;
        }
        CHECK("signature, reset and lock onto another code, signature",
              !dmr_ras_confirmed(rig.state) && !has_ras_part(rig.state));
    }
    rig_close(&rig);
    return failed;
}

/* Issue #834: PROVEN content notes the scan quiet check hears through the content-evidence hook. */
static int g_quiet_proven;
static int g_quiet_other;

static void
record_quiet_note(dsd_state* state, int level, uint32_t hold_ms) {
    (void)state;
    (void)hold_ms;
    if (level == DSD_CONTENT_EVIDENCE_PROVEN) {
        g_quiet_proven++;
    } else {
        g_quiet_other++;
    }
}

/* One burst of @p kind (0: a clean CSBK, 1: the RAS signature, 2: a CSBK whose CRC failed, 3: one beyond the unique
   decoding radius) through the real handler, on a base station or a mobile (@p ms) carrier with no colour-code lock,
   with -F @p relaxed and skip-silent @p on: the PROVEN notes it made, -1 when the rig failed. What it printed and the
   carrier's RAS and TDMA facts go to @p out, @p ras and @p tdma. */
static int
quiet_burst(int kind, int ms, int relaxed, int on, char* out, size_t out_sz, int* ras, int* tdma) {
    burst_rig rig;
    if (rig_open(&rig, relaxed) != 0) {
        return -1;
    }
    rig.opts->scan_skip_silent = on;
    rig.state->dmr_ms_mode = ms;
    uint8_t bytes[12];
    DSD_MEMCPY(bytes, k_csbk, sizeof bytes);
    if (kind != 0) {
        bytes[11] ^= 0x01U;
    }
    g_quiet_proven = 0;
    g_quiet_other = 0;
    const int rc = rig_send(&rig, bytes, kind == 1 || kind == 3 ? k_r_ras : k_r_none, kind == 3 ? k_scattered : NULL,
                            kind == 3 ? 5U : 0U);
    DSD_SNPRINTF(out, out_sz, "%s", rig.out);
    *ras = dmr_ras_confirmed(rig.state) || has_ras_part(rig.state);
    *tdma = rig.state->tdma_carrier;
    rig_close(&rig);
    return rc != 0 ? -1 : g_quiet_proven;
}

/* A burst whose own check passed proves the carrier to a scan quiet check, with no colour-code lock, on a mobile
   carrier as on a base station; so does a RAS signature -F accepts. A RAS signature under strict CRC, a failed CRC and
   a burst beyond the decoding radius note nothing; nothing is PARTIAL here. What the handler prints, the carrier's RAS
   evidence and its TDMA proof are the same with the setting on as off: the notes change no decode, CRC verdict or
   publication. */
static int
test_quiet_check_hears_proven_bursts(void) {
    int failed = 0;
    dsd_frame_sync_hooks hooks;
    DSD_MEMSET(&hooks, 0, sizeof hooks);
    hooks.content_evidence = record_quiet_note;
    dsd_frame_sync_hooks_set(&hooks);
    static const char* const tags[4] = {"clean CSBK", "RAS signature", "failed CRC", "beyond the radius"};
    for (int kind = 0; kind < 4; kind++) {
        for (int ms = 0; ms <= 1; ms++) {
            for (int relaxed = 0; relaxed <= 1; relaxed++) {
                static char out_off[8192];
                static char out_on[8192];
                int ras_off = 0;
                int ras_on = 0;
                int tdma_off = 0;
                int tdma_on = 0;
                const int off = quiet_burst(kind, ms, relaxed, 0, out_off, sizeof out_off, &ras_off, &tdma_off);
                const int on = quiet_burst(kind, ms, relaxed, 1, out_on, sizeof out_on, &ras_on, &tdma_on);
                const int want = kind == 0 || (kind == 1 && relaxed) ? 1 : 0;
                CHECK(tags[kind], off == 0);
                CHECK(tags[kind], on == want);
                CHECK(tags[kind], g_quiet_other == 0);
                CHECK(tags[kind], strcmp(out_off, out_on) == 0 && ras_off == ras_on && tdma_off == tdma_on);
            }
        }
    }
    dsd_frame_sync_hooks_set(NULL);
    return failed;
}

/* A Capacity Max control channel's FID 0x10 C_ALOHA (system 2101) as received: a RAS signature whose keyed check
   matches the default access key. */
static const uint8_t k_keyed_aloha[12] = {0x99, 0x10, 0x09, 0x00, 0xF6, 0x84, 0x05, 0x00, 0x00, 0x00, 0x16, 0xA3};

static int
send_keyed(burst_rig* rig) {
    return rig_send(rig, k_keyed_aloha, k_r_ras, NULL, 0U);
}

/* The latch beside the signature count. */
static int
unverified_latched(const dsd_state* state) {
    return state->dmr_ras_unverified != 0U;
}

static int
has_unverified_part(const dsd_state* state) {
    return (state->rx_id.valid & DSD_RXID_DMR_RAS_UNVERIFIED) != 0U;
}

/* Sends @p count bursts with @p send, collecting what they printed in @p out. */
static int
send_collect(burst_rig* rig, int (*send)(burst_rig*), int count_bursts, char* out, size_t out_size) {
    out[0] = '\0';
    for (int i = 0; i < count_bursts; i++) {
        if (send(rig) != 0) {
            return 1;
        }
        DSD_SNPRINTF(out + strlen(out), out_size - strlen(out), "%s", rig->out);
    }
    return 0;
}

/* Strict CRC. RAS bursts that all verify under the default access key confirm RAS without the advice that -F decodes
   them (it would decode nothing more): the part, no unverified part, no notice. A later burst on the same carrier that
   does not verify brings the advice once. The other order the same: a miss first, then a verified burst, and the
   notice comes with the confirmation. */
static int
test_verified_signatures_bring_no_advice(void) {
    int failed = 0;
    char out[16384];
    burst_rig rig;
    if (rig_open(&rig, 0) != 0) {
        return 1;
    }
    dsd_rxid_note_access(rig.state, DSD_RXID_FAMILY_DMR, (uint8_t)DSD_ACCESS_CODE_COLOR_CODE, 1U);
    if (send_collect(&rig, send_keyed, 3, out, sizeof out) != 0) {
        rig_close(&rig);
        return 1;
    }
    CHECK("verified only", dmr_ras_confirmed(rig.state) && has_ras_part(rig.state));
    CHECK("verified only", !has_unverified_part(rig.state) && !dmr_ras_unverified_confirmed(rig.state));
    CHECK("verified only: no notice", count(out, "DMR RAS (Restricted Access to System) detected") == 0U);
    CHECK("verified only: decoded", count(out, "Capacity Max") == 3U && count(out, "-RAS") == 0U);
    if (send_ras(&rig) != 0) {
        rig_close(&rig);
        return 1;
    }
    CHECK("a later miss", has_unverified_part(rig.state) && dmr_ras_unverified_confirmed(rig.state));
    CHECK("a later miss: the notice once", count(rig.out, k_notice) == 1U);
    if (send_collect(&rig, send_ras, 1, out, sizeof out) != 0 || send_keyed(&rig) != 0) {
        rig_close(&rig);
        return 1;
    }
    CHECK("no second notice", count(out, k_notice) == 0U && count(rig.out, k_notice) == 0U);
    CHECK("a verified burst keeps the unverified part", has_unverified_part(rig.state));
    rig_close(&rig);

    if (rig_open(&rig, 0) != 0) {
        return 1;
    }
    if (send_ras(&rig) != 0) {
        rig_close(&rig);
        return 1;
    }
    CHECK("miss first", count(rig.out, k_notice) == 0U && !has_ras_part(rig.state));
    if (send_keyed(&rig) != 0) {
        rig_close(&rig);
        return 1;
    }
    CHECK("then verified: confirmed with the advice", has_ras_part(rig.state) && has_unverified_part(rig.state));
    CHECK("then verified: the notice", count(rig.out, k_notice) == 1U);
    rig_close(&rig);
    return failed;
}

/* An MBC header is a layout the keyed check does not cover: its signature is an unverified observation even when the
   default key's check would match, so with a verified CSBK it confirms RAS with the advice. A keyed data header and
   data terminator (issue #1139) are covered: with the verified CSBK they confirm RAS without it. */
static int
test_excluded_layout_counts_as_unverified(void) {
    int failed = 0;
    uint8_t mbc[12] = {0x31, 0x00, 0x00, 0x00, 0x2A, 0x00, 0x00, 0x18, 0x81, 0x00, 0, 0};
    const uint16_t keyed = (uint16_t)(dmr_ras_mac_type0(mbc) ^ 0xAAAAU);
    mbc[10] = (uint8_t)(keyed >> 8);
    mbc[11] = (uint8_t)keyed;
    burst_rig rig;
    if (rig_open(&rig, 0) != 0) {
        return 1;
    }
    if (rig_send_type(&rig, mbc, k_r_ras, NULL, 0U, 0x04) != 0 || send_keyed(&rig) != 0) {
        rig_close(&rig);
        return 1;
    }
    CHECK("MBC header then keyed CSBK", has_ras_part(rig.state) && has_unverified_part(rig.state));
    CHECK("MBC header then keyed CSBK: the notice", count(rig.out, k_notice) == 1U);
    rig_close(&rig);

    // Made up (2002 to 1001), keyed by an independent reference implementation of the check.
    static const uint8_t k_header[12] = {0x43, 0x40, 0x00, 0x03, 0xE9, 0x00, 0x07, 0xD2, 0x83, 0x58, 0xC7, 0x97};
    static const uint8_t k_td_lc[12] = {0x30, 0x00, 0x00, 0x03, 0xE9, 0x00, 0x07, 0xD2, 0x08, 0x43, 0xB4, 0x95};
    char out[16384];
    if (rig_open(&rig, 0) != 0) {
        return 1;
    }
    if (rig_send_type(&rig, k_header, k_r_ras, NULL, 0U, 0x06) != 0) {
        rig_close(&rig);
        return 1;
    }
    DSD_SNPRINTF(out, sizeof out, "%s", rig.out);
    if (rig_send_type(&rig, k_td_lc, k_r_ras, NULL, 0U, 0x02) != 0) {
        rig_close(&rig);
        return 1;
    }
    DSD_SNPRINTF(out + strlen(out), sizeof out - strlen(out), "%s", rig.out);
    if (send_keyed(&rig) != 0) {
        rig_close(&rig);
        return 1;
    }
    DSD_SNPRINTF(out + strlen(out), sizeof out - strlen(out), "%s", rig.out);
    CHECK("keyed header, terminator and CSBK", dmr_ras_confirmed(rig.state) && has_ras_part(rig.state));
    CHECK("keyed header, terminator and CSBK", !has_unverified_part(rig.state) && !unverified_latched(rig.state));
    CHECK("keyed header, terminator and CSBK: no notice", count(out, k_notice) == 0U && count(out, "-RAS") == 0U);
    rig_close(&rig);
    return failed;
}

/* A miss read across a carrier boundary is no carrier's: a verified-only carrier keeps no advice; the next miss of its
   own brings it. The RAS reset forgets the observation with the rest: two verified bursts after it bring no advice. */
static int
test_unverified_observation_is_the_carriers(void) {
    int failed = 0;
    char out[16384];
    burst_rig rig;
    if (rig_open(&rig, 0) != 0) {
        return 1;
    }
    if (send_collect(&rig, send_keyed, 2, out, sizeof out) != 0) {
        rig_close(&rig);
        return 1;
    }
    rig.state->frame_dispatch_active = 1;
    rig.state->frame_dispatch_carrier_seq = rig.state->carrier_seq;
    rig.state->carrier_seq++;
    if (send_ras(&rig) != 0) {
        rig_close(&rig);
        return 1;
    }
    CHECK("a miss across a boundary", !has_unverified_part(rig.state) && !unverified_latched(rig.state));
    CHECK("a miss across a boundary: no notice", count(rig.out, k_notice) == 0U);
    rig.state->frame_dispatch_active = 0;
    rig.state->input_interrupted = 1;
    if (send_ras(&rig) != 0) {
        rig_close(&rig);
        return 1;
    }
    CHECK("a miss cut by an interruption", !unverified_latched(rig.state) && count(rig.out, k_notice) == 0U);
    rig.state->input_interrupted = 0;
    if (send_ras(&rig) != 0) {
        rig_close(&rig);
        return 1;
    }
    CHECK("the carrier's own miss", has_unverified_part(rig.state) && count(rig.out, k_notice) == 1U);
    dmr_ras_reset(rig.state);
    CHECK("the reset", !unverified_latched(rig.state) && !has_unverified_part(rig.state));
    if (send_collect(&rig, send_keyed, 2, out, sizeof out) != 0) {
        rig_close(&rig);
        return 1;
    }
    CHECK("verified after the reset", has_ras_part(rig.state) && !has_unverified_part(rig.state));
    CHECK("verified after the reset: no notice", count(out, "DMR RAS (Restricted Access to System) detected") == 0U);
    rig_close(&rig);
    return failed;
}

/* A scan row's own --strict-crc, over a configured -F and over the default: verified bursts bring no notice either
   way. */
static int
test_strict_row_verified_no_notice(void) {
    int failed = 0;
    for (int configured = 0; configured <= 1; configured++) {
        burst_rig rig;
        if (rig_open(&rig, configured) != 0) {
            return 1;
        }
        rig.opts->audio_in_type = AUDIO_IN_WAV;
        rig.opts->wav_sample_rate = 48000;
        const dsd_scan_option_values row = {.present = DSD_SCAN_OPT_CRC, .strict_crc = 1};
        if (dsd_scan_mode_enter(rig.opts, rig.state, DSD_SCAN_MODE_DMR) != 0
            || dsd_scan_mode_options(rig.opts, rig.state, &row) != 0) {
            rig_close(&rig);
            return 1;
        }
        rig.state->dmr_stereo = 1;
        rig.state->lastsynctype = DSD_SYNC_DMR_BS_VOICE_POS;
        char out[16384];
        if (send_collect(&rig, send_keyed, 2, out, sizeof out) != 0) {
            dsd_scan_mode_leave(rig.opts, rig.state);
            rig_close(&rig);
            return 1;
        }
        const char* tag = configured ? "verified, strict row over -F" : "verified, strict row over the default";
        CHECK(tag, dmr_ras_confirmed(rig.state));
        CHECK(tag, count(out, "DMR RAS (Restricted Access to System) detected") == 0U);
        CHECK(tag, count(out, "Capacity Max") == 2U);
        dsd_scan_mode_leave(rig.opts, rig.state);
        rig_close(&rig);
    }
    return failed;
}

int
main(void) {
    int failed = 0;
    InitAllFecFunction();
    if (!dmr_test_check_reference_burst()) {
        DSD_FPRINTF(stderr, "FAIL: the BPTC test encoder does not reproduce the reference burst\n");
        return 1;
    }
    failed |= test_two_signatures_confirm();
    failed |= test_relaxed_confirms_without_notice();
    failed |= test_strict_row_notice();
    failed |= test_non_signatures_never_confirm();
    failed |= test_bursts_of_no_carrier_do_not_count();
    failed |= test_reset_forgets_the_evidence();
    failed |= test_bs_colour_relock_resets();
    failed |= test_quiet_check_hears_proven_bursts();
    failed |= test_verified_signatures_bring_no_advice();
    failed |= test_excluded_layout_counts_as_unverified();
    failed |= test_unverified_observation_is_the_carriers();
    failed |= test_strict_row_verified_no_notice();
    if (failed) {
        return 1;
    }
    DSD_FPRINTF(stdout, "DMR_RAS_DETECT: OK\n");
    return 0;
}
