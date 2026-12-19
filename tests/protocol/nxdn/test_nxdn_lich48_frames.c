// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * LICH 0x48 frames through the whole decoder: a frame is built as the air carries it (the LICH, one 348-bit FACCH2
 * field, the PN95 scramble) and read back by nxdn_frame(), whose 0x48 reading (nxdn_lich48_resolve()), channel
 * commits and element decoder are the real ones. The reading decodes the field once; what it decoded is what the
 * frame commits.
 */

#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/dibit.h>
#include <dsd-neo/core/gps.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/dsp/frame_sync.h>
#include <dsd-neo/protocol/nxdn/nxdn.h>
#include <dsd-neo/protocol/nxdn/nxdn_const.h>
#include <dsd-neo/protocol/nxdn/nxdn_deperm.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/position.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "nxdn_internal.h"
#include "test_support.h"

/* The frame the dibit reader hands nxdn_frame(), already scrambled as on the air. */
static uint8_t g_frame[182];
/* Each dibit's reliability as the reader hands it over (build_frame() sets them all to 255). */
static uint8_t g_frame_reliab[182];
static size_t g_frame_pos;

int
// NOLINTNEXTLINE(misc-use-internal-linkage)
getDibitSoft(dsd_opts* opts, dsd_state* state, dsd_dibit_soft_t* out_soft) {
    (void)opts;
    (void)state;
    uint8_t dibit = 0U;
    uint8_t reliability = 255U;
    if (g_frame_pos < sizeof(g_frame)) {
        reliability = g_frame_reliab[g_frame_pos];
        dibit = g_frame[g_frame_pos++];
    }
    if (out_soft != NULL) {
        DSD_MEMSET(out_soft, 0, sizeof(*out_soft));
        out_soft->reliability = reliability;
    }
    return dibit;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
printFrameSync(const dsd_opts* opts, const dsd_state* state, const char* frametype, int offset,
               const char* modulation) {
    (void)opts;
    (void)state;
    (void)frametype;
    (void)offset;
    (void)modulation;
}

/* GPS reports are not under test; the stubs keep the link free of their library. */
void
// NOLINTNEXTLINE(misc-use-internal-linkage)
nxdn_gps_report(const dsd_opts* opts, dsd_state* state, const uint8_t* input, size_t input_bits, uint32_t src,
                const dsd_position_origin* origin) {
    (void)opts;
    (void)state;
    (void)input;
    (void)input_bits;
    (void)src;
    (void)origin;
}

uint8_t
// NOLINTNEXTLINE(misc-use-internal-linkage)
nmea_sentence_checker(const dsd_opts* opts, dsd_state* state, const uint8_t* input, uint8_t slot, int len_bytes,
                      int packet_verified, const dsd_position_origin* origin) {
    (void)opts;
    (void)state;
    (void)input;
    (void)slot;
    (void)len_bytes;
    (void)packet_verified;
    (void)origin;
    return 0U;
}

int
// NOLINTNEXTLINE(misc-use-internal-linkage)
nmea_payload_framed(const uint8_t* input, int len_bytes) {
    (void)input;
    (void)len_bytes;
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

static void
put_bits(uint8_t* bits, size_t at, uint32_t value, size_t width) {
    for (size_t i = 0; i < width; ++i) {
        bits[at + i] = (uint8_t)((value >> (width - 1U - i)) & 1U);
    }
}

/* The rate-1/2 K=5 code every NXDN channel uses (nxdn_conv_decode_soft()), over @p n input bits. */
static void
conv_encode(const uint8_t* in, size_t n, uint8_t* coded) {
    static const uint8_t PARITY[32] = {
        0, 1, 1, 0, 1, 0, 0, 1, 1, 0, 0, 1, 0, 1, 1, 0, 1, 0, 0, 1, 0, 1, 1, 0, 0, 1, 1, 0, 1, 0, 0, 1,
    };
    unsigned int reg = 0U;
    for (size_t i = 0; i < n; i++) {
        reg = ((reg << 1U) | in[i]) & 0x1FU;
        coded[2U * i] = PARITY[reg & 0x19U];
        coded[(2U * i) + 1U] = PARITY[reg & 0x17U];
    }
}

/* A FACCH2 field (TS 1-A §4.5.5): 184 element bits, CRC-15 (XORed with @p crc_flip: nonzero fails it), four tail
   bits, coded, punctured to 348 (two of every 14) and permuted. */
static void
facch2_encode(uint8_t out[348], const uint8_t elements[184], uint16_t crc_flip) {
    uint8_t trellis[203];
    uint8_t coded[406];
    uint8_t punctured[348];
    DSD_MEMSET(trellis, 0, sizeof(trellis));
    DSD_MEMCPY(trellis, elements, 184U);
    put_bits(trellis, 184U, (uint32_t)(crc15(trellis, 184) ^ crc_flip) & 0x7FFFU, 15U);
    conv_encode(trellis, sizeof(trellis), coded);
    size_t n = 0;
    for (size_t k = 0; k < 29U; k++) {
        for (size_t j = 0; j < 14U; j++) {
            if (j != 3U && j != 11U) {
                punctured[n++] = coded[(k * 14U) + j];
            }
        }
    }
    for (size_t i = 0; i < 348U; i++) {
        out[i] = punctured[PERM_12_29[i]];
    }
}

/* One frame (LICH @p lich with its parity) whose 348 bits after the LICH are @p field, scrambled with the default
   PN95 sequence (nxdn_descramble_with_seed(), its own inverse). */
static void
build_frame(uint8_t lich, const uint8_t field[348]) {
    uint8_t bits[364];
    const uint8_t full = (uint8_t)(lich << 1U);
    const uint8_t parity = (uint8_t)(((full >> 7U) + (full >> 6U) + (full >> 5U) + (full >> 4U)) & 1U);
    for (size_t i = 0; i < 8U; i++) {
        bits[2U * i] = (uint8_t)(((full | parity) >> (7U - i)) & 1U);
        bits[(2U * i) + 1U] = 1U;
    }
    DSD_MEMCPY(&bits[16], field, 348U);
    for (size_t i = 0; i < 182U; i++) {
        g_frame[i] = (uint8_t)((bits[2U * i] << 1U) | bits[(2U * i) + 1U]);
    }
    nxdn_descramble_with_seed(g_frame, 182, 0U);
    DSD_MEMSET(g_frame_reliab, 255, sizeof(g_frame_reliab));
    g_frame_pos = 0U;
}

/* Set the reliability of the dibits carrying field bits @p first to @p last (the 348 bits after the LICH; the two bits
   of a dibit share it). */
static void
set_field_reliability(size_t first, size_t last, uint8_t reliability) {
    for (size_t bit = first; bit <= last; bit++) {
        g_frame_reliab[8U + (bit / 2U)] = reliability;
    }
}

static void
clear_state(dsd_opts* opts, dsd_state* state) {
    dsd_state_ext_free_all(state);
    DSD_MEMSET(state, 0, sizeof(*state));
    DSD_MEMSET(opts, 0, sizeof(*opts));
    state->nxdn_last_ran = (unsigned int)-1;
    DSD_SNPRINTF(state->nxdn_location_category, sizeof(state->nxdn_location_category), "%s", " ");
}

/* A conventional NXDN group call in progress, a packet data call header bound, the transmission confirmed. */
static void
open_conventional_call(dsd_state* state) {
    const dsd_call_observation conventional = {
        .protocol = DSD_SYNC_NXDN_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = 500U,
        .policy_target_id = 500U,
        .ota_source_id = 123U,
    };
    state->synctype = DSD_SYNC_NXDN_POS;
    state->nxdn_confirmed = 1;
    (void)dsd_call_state_observe(state, &conventional, DSD_CALL_BOUNDARY_BEGIN);
    state->data_header_valid[0] = 1U;
}

static int
call_is_active(const dsd_state* state) {
    dsd_call_snapshot call;
    return dsd_call_state_get(state, 0U, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE;
}

/*
 * One encoded TX_REL (NXDN TS 1-B 4.2-4.4: it ends a data call) on a 0x48 frame, read by its CRC-15 as the conventional
 * FACCH2 and committed from the decode the reading kept: it ends the live conventional call and drops the bound data
 * call header. The same payload with its CRC-15 broken passes no check, FACCH2's or either PICH/TCH half's, so the
 * frame takes the FACCH2 failure path: it drops the header and ends nothing.
 */
static int
test_tx_release_on_a_lich48_frame(dsd_opts* opts, dsd_state* state) {
    uint8_t elements[184];
    uint8_t field[348];
    DSD_MEMSET(elements, 0, sizeof(elements));
    put_bits(elements, 2U, 0x15U, 6U);  /* RAN 21 */
    put_bits(elements, 10U, 0x08U, 6U); /* TX_REL */
    int rc = 0;
    for (int checked = 1; checked >= 0; checked--) {
        clear_state(opts, state);
        open_conventional_call(state);
        facch2_encode(field, elements, checked ? 0U : 1U);
        build_frame(0x48U, field);
        (void)nxdn_frame(opts, state);
        rc |= expect_int(checked ? "checked tx_rel ends the call" : "failed tx_rel ends nothing", call_is_active(state),
                         checked ? 0 : 1);
        rc |= expect_int(checked ? "checked tx_rel drops the header" : "failed tx_rel drops the header",
                         state->data_header_valid[0], 0);
    }
    return rc;
}

/* A DCR SACCH2 (60 bits): first block flag @p sf_fb, part @p sf_num, message type @p sf_mes, 18 message bits (all clear),
   CRC-6, four tail bits, coded, punctured to 60 (two of every 12) and permuted. */
static void
sacch2_encode(uint8_t out[60], uint8_t sf_fb, uint8_t sf_num, uint8_t sf_mes) {
    uint8_t trellis[36];
    uint8_t coded[72];
    uint8_t punctured[60];
    DSD_MEMSET(trellis, 0, sizeof(trellis));
    put_bits(trellis, 0U, sf_fb, 1U);
    put_bits(trellis, 1U, sf_num, 2U);
    put_bits(trellis, 3U, sf_mes, 5U);
    put_bits(trellis, 26U, crc6(trellis, 26), 6U);
    conv_encode(trellis, sizeof(trellis), coded);
    size_t n = 0;
    for (size_t i = 0; i < 72U; i++) {
        if ((i % 12U) != 5U && (i % 12U) != 11U) {
            punctured[n++] = coded[i];
        }
    }
    for (size_t i = 0; i < 60U; i++) {
        out[i] = punctured[PERM_12_5[i]];
    }
}

/* Read a DCR frame (LICH 0x08) carrying SACCH2 part @p sf_num of a multi-part Call, beginning at symbol @p at. */
static void
send_dcr_part(dsd_opts* opts, dsd_state* state, uint8_t sf_num, uint32_t at) {
    uint8_t field[348];
    DSD_MEMSET(field, 0, sizeof(field));
    sacch2_encode(field, 0U, sf_num, 0x01U); /* Call */
    build_frame(0x08U, field);
    state->symbolcnt = at;
    (void)nxdn_frame(opts, state);
}

/* What a DCR SACCH2 Call's last part printed: a completed message names its user code (UC). */
static int
last_part_completes(dsd_opts* opts, dsd_state* state, uint32_t at) {
    char out[4096];
    dsd_test_capture_stderr cap;
    if (dsd_test_capture_stderr_begin(&cap, "dsdneo_dcr_frames") != 0) {
        return -1;
    }
    send_dcr_part(opts, state, 0U, at);
    if (dsd_test_capture_stderr_end(&cap) != 0 || dsd_test_capture_stderr_read(&cap, out, sizeof(out)) != 0) {
        return -1;
    }
    return strstr(out, "UC: ") != NULL;
}

/*
 * A DCR SACCH2 Call in four parts (3, 2, 1, 0) on four DCR frames through the whole decoder, on NXDN48 and NXDN96: read
 * one frame apart on one stream timeline, the last part completes the message; the same last part after the timeline
 * moved at the normal spacing between two parts (a looped replay rewinding to its start, dsd_symbol.c) completes
 * nothing, and neither does one read two frames after the part before it.
 */
static int
test_dcr_superframe_across_frames(dsd_opts* opts, dsd_state* state) {
    int rc = 0;
    for (int variant = 0; variant < 2; variant++) {
        for (int gap = 0; gap < 3; gap++) {
            clear_state(opts, state);
            opts->frame_nxdn48 = variant == 0;
            opts->frame_nxdn96 = variant == 1;
            state->synctype = DSD_SYNC_NXDN_POS;
            uint32_t at = 1000U;
            for (uint8_t sf_num = 3U; sf_num >= 1U; sf_num--) {
                send_dcr_part(opts, state, sf_num, at);
                at += 192U;
            }
            if (gap == 1) {
                state->symbol_clock_epoch++; /* the replay rewound */
            } else if (gap == 2) {
                at += 192U; /* a frame lost between parts 1 and 0 */
            }
            char label[96];
            static const char* const kinds[3] = {"consecutive", "after a rewind", "after a lost frame"};
            DSD_SNPRINTF(label, sizeof label, "%s dcr last part %s completes", variant ? "nxdn96" : "nxdn48",
                         kinds[gap]);
            rc |= expect_int(label, last_part_completes(opts, state, at), gap == 0);
        }
    }
    return rc;
}

/*
 * A 0x48 frame whose FACCH2 fails its CRC-15 and whose first PICH/TCH half passes its CRC-12 decoded as a DCR frame
 * decodes it (SACCH2, then each half, each from the encoder's start state) reads as DCR through the whole decoder: the
 * failed FACCH2 probe commits nothing, so the bound data call header stays and the conventional call goes on.
 */
static int
test_dcr_reading_commits_no_facch2_failure(dsd_opts* opts, dsd_state* state) {
    static const char hex[] = "860104272194c110ed46d19bb5ffbcd1e873b89317e4ba0ebc9c0206030180406000080c0e04018040c0701";
    uint8_t field[348];
    for (size_t i = 0U; i < sizeof(field); i++) {
        const char c = hex[i / 4U];
        const unsigned nibble = (c >= '0' && c <= '9') ? (unsigned)(c - '0') : (unsigned)(c - 'a' + 10);
        field[i] = (uint8_t)((nibble >> (3U - (i % 4U))) & 1U);
    }
    clear_state(opts, state);
    open_conventional_call(state);
    build_frame(0x48U, field);
    (void)nxdn_frame(opts, state);
    int rc = 0;
    rc |= expect_int("dcr reading keeps the data header", state->data_header_valid[0], 1);
    rc |= expect_int("dcr reading ends no call", call_is_active(state), 1);
    return rc;
}

/* A PICH/TCH half (144 bits) carrying the 80 element bits @p elements: CRC-12, four tail bits, coded, punctured to 144
   (one of every four) and permuted. */
static void
tch_encode(uint8_t out[144], const uint8_t elements[80]) {
    uint8_t trellis[96];
    uint8_t coded[192];
    uint8_t punctured[144];
    DSD_MEMSET(trellis, 0, sizeof(trellis));
    DSD_MEMCPY(trellis, elements, 80U);
    put_bits(trellis, 80U, crc12f(trellis, 80), 12U);
    conv_encode(trellis, sizeof(trellis), coded);
    size_t n = 0;
    for (size_t k = 0; k < 48U; k++) {
        punctured[n++] = coded[(k * 4U) + 0U];
        punctured[n++] = coded[(k * 4U) + 2U];
        punctured[n++] = coded[(k * 4U) + 3U];
    }
    for (size_t i = 0; i < 144U; i++) {
        out[i] = punctured[PERM_16_9[i]];
    }
}

/* Read one 0x48 frame of @p field through the whole decoder; what it printed into @p out. */
static int
read_lich48_frame(dsd_opts* opts, dsd_state* state, const uint8_t field[348], char* out, size_t out_len) {
    dsd_test_capture_stderr cap;
    if (dsd_test_capture_stderr_begin(&cap, "dsdneo_lich48_reading") != 0) {
        return -1;
    }
    build_frame(0x48U, field);
    (void)nxdn_frame(opts, state);
    if (dsd_test_capture_stderr_end(&cap) != 0 || dsd_test_capture_stderr_read(&cap, out, out_len) != 0) {
        return -1;
    }
    return 0;
}

/* A clean DCR 0x48 frame (SACCH2 first block, part 2, message type 2; both PICH/TCH halves carrying the same elements)
   whose 348 bits also decode to a FACCH2 that passes its CRC-15, after 37 of them were changed: the DCR reading, all of
   whose fields check unchanged, is the one taken, read alone and after a checked FACCH2 frame (RAN 9, TX_REL). Both
   halves commit (source 15744, target 21) and nothing of the FACCH2: no FACCH2 message, no RAN 56. */
static int
test_dcr_frame_with_a_false_facch2_reads_dcr(dsd_opts* opts, dsd_state* state) {
    static const uint8_t tch_bytes[10] = {0x32U, 0x00U, 0x00U, 0x3DU, 0x80U, 0x00U, 0x15U, 0x00U, 0x01U, 0x00U};
    static char out[8192];
    uint8_t elements[184];
    uint8_t tch[80];
    uint8_t facch2[348];
    uint8_t dcr[348];
    DSD_MEMSET(elements, 0, sizeof(elements));
    put_bits(elements, 2U, 9U, 6U);     /* RAN 9 */
    put_bits(elements, 10U, 0x08U, 6U); /* TX_REL */
    facch2_encode(facch2, elements, 0U);
    for (size_t i = 0; i < sizeof(tch); i++) {
        tch[i] = (uint8_t)((tch_bytes[i / 8U] >> (7U - (i % 8U))) & 1U);
    }
    DSD_MEMSET(dcr, 0, sizeof(dcr));
    sacch2_encode(dcr, 1U, 2U, 2U);
    tch_encode(&dcr[60], tch);
    tch_encode(&dcr[204], tch);
    int rc = 0;
    for (int after_facch2 = 0; after_facch2 < 2; after_facch2++) {
        clear_state(opts, state);
        if (after_facch2) {
            build_frame(0x48U, facch2);
            (void)nxdn_frame(opts, state);
        }
        if (read_lich48_frame(opts, state, dcr, out, sizeof(out)) != 0) {
            return 1;
        }
        const char* const tag = after_facch2 ? "dcr after a facch2" : "dcr alone";
        const char* first = strstr(out, "Source: 15744; Target: 21");
        rc |= expect_int(tag, first != NULL && strstr(first + 1, "Source: 15744; Target: 21") != NULL, 1);
        rc |= expect_int(tag, strstr(out, "FACCH2") == NULL, 1);
        rc |= expect_int(tag, state->nxdn_last_ran != 56U, 1);
    }
    return rc;
}

/* A clean FACCH2 0x48 frame whose first PICH/TCH half, read from the same bits, passes its CRC-12 by chance: the
   FACCH2 reading, decoded with nothing changed, is the one taken; nothing of the DCR reading commits (with payload
   output on, no PICH/TCH payload line). */
static int
test_facch2_frame_with_a_chance_tch_reads_facch2(dsd_opts* opts, dsd_state* state) {
    static const char hex[] = "28adc0f85d436e6fdaf0c95992181f8199237f8402d8f9";
    static char out[8192];
    uint8_t elements[184];
    uint8_t field[348];
    for (size_t i = 0U; i < sizeof(elements); i++) {
        const char c = hex[i / 4U];
        const unsigned nibble = (c >= '0' && c <= '9') ? (unsigned)(c - '0') : (unsigned)(c - 'a' + 10);
        elements[i] = (uint8_t)((nibble >> (3U - (i % 4U))) & 1U);
    }
    facch2_encode(field, elements, 0U);
    clear_state(opts, state);
    opts->payload = 1; /* a committed PICH/TCH half prints its payload line, whatever its message */
    if (read_lich48_frame(opts, state, field, out, sizeof(out)) != 0) {
        return 1;
    }
    int rc = expect_int("chance tch: the facch2 is read", strstr(out, "FACCH2") != NULL, 1);
    rc |= expect_int("chance tch: no pich/tch commits", strstr(out, " TCH Payload ") == NULL, 1);
    rc |= expect_int("chance tch: no pich/tch message", strstr(out, "Source:") == NULL, 1);
    return rc;
}

/*
 * A TX_REL on a 0x48 frame (RAN 9, source 6556, target 21) with field bit 0 flipped, its bits 204-279 and 306-347
 * received at reliability 1 and 206-207 erased: the FACCH2 checks, and the second PICH/TCH half checks only on its
 * hard-decision retry, which reads the raw bits without their reliabilities. A half that checked only on its retry
 * does not contest a checked FACCH2, so the release is read and ends the call, with the erased bit 206 as received
 * and flipped alike. Taken as a contest, the retry-checked half read the frame as DCR in one of the two.
 */
static int
test_tx_release_with_a_retry_checked_half(dsd_opts* opts, dsd_state* state) {
    uint8_t elements[184];
    uint8_t field[348];
    DSD_MEMSET(elements, 0, sizeof(elements));
    put_bits(elements, 2U, 9U, 6U);     /* RAN 9 */
    put_bits(elements, 10U, 0x08U, 6U); /* TX_REL */
    put_bits(elements, 32U, 6556U, 16U);
    put_bits(elements, 48U, 21U, 16U);
    int rc = 0;
    for (int flip_206 = 0; flip_206 < 2; flip_206++) {
        clear_state(opts, state);
        open_conventional_call(state);
        facch2_encode(field, elements, 0U);
        field[0] ^= 1U;
        if (flip_206) {
            field[206] ^= 1U;
        }
        build_frame(0x48U, field);
        set_field_reliability(204U, 279U, 1U);
        set_field_reliability(306U, 347U, 1U);
        set_field_reliability(206U, 207U, 0U);
        (void)nxdn_frame(opts, state);
        const char* const tag = flip_206 ? "retry half, bit 206 flipped" : "retry half";
        rc |= expect_int(tag, call_is_active(state), 0);
        rc |= expect_int(tag, state->data_header_valid[0], 0);
    }
    return rc;
}

/* 348 bits after the LICH: a single-frame DCR SACCH2 "End" whose CRC-6 passes in bits 0-59, then bits no FACCH2 or
   PICH/TCH check passes. */
static void
lone_sacch2_end_field(uint8_t field[348]) {
    sacch2_encode(field, 1U, 2U, 0x1EU); /* a single-frame End */
    uint32_t lfsr = 0xACE1U;
    for (size_t i = 60U; i < 348U; i++) {
        lfsr = (lfsr >> 1U) ^ ((lfsr & 1U) ? 0xB400U : 0U);
        field[i] = (uint8_t)(lfsr & 1U);
    }
}

/*
 * A 0x48 frame whose DCR SACCH2 passes its CRC-6 while its FACCH2 and both PICH/TCH halves fail is read as a failed
 * FACCH2 frame through the whole decoder: a 6-bit check passes noise one time in 64 and decides nothing. Its SACCH2
 * "End" is not committed, so the live conventional call goes on, and the FACCH2 failure path drops the bound data call
 * header.
 */
static int
test_lone_sacch2_check_reads_facch2(dsd_opts* opts, dsd_state* state) {
    uint8_t field[348];
    uint8_t reliab[348];
    lone_sacch2_end_field(field);
    DSD_MEMSET(reliab, 255, sizeof(reliab));
    int rc = 0;
    /* What each check gives on its own, as the reading decodes them. */
    nxdn_facch2_decode facch2;
    nxdn_facch2_udch_decode_soft(field, reliab, &facch2);
    const nxdn_field_decode sacch2 = nxdn_sacch_decode_soft(field, reliab);
    const nxdn_facch1_decode tch_a = nxdn_facch1_decode_soft(&field[60], &reliab[60]);
    const nxdn_facch1_decode tch_b = nxdn_facch1_decode_soft(&field[204], &reliab[204]);
    rc |= expect_int("lone sacch2: its crc-6 passes", sacch2.crc == sacch2.check, 1);
    rc |= expect_int("lone sacch2: the facch2 fails", facch2.crc == facch2.check, 0);
    rc |= expect_int("lone sacch2: both halves fail", tch_a.crc == tch_a.check || tch_b.crc == tch_b.check, 0);

    clear_state(opts, state);
    open_conventional_call(state);
    build_frame(0x48U, field);
    (void)nxdn_frame(opts, state);
    rc |= expect_int("lone sacch2: the call goes on", call_is_active(state), 1);
    rc |= expect_int("lone sacch2: the facch2 failure drops the header", state->data_header_valid[0], 0);
    return rc;
}

/* One ordinary SACCH superframe segment (TS 1-A §4.5.2) committed as a frame's SACCH: part @p part (0-3, structure
   3, 2, 1, 0), RAN 21, the message type IDLE (0x10) in part 0. */
static void
commit_sacch_segment(dsd_opts* opts, dsd_state* state, int part) {
    static const uint8_t m_data[5] = {0};
    uint8_t trellis[32];
    DSD_MEMSET(trellis, 0, sizeof(trellis));
    put_bits(trellis, 0U, (uint32_t)(3 - part), 2U);
    put_bits(trellis, 2U, 0x15U, 6U);
    if (part == 0) {
        put_bits(trellis, 10U, 0x10U, 6U);
    }
    (void)nxdn_handle_sacch(opts, state, trellis, m_data, 0x2AU, 0x2AU);
}

/*
 * A 0x48 frame read as FACCH2 (here a failed one) carries no ordinary SACCH segment, so it breaks the superframe being
 * assembled: segment 0 before it and segments 1-3 after it are no one message, and the message does not decode. With
 * no such frame between them, the four segments decode.
 */
static int
test_lich48_facch2_breaks_the_sacch_superframe(dsd_opts* opts, dsd_state* state) {
    uint8_t elements[184];
    uint8_t field[348];
    DSD_MEMSET(elements, 0, sizeof(elements));
    put_bits(elements, 2U, 0x15U, 6U);  /* RAN 21 */
    put_bits(elements, 10U, 0x08U, 6U); /* TX_REL */
    facch2_encode(field, elements, 1U); /* failing its CRC-15 */
    int rc = 0;
    for (int between = 0; between <= 1; between++) {
        clear_state(opts, state);
        state->synctype = DSD_SYNC_NXDN_POS;
        state->nxdn_confirmed = 1;
        DSD_MEMSET(state->nxdn_sacch_frame_segment, 1, sizeof(state->nxdn_sacch_frame_segment));
        DSD_MEMSET(state->nxdn_sacch_frame_segcrc, 1, sizeof(state->nxdn_sacch_frame_segcrc));
        state->nxdn_sacch_non_superframe = 0;
        state->NxdnElementsContent.MessageType = 0x22U;
        commit_sacch_segment(opts, state, 0);
        if (between) {
            build_frame(0x48U, field);
            (void)nxdn_frame(opts, state);
            state->nxdn_sacch_non_superframe = 0;
            state->NxdnElementsContent.MessageType = 0x22U;
        }
        for (int part = 1; part < 4; part++) {
            commit_sacch_segment(opts, state, part);
        }
        rc |= expect_int(between ? "segments across a 0x48 facch2 decode nothing" : "segments assemble",
                         state->NxdnElementsContent.MessageType, between ? 0x22 : 0x10);
    }
    return rc;
}

int
main(void) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    if (!opts || !state) {
        free(state);
        free(opts);
        return 1;
    }
    dsd_decode_clock_use_test(1000000000000ULL);
    int rc = 0;
    rc |= test_tx_release_on_a_lich48_frame(opts, state);
    rc |= test_dcr_reading_commits_no_facch2_failure(opts, state);
    rc |= test_dcr_superframe_across_frames(opts, state);
    rc |= test_lone_sacch2_check_reads_facch2(opts, state);
    rc |= test_lich48_facch2_breaks_the_sacch_superframe(opts, state);
    rc |= test_dcr_frame_with_a_false_facch2_reads_dcr(opts, state);
    rc |= test_facch2_frame_with_a_chance_tch_reads_facch2(opts, state);
    rc |= test_tx_release_with_a_retry_checked_half(opts, state);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    dsd_decode_clock_use_system();
    return rc;
}
