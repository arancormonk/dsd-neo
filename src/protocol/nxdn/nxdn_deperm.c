// SPDX-License-Identifier: GPL-3.0-or-later
//NXDN descramble/deperm/depuncture and crc/utility functions
//Reworked portions from Osmocom OP25

/* -*- c++ -*- */
/*
 * NXDN Encoder/Decoder (C) Copyright 2019 Max H. Parke KA1RBI
 *
 *
 * This is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 3, or (at your option)
 * any later version.
 *
 * This software is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this software; see the file COPYING.  If not, write to
 * the Free Software Foundation, Inc., 51 Franklin Street,
 * Boston, MA 02110-1301, USA.
 */

#include <dsd-neo/core/access_code.h>
#include <dsd-neo/core/audio.h>
#include <dsd-neo/core/bit_packing.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/events.h>
#include <dsd-neo/core/file_io.h>
#include <dsd-neo/core/key_presence.h>
#include <dsd-neo/core/nxdn_channel_access.h>
#include <dsd-neo/core/nxdn_session.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/received_identity.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/fec/trellis.h>
#include <dsd-neo/protocol/nxdn/nxdn.h>
#include <dsd-neo/protocol/nxdn/nxdn_alias_decode.h>
#include <dsd-neo/protocol/nxdn/nxdn_cc_hunt.h>
#include <dsd-neo/protocol/nxdn/nxdn_const.h>
#include <dsd-neo/protocol/nxdn/nxdn_convolution.h>
#include <dsd-neo/protocol/nxdn/nxdn_deperm.h>
#include <dsd-neo/protocol/nxdn/nxdn_lfsr.h>
#include <dsd-neo/runtime/colors.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/secret_redaction.h"
#include "dsd-neo/core/state_fwd.h"
#include "nxdn_confirm.h"
#include "nxdn_internal.h"

uint8_t crc6(const uint8_t buf[], int len);
uint16_t crc12f(const uint8_t buf[], int len);
uint16_t crc15(const uint8_t buf[], int len);
uint16_t crc16cac(const uint8_t buf[], int len);
uint8_t crc7_scch(const uint8_t bits[], int len);

int
nxdn_dcr_is_sb0_message_type(uint8_t message_type) {
    // SACCH2 sf_mes 0x01 identifies call (SB0) traffic; other values are PDU/End/Idle.
    return message_type == 0x01U;
}

int
nxdn_sacch_part_of_frame(uint8_t sf) {
    switch (sf) {
        case 2: return 1;
        case 1: return 2;
        case 0: return 3;
        default: return 0;
    }
}

int
nxdn_ran_from_trellis(const uint8_t* trellis_buf) {
    return (trellis_buf[2] << 5) | (trellis_buf[3] << 4) | (trellis_buf[4] << 3) | (trellis_buf[5] << 2)
           | (trellis_buf[6] << 1) | trellis_buf[7];
}

/* The RAN a channel that passed its own check carries (a CAC, a FACCH2/UDCH, a SACCH once the transmission is
   confirmed): the carrier's received access code. */
static void
nxdn_note_received_ran(dsd_state* state, int ran) {
    dsd_rxid_note_access(state, DSD_RXID_FAMILY_NXDN, (uint8_t)DSD_ACCESS_CODE_RAN, (uint16_t)ran);
}

void
nxdn_reset_payload_seed_if_forced(dsd_state* state) {
    if ((state->nxdn_cipher_type == 1 || state->M == 1) && dsd_key_scalar_present(state, 0)) {
        state->nxdn_payload_mi = state->R;
        state->nxdn_iv_on_air = 0U; /* loaded from the key: never an MI */
    }
}

static void
nxdn_advance_payload_seed_for_part(dsd_state* state, int part_of_frame) {
    const char ambe_temp[49] = {0};
    char ambe_d[49] = {0};

    for (int start = 0; start < part_of_frame; start++) {
        LFSRN(ambe_temp, ambe_d, state);
        LFSRN(ambe_temp, ambe_d, state);
        LFSRN(ambe_temp, ambe_d, state);
        LFSRN(ambe_temp, ambe_d, state);
    }
}

void
nxdn_prepare_sacch_payload_seed(dsd_state* state, int part_of_frame) {
    if (part_of_frame == 0) {
        nxdn_reset_payload_seed_if_forced(state);
    }
    if (state->nxdn_cipher_type == 0x1) {
        nxdn_reset_payload_seed_if_forced(state);
        if (part_of_frame != 0) {
            nxdn_advance_payload_seed_for_part(state, part_of_frame);
        }
    }
}

void
nxdn_depermute_rel(const uint8_t* input, const uint8_t* reliab, size_t len, const uint16_t* perm, uint8_t* deperm,
                   uint8_t* deperm_rel) {
    for (size_t i = 0; i < len; i++) {
        deperm[perm[i]] = input[i];
        deperm_rel[perm[i]] = reliab[i];
    }
}

void
nxdn_depermute_rel_u8(const uint8_t* input, const uint8_t* reliab, size_t len, const uint8_t* perm, uint8_t* deperm,
                      uint8_t* deperm_rel) {
    for (size_t i = 0; i < len; i++) {
        deperm[perm[i]] = input[i];
        deperm_rel[perm[i]] = reliab[i];
    }
}

/*
 * A puncture pattern as one group of coded bits: for each coded bit of the group, the index of its sent bit among the
 * group's sent bits, or NXDN_PUNCTURED for a coded bit that is not sent. The depuncture (received bits to the decoder's
 * coded positions) and nxdn_sent_bits_changed() (a decoded field re-encoded to its sent bits) read the same tables.
 */
#define NXDN_PUNCTURED 0xFFU

typedef struct {
    const uint8_t* map;
    size_t coded; /* coded bits per group */
    size_t sent;  /* sent bits per group */
} nxdn_puncture;

static const uint8_t k_nxdn_puncture_12_5_map[12] = {0, 1, 2, 3, 4, NXDN_PUNCTURED, 5, 6, 7, 8, 9, NXDN_PUNCTURED};
static const uint8_t k_nxdn_puncture_16_9_map[4] = {0, NXDN_PUNCTURED, 1, 2};
static const uint8_t k_nxdn_puncture_12_group_map[14] = {
    0, 1, 2, NXDN_PUNCTURED, 3, 4, 5, 6, 7, 8, 9, NXDN_PUNCTURED, 10, 11,
};
/* SACCH and SCCH (60 sent of 72), FACCH1 and PICH/TCH (144 of 192), FACCH2 and UDCH (348 of 406). */
static const nxdn_puncture k_nxdn_puncture_12_5 = {k_nxdn_puncture_12_5_map, 12U, 10U};
static const nxdn_puncture k_nxdn_puncture_16_9 = {k_nxdn_puncture_16_9_map, 4U, 3U};
static const nxdn_puncture k_nxdn_puncture_12_group = {k_nxdn_puncture_12_group_map, 14U, 12U};

static void
nxdn_depuncture_rel(const uint8_t* deperm, const uint8_t* deperm_rel, size_t groups, const nxdn_puncture* p,
                    uint8_t* depunc, uint8_t* depunc_rel) {
    size_t out = 0;
    for (size_t group = 0; group < groups; group++) {
        const size_t base = group * p->sent;
        for (size_t i = 0; i < p->coded; i++) {
            if (p->map[i] == NXDN_PUNCTURED) {
                depunc[out] = 0;
                depunc_rel[out++] = 0;
            } else {
                depunc[out] = deperm[base + p->map[i]];
                depunc_rel[out++] = deperm_rel[base + p->map[i]];
            }
        }
    }
}

void
nxdn_depuncture_12_5_rel(const uint8_t* deperm, const uint8_t* deperm_rel, uint8_t* depunc, uint8_t* depunc_rel) {
    nxdn_depuncture_rel(deperm, deperm_rel, 6U, &k_nxdn_puncture_12_5, depunc, depunc_rel);
}

void
nxdn_depuncture_16_9_rel(const uint8_t* deperm, const uint8_t* deperm_rel, uint8_t* depunc, uint8_t* depunc_rel) {
    nxdn_depuncture_rel(deperm, deperm_rel, 48U, &k_nxdn_puncture_16_9, depunc, depunc_rel);
}

void
nxdn_depuncture_12_group_rel(const uint8_t* deperm, const uint8_t* deperm_rel, size_t groups, uint8_t* depunc,
                             uint8_t* depunc_rel) {
    nxdn_depuncture_rel(deperm, deperm_rel, groups, &k_nxdn_puncture_12_group, depunc, depunc_rel);
}

static uint8_t
nxdn_parity5(unsigned int v) {
    v ^= v >> 4U;
    v ^= v >> 2U;
    v ^= v >> 1U;
    return (uint8_t)(v & 1U);
}

/* The rate-1/2 K=5 code CNXDNConvolution_decode() and _decode_soft() decode, from the all-zero register: the register
   holds the last five input bits, the newest in bit 0; the first output taps bits 4, 3 and 0 (0x19, 1 + D^3 + D^4), the
   second bits 4, 2, 1 and 0 (0x17, 1 + D + D^2 + D^4). */
void
nxdn_conv_encode(const uint8_t* in, size_t n, uint8_t* coded) {
    unsigned int reg = 0U;
    for (size_t i = 0; i < n; i++) {
        reg = ((reg << 1U) | (in[i] & 1U)) & 0x1FU;
        coded[2U * i] = nxdn_parity5(reg & 0x19U);
        coded[(2U * i) + 1U] = nxdn_parity5(reg & 0x17U);
    }
}

/*
 * How a field's decode departs from its received bits: @p decoded holds the @p decoded_bits input bits the decode gave
 * (the four zero tail bits follow them), @p deperm and @p deperm_rel the received bits and their reliabilities after
 * depermutation, in @p groups groups of puncture @p p. The decode is re-encoded (nxdn_conv_encode()), punctured as
 * sent, and compared bit by bit: the sent bits that differ, the sum of their reliabilities, and the sum of the
 * reliabilities of all sent bits. A size that does not fit counts every sent bit as changed.
 */
static nxdn_sent_bits_change
nxdn_sent_bits_changed(const uint8_t* decoded, size_t decoded_bits, const uint8_t* deperm, const uint8_t* deperm_rel,
                       size_t groups, const nxdn_puncture* p) {
    nxdn_sent_bits_change change = {0U, 0U, 0U};
    for (size_t i = 0; i < groups * p->sent; i++) {
        change.total += deperm_rel[i];
    }
    uint8_t in[203];
    uint8_t coded[406];
    const size_t n_in = decoded_bits + 4U;
    if (n_in > sizeof(in) || 2U * n_in != groups * p->coded) {
        change.bits = (uint32_t)(groups * p->sent);
        change.weight = change.total;
        return change;
    }
    DSD_MEMSET(in, 0, sizeof(in));
    DSD_MEMSET(coded, 0, sizeof(coded));
    DSD_MEMCPY(in, decoded, decoded_bits);
    nxdn_conv_encode(in, n_in, coded);
    for (size_t group = 0; group < groups; group++) {
        for (size_t i = 0; i < p->coded; i++) {
            if (p->map[i] == NXDN_PUNCTURED) {
                continue;
            }
            const size_t sent = (group * p->sent) + p->map[i];
            if (coded[(group * p->coded) + i] != (deperm[sent] & 1U)) {
                change.bits++;
                change.weight += deperm_rel[sent];
            }
        }
    }
    return change;
}

nxdn_sent_bits_change
nxdn_facch2_sent_bits_changed(const nxdn_facch2_decode* decode, const uint8_t bits[348], const uint8_t reliab[348]) {
    uint8_t deperm[348];
    uint8_t deperm_rel[348];
    for (size_t i = 0; i < 348U; i++) {
        deperm[PERM_12_29[i]] = bits[i];
        deperm_rel[PERM_12_29[i]] = reliab[i];
    }
    return nxdn_sent_bits_changed(decode->trellis, 199U, deperm, deperm_rel, 29U, &k_nxdn_puncture_12_group);
}

nxdn_sent_bits_change
nxdn_facch1_sent_bits_changed(const nxdn_facch1_decode* decode, const uint8_t bits[144], const uint8_t reliab[144]) {
    uint8_t deperm[144];
    uint8_t deperm_rel[144];
    for (size_t i = 0; i < 144U; i++) {
        deperm[PERM_16_9[i]] = bits[i];
        deperm_rel[PERM_16_9[i]] = reliab[i];
    }
    return nxdn_sent_bits_changed(decode->trellis, 92U, deperm, deperm_rel, 48U, &k_nxdn_puncture_16_9);
}

nxdn_sent_bits_change
nxdn_sacch_sent_bits_changed(const nxdn_field_decode* decode, const uint8_t bits[60], const uint8_t reliab[60]) {
    uint8_t deperm[60];
    uint8_t deperm_rel[60];
    for (size_t i = 0; i < 60U; i++) {
        deperm[PERM_12_5[i]] = bits[i];
        deperm_rel[PERM_12_5[i]] = reliab[i];
    }
    return nxdn_sent_bits_changed(decode->trellis, 32U, deperm, deperm_rel, 6U, &k_nxdn_puncture_12_5);
}

static void
nxdn_conv_decode_soft(const uint8_t* depunc, const uint8_t* depunc_rel, size_t depunc_len, uint8_t* m_data,
                      int chainback_bits) {
    CNXDNConvolution_start();
    for (size_t i = 0; i < depunc_len / 2U; i++) {
        const uint8_t s0 = depunc[i * 2U] << 1;
        const uint8_t s1 = depunc[(i * 2U) + 1U] << 1;
        const uint8_t r0 = depunc_rel[i * 2U];
        const uint8_t r1 = depunc_rel[(i * 2U) + 1U];
        CNXDNConvolution_decode_soft(s0, s1, r0, r1);
    }
    CNXDNConvolution_chainback(m_data, chainback_bits);
}

static void
nxdn_hard_fallback_decode(uint8_t* trellis_buf, size_t trellis_size, uint8_t* m_data, size_t m_data_bytes,
                          const uint8_t* depunc, int chainback_bits) {
    DSD_MEMSET(trellis_buf, 0, trellis_size);
    DSD_MEMSET(m_data, 0, m_data_bytes);
    trellis_decode(trellis_buf, depunc, chainback_bits);
    dsd_pack_bits_to_bytes(trellis_buf, trellis_size, m_data, m_data_bytes, m_data_bytes);
}

static void
nxdn_print_last_ran(const dsd_state* state) {
    if (state->nxdn_last_ran != (unsigned int)-1) {
        DSD_FPRINTF(stderr, " RAN %02d ", state->nxdn_last_ran);
    } else {
        DSD_FPRINTF(stderr, "        ");
    }
}

static void
nxdn_print_colored_last_ran(const dsd_state* state) {
    DSD_FPRINTF(stderr, "%s", KCYN);
    nxdn_print_last_ran(state);
    DSD_FPRINTF(stderr, "%s", KNRM);
}

static void
nxdn_print_crc_error_colored(void) {
    DSD_FPRINTF(stderr, "%s", KRED);
    DSD_FPRINTF(stderr, " (CRC ERR)");
    DSD_FPRINTF(stderr, "%s", KNRM);
}

static void
nxdn_print_sacch_payload(const dsd_opts* opts, const char* label, const uint8_t* m_data, uint8_t crc, uint8_t check) {
    if (opts->payload != 1) {
        return;
    }

    DSD_FPRINTF(stderr, "\n%s", label);
    for (int i = 0; i < 4; i++) {
        DSD_FPRINTF(stderr, "[%02X]", m_data[i]);
    }
    if (crc != check) {
        nxdn_print_crc_error_colored();
    }
}

static void
nxdn_reset_sacch_segments(dsd_state* state) {
    DSD_MEMSET(state->nxdn_sacch_frame_segment, 1, sizeof(state->nxdn_sacch_frame_segment));
    DSD_MEMSET(state->nxdn_sacch_frame_segcrc, 1, sizeof(state->nxdn_sacch_frame_segcrc));
}

static void
nxdn_handle_sacch_non_superframe(dsd_opts* opts, dsd_state* state, const uint8_t* trellis_buf, const uint8_t* m_data,
                                 uint8_t crc, uint8_t check) {
    nxdn_print_last_ran(state);

    uint8_t nsf_sacch[26];
    DSD_MEMSET(nsf_sacch, 0, sizeof(nsf_sacch));
    DSD_MEMCPY(nsf_sacch, trellis_buf + 8, 24U);

    /* The frame's register reloads from the key at its non-superframe SACCH, whatever its check said; another
       channel's frame (dsd_state::nxdn_frame_foreign) reloads nothing: the register is the followed call's. */
    if (!state->nxdn_frame_foreign) {
        nxdn_reset_payload_seed_if_forced(state);
    }
    const int sacch_crc_ok = (crc == check);
    if (sacch_crc_ok) {
        nxdn_confirm_note_evidence(state, NXDN_EVIDENCE_WEAK);
        if (nxdn_confirm_is_confirmed(state) && !state->nxdn_frame_foreign) {
            state->nxdn_last_ran = nxdn_ran_from_trellis(trellis_buf);
            state->nxdn_last_ran_stand_in = 0U;
            nxdn_note_received_ran(state, nxdn_ran_from_trellis(trellis_buf));
        }
        state->nxdn_part_of_frame = 3;
        DSD_FPRINTF(stderr, "PF 1/1");
        NXDN_Elements_Content_decode(opts, state, nsf_sacch, sizeof(nsf_sacch));
    } else {
        state->nxdn_part_of_frame = 0;
        DSD_FPRINTF(stderr, "PF X/1");
        DSD_FPRINTF(stderr, " IDLE");
    }

    nxdn_print_sacch_payload(opts, " SACCH NSF ", m_data, crc, check);
    nxdn_reset_sacch_segments(state);
}

/*
 * A superframe SACCH segment of another channel's control traffic (dsd_state::nxdn_frame_foreign): its check says that
 * channel is heard, and nothing of it enters the superframe being assembled, which it breaks
 * (nxdn_sacch_break_superframe()), as every frame classified foreign does (nxdn_frame_commit_classification()): the
 * followed channel's segments before it and after it belong to no one superframe with it. The rule holds for a
 * segment the public entry point (nxdn_deperm_sacch_soft()) decodes outside any frame too.
 */
static void
nxdn_handle_sacch_superframe_foreign(dsd_state* state, int part_of_frame, uint8_t crc, uint8_t check) {
    nxdn_sacch_break_superframe(state);
    if (crc == check) {
        nxdn_confirm_note_evidence(state, NXDN_EVIDENCE_WEAK);
    }
    DSD_FPRINTF(stderr, "PF %d/4", part_of_frame + 1);
}

/* Returns the superframe position + 1 a CRC-verified segment gives its frame (nxdn_channel_result::seed_part), else 0. */
static uint8_t
nxdn_handle_sacch_superframe(dsd_opts* opts, dsd_state* state, const uint8_t* trellis_buf, const uint8_t* m_data,
                             uint8_t crc, uint8_t check) {
    const uint8_t sf = (trellis_buf[0] << 1) | trellis_buf[1];
    const int part_of_frame = nxdn_sacch_part_of_frame(sf);
    uint8_t seed_part = 0U;
    if (state->nxdn_frame_foreign) {
        nxdn_handle_sacch_superframe_foreign(state, part_of_frame, crc, check);
        return 0U;
    }
    const int valid_sequence =
        nxdn_sacch_segment_sequence_is_valid((uint8_t)(crc == check), state->nxdn_part_of_frame, part_of_frame);

    if (!valid_sequence) {
        nxdn_reset_sacch_segments(state);
    }

    state->nxdn_part_of_frame = part_of_frame;
    nxdn_print_colored_last_ran(state);
    if (valid_sequence) {
        DSD_FPRINTF(stderr, "PF %d/4", part_of_frame + 1);
    } else {
        DSD_FPRINTF(stderr, "PF X/4");
    }
    if (crc == check) {
        /* Only a verified segment places the register, and only once, by the frame (nxdn_frame()), after its
           signalling chose the cipher and key: a VCALL this segment completes may select Scramble or its key. A failed
           segment places nothing, and the register runs on. */
        seed_part = (uint8_t)(part_of_frame + 1);
        nxdn_confirm_note_evidence(state, NXDN_EVIDENCE_WEAK);
        if (nxdn_confirm_is_confirmed(state)) {
            const int ran = nxdn_ran_from_trellis(trellis_buf);
            state->nxdn_ran = state->nxdn_last_ran = ran;
            state->nxdn_last_ran_stand_in = 0U;
            nxdn_note_received_ran(state, ran);
        }
        state->nxdn_sf = sf;
        state->nxdn_part_of_frame = part_of_frame;
        state->nxdn_sacch_frame_segcrc[part_of_frame] = 0;
    } else {
        state->nxdn_sacch_frame_segcrc[part_of_frame] = 1;
    }

    for (int i = 0; i < 18; i++) {
        state->nxdn_sacch_frame_segment[part_of_frame][i] = trellis_buf[i + 8];
    }

    if (part_of_frame == 3) {
        NXDN_SACCH_Full_decode(opts, state);
    }

    if (opts->payload == 1) {
        DSD_FPRINTF(stderr, "\n SACCH SF Segment #%d ", part_of_frame + 1);
        for (int i = 0; i < 4; i++) {
            DSD_FPRINTF(stderr, "[%02X]", m_data[i]);
        }
        if (crc != check) {
            DSD_FPRINTF(stderr, " CRC ERR - %02X %02X", crc, check);
        }
    }
    return seed_part;
}

nxdn_channel_result
nxdn_handle_sacch(dsd_opts* opts, dsd_state* state, const uint8_t* trellis_buf, const uint8_t* m_data, uint8_t crc,
                  uint8_t check) {
    nxdn_channel_result result = {0};
    if (crc != check) {
        nxdn_reset_sacch_segments(state);
    }

    if (state->nxdn_sacch_non_superframe == 1) {
        nxdn_handle_sacch_non_superframe(opts, state, trellis_buf, m_data, crc, check);
    } else if (state->nxdn_sacch_non_superframe == 0) {
        result.seed_part = nxdn_handle_sacch_superframe(opts, state, trellis_buf, m_data, crc, check);
    }
    return result;
}

static void
nxdn_print_pich_tch_name(uint8_t lich) {
    if (lich == 0x08U) {
        DSD_FPRINTF(stderr, " PICH Payload ");
    } else {
        DSD_FPRINTF(stderr, " TCH Payload ");
    }
}

static void
nxdn_print_dcr_source_target(uint16_t source, uint16_t target, uint8_t gi) {
    DSD_FPRINTF(stderr, "\n ");
    DSD_FPRINTF(stderr, "Source: %d; Target: %d; ", source, target);
    DSD_FPRINTF(stderr, "%s; ", gi ? "Private" : "Group");
}

static void
nxdn_handle_dcr_csm_alias(const dsd_opts* opts, dsd_state* state, const uint8_t* trellis_buf) {
    char csm_alias[32];
    DSD_MEMSET(csm_alias, 0, sizeof(csm_alias));

    if (nxdn_dcr_decode_csm_alias(trellis_buf, csm_alias, sizeof(csm_alias))) {
        DSD_FPRINTF(stderr, "\n Call Sign Memory: %s; ", csm_alias + 4);
        DSD_SNPRINTF(state->generic_talker_alias[0], sizeof(state->generic_talker_alias[0]), "%s", csm_alias);
        state->generic_talker_alias_epoch[0] = 0U; /* not bound to a call (P25 keeps only its own) */
        // The display takes the call sign either way; the history row only through the open call, since
        // a CSM decoded ahead of the SACCH2 SB0 observation has no row of its own yet.
        char row_alias[sizeof(csm_alias) + 2U];
        DSD_SNPRINTF(row_alias, sizeof(row_alias), "%s; ", csm_alias);
        (void)dsd_event_set_open_call_detail(state, 0U, DSD_SYNC_NXDN_POS, DSD_EVENT_DETAIL_ALIAS, row_alias);
    } else if (opts->payload == 1) {
        DSD_FPRINTF(stderr, "\n Call Sign Memory: decode error; ");
    }
}

static void
nxdn_handle_dcr_opcode_payload(const uint8_t* trellis_buf, uint8_t opcode, uint8_t gi, uint16_t source,
                               uint16_t target) {
    if (opcode == 0x0FU) {
        nxdn_print_dcr_source_target(source, target, gi);
        DSD_FPRINTF(stderr, "Data Preamble; ");
        const uint8_t countdown = (uint8_t)convert_bits_into_output(&trellis_buf[64], 8);
        DSD_FPRINTF(stderr, "Countdown: %d; ", countdown);
    }

    if (opcode == 0x32U) {
        nxdn_print_dcr_source_target(source, target, gi);
        DSD_FPRINTF(stderr, "Precoded Message; ");
        const uint8_t idx = (uint8_t)convert_bits_into_output(&trellis_buf[64], 8);
        DSD_FPRINTF(stderr, "Index#: %d;", idx);
    }
}

static void
nxdn_handle_pich_tch_crc_ok(const dsd_opts* opts, dsd_state* state, const uint8_t* trellis_buf, uint8_t lich) {
    const uint8_t opcode = (uint8_t)convert_bits_into_output(&trellis_buf[0], 8);
    const uint8_t gi = trellis_buf[16];
    const uint16_t source = (uint16_t)convert_bits_into_output(&trellis_buf[24], 16);
    const uint16_t target = (uint16_t)convert_bits_into_output(&trellis_buf[40], 16);
    const int is_dcr_sb0 = (lich == 0x08U) && nxdn_dcr_is_sb0_message_type(state->nxdn_dcr_sf_message_type);

    if (is_dcr_sb0) {
        nxdn_handle_dcr_csm_alias(opts, state, trellis_buf);
    } else {
        nxdn_handle_dcr_opcode_payload(trellis_buf, opcode, gi, source, target);
    }
}

static void
nxdn_print_pich_tch_crc_error(uint8_t lich) {
    DSD_FPRINTF(stderr, "\n ");
    DSD_FPRINTF(stderr, "%s", KRED);
    DSD_FPRINTF(stderr, "%s", (lich == 0x08U) ? "PICH (CRC ERR)" : "TCH (CRC ERR)");
    DSD_FPRINTF(stderr, "%s", KNRM);
}

static void
nxdn_print_pich_tch_payload(const dsd_opts* opts, const uint8_t* m_data, uint16_t crc, uint16_t check, uint8_t lich) {
    if (opts->payload != 1) {
        return;
    }

    DSD_FPRINTF(stderr, "\n");
    nxdn_print_pich_tch_name(lich);
    for (int i = 0; i < 12; i++) {
        DSD_FPRINTF(stderr, "[%02X]", m_data[i]);
    }
    if (crc != check) {
        nxdn_print_crc_error_colored();
    }
}

void
nxdn_handle_pich_tch(const dsd_opts* opts, dsd_state* state, const uint8_t* trellis_buf, const uint8_t* m_data,
                     uint16_t crc, uint16_t check, uint8_t lich) {
    if (crc == check) {
        nxdn_confirm_note_evidence(state, NXDN_EVIDENCE_STRONG);
        nxdn_handle_pich_tch_crc_ok(opts, state, trellis_buf, lich);
    } else if (opts->payload == 0) {
        nxdn_print_pich_tch_crc_error(lich);
    }

    nxdn_print_pich_tch_payload(opts, m_data, crc, check, lich);
}

static void
nxdn_print_facch2_udch_name(uint8_t type) {
    if (type == 0) {
        DSD_FPRINTF(stderr, " UDCH");
    }
    if (type == 1) {
        DSD_FPRINTF(stderr, " FACCH2");
    }
}

// A raw dump, like every payload dump, only with the payload option (-Z): a data call's bytes, and their ASCII form,
// can be a position (NMEA or a GPS report), which the default output and the diagnostics log never show.
static void
nxdn_print_udch_data(const dsd_opts* opts, const uint8_t* m_data) {
    if (opts->payload != 1) {
        return;
    }
    DSD_FPRINTF(stderr, "\n UDCH Data: ");
    for (int i = 0; i < 24; i++) {
        DSD_FPRINTF(stderr, "%02X", m_data[i]);
    }

    DSD_FPRINTF(stderr, "\n UDCH Data: ASCII - ");
    for (int i = 0; i < 24; i++) {
        if (m_data[i] <= 0x7E && m_data[i] >= 0x20) {
            DSD_FPRINTF(stderr, "%c", m_data[i]);
        } else {
            DSD_FPRINTF(stderr, " ");
        }
    }
}

static void
nxdn_print_facch2_udch_payload(const dsd_opts* opts, const uint8_t* m_data, uint16_t crc, uint16_t check,
                               uint8_t type) {
    if (opts->payload != 1) {
        return;
    }

    DSD_FPRINTF(stderr, "\n");
    nxdn_print_facch2_udch_name(type);
    DSD_FPRINTF(stderr, " Payload\n  ");
    for (int i = 0; i < 26; i++) {
        if (i == 13) {
            DSD_FPRINTF(stderr, "\n  ");
        }
        DSD_FPRINTF(stderr, "[%02X]", m_data[i]);
    }
    if (crc != check) {
        nxdn_print_crc_error_colored();
    }
}

void
nxdn_handle_facch2_udch(dsd_opts* opts, dsd_state* state, const uint8_t* trellis_buf, const uint8_t* m_data,
                        uint16_t crc, uint16_t check, uint8_t type) {
    const uint8_t sf = (trellis_buf[0] << 1) | trellis_buf[1];
    const int ran = nxdn_ran_from_trellis(trellis_buf);

    if (crc == check) {
        nxdn_confirm_note_evidence(state, NXDN_EVIDENCE_STRONG);
        if (!state->nxdn_frame_foreign) {
            state->nxdn_last_ran = (unsigned int)ran;
            state->nxdn_last_ran_stand_in = 0U;
            nxdn_note_received_ran(state, ran);
        }
        nxdn_print_last_ran(state);
        state->nxdn_part_of_frame = 3 - sf;
    } else {
        DSD_FPRINTF(stderr, "        ");
        state->nxdn_part_of_frame = 0;
        /* A data call's header or block may be what failed: what follows is no longer the bound header's assembly
           (issue #800 B6). */
        nxdn_data_call_drop_header(state);
    }

    DSD_FPRINTF(stderr, "%s", KYEL);
    nxdn_print_facch2_udch_name(type);
    DSD_FPRINTF(stderr, "%s", KNRM);

    uint8_t f2u_message_buffer[400];
    DSD_MEMSET(f2u_message_buffer, 0, sizeof(f2u_message_buffer));
    for (int i = 0; i < 199 - 8 - 15; i++) {
        f2u_message_buffer[i] = trellis_buf[i + 8];
    }

    if (crc == check) {
        state->data_header_format[0] = 1;
        NXDN_Elements_Content_decode(opts, state, f2u_message_buffer, (size_t)(199 - 8 - 15));
    }
    if (type == 0 && crc == check) {
        nxdn_print_udch_data(opts, m_data);
    }

    nxdn_print_facch2_udch_payload(opts, m_data, crc, check, type);
}

static int cac_fail = 0;

static void
nxdn_reset_after_cac_fail(const dsd_opts* opts, dsd_state* state) {
    state->synctype = DSD_SYNC_P25P1_POS;
    state->lastsynctype = DSD_SYNC_NONE;
    state->carrier = 0;
    /* Only a control channel carries a CAC, so the push holds a trunked receiver on its control channel through a run
       of failed ones. A conventional -Y row has no control channel to hold: CACs that all failed their CRC are noise
       there, and pushing the clock the -Y step reads would keep the scan on the row (issue #834). */
    if (!(opts->scanner_mode == 1 && opts->trunk_enable != 1)) {
        state->last_cc_sync_time = dsd_decode_time() + 2;
    }
    cac_fail = 0;

    state->center = 0.0f;
    state->jitter = -1;
    state->synctype = DSD_SYNC_NONE;
    state->min = -4.0f;
    state->max = 4.0f;
    state->lmid = 0.0f;
    state->umid = 0.0f;
    state->minref = -3.2f;
    state->maxref = 3.2f;
    state->lastsample = 0.0f;
    for (int i = 0; i < 128; i++) {
        state->sbuf[i] = 0.0f;
    }
    state->sidx = 0;
    for (int i = 0; i < 1024; i++) {
        state->maxbuf[i] = 4.0f;
    }
    for (int i = 0; i < 1024; i++) {
        state->minbuf[i] = -4.0f;
    }
    state->midx = 0;
    dsd_state_invalidate_minmax_sums(state);
    state->symbolcnt = 0;
    /* What the sync join rules remembered, the NXDN96 lock and hits and the M17 join words, was stamped on the count
       just reset: hits from before it would pair with hits after it at a false distance. */
    dsd_state_forget_sync_join_histories(state);
    state->dibit_buf_p = state->dibit_buf + 200;
    DSD_MEMSET(state->dibit_buf, 0, sizeof(int) * 200);
    state->offset = 0;

    /* The packet data buffer, and with it the DCR SACCH2 parts it holds (nxdn_data_call_clear_assembly()). */
    nxdn_data_call_clear_assembly(state);
    state->data_header_blocks[0] = 0; /* NXDN's Block Count field: one block */
    state->data_header_padding[0] = 0;
    state->data_header_format[0] = 0;
    state->data_header_valid[0] = 0;
    state->payload_algid = 0;
    state->payload_keyid = 0;
    state->payload_mi = 0;
    DSD_MEMSET(state->aes_ivR, 0, sizeof(state->aes_ivR));
}

static void
nxdn_update_cac_fail_state(const dsd_opts* opts, dsd_state* state, uint16_t crc) {
    if (crc != 0) {
        nxdn_print_crc_error_colored();
        cac_fail++;
    } else {
        cac_fail = 0;
    }

    if (cac_fail > 10) {
        nxdn_reset_after_cac_fail(opts, state);
    }
}

static void
nxdn_print_cac_payload(const dsd_opts* opts, const uint8_t* m_data) {
    if (opts->payload != 1) {
        return;
    }

    DSD_FPRINTF(stderr, "\n");
    DSD_FPRINTF(stderr, " CAC Payload\n  ");
    for (int i = 0; i < 22; i++) {
        DSD_FPRINTF(stderr, "[%02X]", m_data[i]);
        if (i == 10) {
            DSD_FPRINTF(stderr, "\n  ");
        }
    }
}

void
nxdn_handle_cac(dsd_opts* opts, dsd_state* state, const uint8_t* trellis_buf, const uint8_t* m_data, uint16_t crc) {
    uint8_t cac_message_buffer[147];
    DSD_MEMSET(cac_message_buffer, 0, sizeof(cac_message_buffer));
    for (int i = 0; i < 147; i++) {
        cac_message_buffer[i] = trellis_buf[i + 8];
    }

    nxdn_print_last_ran(state);
    /* A CAC heard while the receiver follows a call elsewhere than this site's control channel is another control
       channel's on the followed frequency: decided before anything below confirms, names or follows from it. */
    const uint8_t was_foreign = state->nxdn_frame_foreign;
    if (dsd_nxdn_control_heard_is_foreign(opts, state)) {
        state->nxdn_frame_foreign = 1U;
    }
    if (crc == 0) {
        nxdn_confirm_note_evidence(state, NXDN_EVIDENCE_STRONG);
        state->data_header_format[0] = 2;
    }
    if (crc == 0 && !state->nxdn_frame_foreign) {
        /* Only an outbound control channel carries a CAC: this one names the control channel, before its elements
           (a grant among them) are decoded, and in the received identity before anything here can tune away from
           this carrier. */
        nxdn_note_received_ran(state, nxdn_ran_from_trellis(trellis_buf));
        dsd_rxid_note_cc_freq(state, DSD_RXID_FAMILY_NXDN, dsd_opts_tuned_freq_hz(opts));
        // Only a Type-C system has a control channel: from now on a composite one's frames read as Type-C.
        dsd_nxdn_note_type_c(state);
        nxdn_cc_hunt_note_control(opts, state);
        state->nxdn_last_ran = nxdn_ran_from_trellis(trellis_buf);
        state->nxdn_last_ran_stand_in = 0U;
    }

    DSD_FPRINTF(stderr, "%s", KYEL);
    DSD_FPRINTF(stderr, " CAC");
    DSD_FPRINTF(stderr, "%s", KNRM);
    nxdn_update_cac_fail_state(opts, state, crc);

    if (crc == 0 && convert_bits_into_output(&cac_message_buffer[2], 6) == 0x03U) {
        /* A control channel's 0x03 answers a call's connection (TS 1-A §6.4.5); a traffic channel's is the VCALL_IV. */
        DSD_FPRINTF(stderr, "%s VCALL_CONN_RESP%s", KYEL, KNRM);
    } else if (crc == 0) {
        NXDN_Elements_Content_decode(opts, state, cac_message_buffer, sizeof(cac_message_buffer));
    } else {
        /* A CAC carries data call headers and blocks: the failed one may have been a header that replaced the bound
           one, so no payload may assemble under the old one (issue #800 B6). */
        nxdn_data_call_drop_header(state);
    }
    state->nxdn_frame_foreign = was_foreign;
    nxdn_print_cac_payload(opts, m_data);
    rotate_symbol_out_file(opts, state);
}

struct nxdn_sacch2_fields {
    uint8_t sf_fb;
    uint8_t sf_num;
    uint8_t sf_mes;
    uint8_t sf_pof;
    uint8_t crc;
    uint8_t check;
};

static int
nxdn_sacch2_crc_ok(const struct nxdn_sacch2_fields* fields) {
    return fields->crc == fields->check;
}

static struct nxdn_sacch2_fields
nxdn_sacch2_fields_from_trellis(const uint8_t* trellis_buf, uint8_t crc, uint8_t check) {
    struct nxdn_sacch2_fields fields;
    fields.sf_fb = trellis_buf[0];
    fields.sf_num = (uint8_t)convert_bits_into_output(trellis_buf + 1, 2U);
    fields.sf_mes = (uint8_t)convert_bits_into_output(trellis_buf + 3, 5U);
    fields.sf_pof = 3U - fields.sf_num;
    fields.crc = crc;
    fields.check = check;
    return fields;
}

static void
nxdn_print_sacch2_message_label(uint8_t sf_mes) {
    if (sf_mes == 0x01) {
        DSD_FPRINTF(stderr, "Call; ");
    } else if (sf_mes == 0x02) {
        DSD_FPRINTF(stderr, "PDU;  ");
    } else if (sf_mes == 0x1E) {
        DSD_FPRINTF(stderr, "End;  ");
    } else if (sf_mes == 0x00) {
        DSD_FPRINTF(stderr, "Idle; ");
    } else {
        DSD_FPRINTF(stderr, "Res: %02X; ", sf_mes);
    }
}

static void
nxdn_print_sacch2_header(dsd_state* state, const struct nxdn_sacch2_fields* fields) {
    state->nxdn_dcr_sf_message_type = 0xFFU;
    if (!nxdn_sacch2_crc_ok(fields)) {
        DSD_FPRINTF(stderr, "%s", KRED);
        DSD_FPRINTF(stderr, "SACCH (CRC ERR)");
        DSD_FPRINTF(stderr, "%s", KNRM);
        return;
    }

    state->nxdn_dcr_sf_message_type = fields->sf_mes;
    if (fields->sf_fb && fields->sf_pof) {
        DSD_FPRINTF(stderr, "PF: %d/1; ", fields->sf_num + 1);
    } else {
        DSD_FPRINTF(stderr, "PF: %d/4; ", fields->sf_pof + 1);
    }
    nxdn_print_sacch2_message_label(fields->sf_mes);
}

static uint8_t
nxdn_update_sacch2_segment_crc(dsd_state* state, const struct nxdn_sacch2_fields* fields) {
    state->nxdn_sacch_frame_segcrc[fields->sf_num] = nxdn_sacch2_crc_ok(fields) ? 0 : 1;

    uint8_t crc_sf_check = 0;
    for (int i = 0; i < 4; i++) {
        crc_sf_check += state->nxdn_sacch_frame_segcrc[i];
    }
    return crc_sf_check;
}

static void
nxdn_store_sacch2_frame(dsd_state* state, const uint8_t* trellis_buf, const struct nxdn_sacch2_fields* fields) {
    const int sf_size = 18;
    const int bf_idx = 8;
    const int sf_idx = sf_size * fields->sf_pof;

    if (fields->sf_fb && fields->sf_pof) {
        DSD_MEMCPY(state->dmr_pdu_sf[0], trellis_buf + bf_idx, (size_t)sf_size * sizeof(uint8_t));
    } else {
        DSD_MEMCPY(state->dmr_pdu_sf[0] + sf_idx, trellis_buf + bf_idx, (size_t)sf_size * sizeof(uint8_t));
    }
}

/* A DCR call names no key ID (key ID 0 is none, never keyring entry 0): it decodes with the working key, which no
   selection loaded, and its own SACCH-2 reports it so at once. @p available: whether that key is there (-1: not known,
   or no key to report, as for a clear call). */
static void
nxdn_note_dcr_working_key(dsd_state* state, int available) {
    dsd_call_snapshot call;
    if (dsd_call_state_get(state, 0U, &call) > 0) {
        (void)dsd_call_state_note_key_selection(state, 0U, DSD_SYNC_NXDN_POS, call.epoch, DSD_CALL_KEY_DIRECT, 0, -1,
                                                available, 0);
    }
}

/* The live epoch a Call message's first checked segment has just named "JPN DCR", the DCR call now though it was not
   before, keeps none of what a numbered call's messages published on it (VCALLs naming no party continue an unnamed
   epoch, issue #903): its class, service metadata, crypto classification, audio permission, ALG ID, key ID, MI and
   received fields are forgotten (dsd_call_state_forget_call_description()), and its key is the DCR call's working key,
   before the event layer sees the DCR call. The cipher the decoder applies stays: the hysteresis carries it, as on
   main. The complete Call message publishes the DCR call's own crypto (nxdn_publish_sacch2_crypto()). */
static void
nxdn_withdraw_inherited_description(dsd_state* state) {
    (void)dsd_call_state_forget_call_description(state, 0U, DSD_SYNC_NXDN_POS);
    nxdn_note_dcr_working_key(state, -1);
}

/* The transmission of the DCR call slot 0 holds, active or ended (dsd_call_snapshot_transmission()), else 0. */
static uint64_t
nxdn_dcr_call_transmission(const dsd_state* state) {
    dsd_call_snapshot call;
    if (dsd_call_state_get(state, 0U, &call) <= 0 || !DSD_SYNC_IS_NXDN(call.protocol)
        || !dsd_call_is_nxdn_dcr(call.protocol, call.ota_target_id, call.target_text)) {
        return 0U;
    }
    return dsd_call_snapshot_transmission(&call);
}

static void
nxdn_update_sacch2_identity_state(const dsd_opts* opts, dsd_state* state, const struct nxdn_sacch2_fields* fields) {
    if (fields->sf_fb && state->M == 1) {
        state->nxdn_payload_mi = 0;
        state->nxdn_iv_on_air = 0U; /* the register reloads from the key: no IV held */
    }
    if (!nxdn_sacch2_crc_ok(fields)) {
        return;
    }
    nxdn_confirm_note_evidence(state, NXDN_EVIDENCE_WEAK);
    if (!nxdn_confirm_is_confirmed(state)) {
        return;
    }

    /* DCR carries no RAN: the 7 stands in for one so the terminal and the event line show something, and is never
     * read as an access code (issue #575). */
    state->nxdn_last_ran = 7;
    state->nxdn_last_ran_stand_in = 1U;
    if (nxdn_dcr_is_sb0_message_type(fields->sf_mes)) {
        /* Call traffic decoded, but DCR names no group or radio this decoder reads: no numeric target or source,
         * never a made-up one, and the text identity "JPN DCR", which names the call as a callsign does and tells it
         * apart from a named NXDN call (issue #903). */
        dsd_call_observation observation = {
            .protocol = DSD_SYNC_NXDN_POS,
            .slot = 0U,
            .kind = DSD_CALL_KIND_VOICE,
        };
        DSD_SNPRINTF(observation.target_text, sizeof(observation.target_text), "%s", DSD_CALL_NXDN_DCR_TARGET_TEXT);
        /* The DCR call this segment continues, or reopens after a sync loss (the same transmission), keeps its own
           crypto; only an epoch newly named the DCR call is withdrawn from what it held before. */
        const uint64_t dcr_before = nxdn_dcr_call_transmission(state);
        (void)dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_CONTINUE);
        if (nxdn_live_call_is_dcr(state) && nxdn_dcr_call_transmission(state) != dcr_before) {
            nxdn_withdraw_inherited_description(state);
        }
        dsd_event_sync_slot((dsd_opts*)opts, state, 0U);
        dsd_call_snapshot call;
        if (dsd_call_state_get(state, 0U, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE) {
            (void)dsd_event_enrich_alias(state, 0U, DSD_SYNC_NXDN_POS, call.epoch, "JPN DCR");
        }
    } else if (fields->sf_mes == 0x1EU) {
        // Release signaling decoded over the air: positive end evidence, distinguishable from an
        // engine retune, so the event layer can keep an audible identity-less epoch it closed.
        if (nxdn_live_call_is_dcr(state)) {
            nxdn_note_voice_end(state); /* another transmission's voice frame reads so when its LICH is misread */
        }
        (void)nxdn_end_live_call(opts, state, DSD_CALL_END_TERMINATOR);
        dsd_nxdn_session_end(state);
    }
    if (fields->sf_fb) {
        state->nxdn_payload_mi = 0;
        state->nxdn_iv_on_air = 0U; /* the register reloads from the key: no IV held */
    }
}

/* How the decoder stands toward a DCR Call whose own cipher field is @p ota_cipher: a clear field is published clear
   and a reserved one unknown, as on main; a scrambler field by the cipher the decoder applies, which the hysteresis
   may still hold at an earlier call's (issue #903), and its key (dsd_nxdn_voice_crypto_class(), the vocoder's rule). */
static dsd_call_crypto_state
nxdn_dcr_crypto_class(const dsd_state* state, uint8_t ota_cipher) {
    if (ota_cipher == 0U) {
        return DSD_CALL_CRYPTO_CLEAR;
    }
    if (ota_cipher != 1U) {
        return DSD_CALL_CRYPTO_UNKNOWN;
    }
    switch (dsd_nxdn_voice_crypto_class(state)) {
        case DSD_VOICE_CRYPTO_CLEAR: return DSD_CALL_CRYPTO_CLEAR;
        case DSD_VOICE_CRYPTO_DECRYPTABLE: return DSD_CALL_CRYPTO_DECRYPTABLE;
        case DSD_VOICE_CRYPTO_UNDECRYPTABLE: return DSD_CALL_CRYPTO_ENCRYPTED_PENDING;
    }
    return DSD_CALL_CRYPTO_UNKNOWN;
}

/* Whether a DCR call's working key is there, by the cipher applied, as its classification is (nxdn_dcr_crypto_class()):
   available when it decrypts, missing when it is pending, else -1 (no key to report, as for a clear call). */
static int
nxdn_dcr_key_available(dsd_call_crypto_state classification) {
    if (classification == DSD_CALL_CRYPTO_DECRYPTABLE) {
        return 1;
    }
    return classification == DSD_CALL_CRYPTO_ENCRYPTED_PENDING ? 0 : -1;
}

/* A Call message's crypto carries only the DCR call's own content (issue #903): its own cipher field as the ALG ID, no
   key ID, no MI (DCR carries no IV, and the working register a scrambled call loads from the key is never one), and its
   own key selection, the working key. A received ALG or key ID that a numbered call's message (a VCALL naming no party)
   left on the epoch before the DCR call took it over is withdrawn. The classification and audio permission describe
   the decoder (nxdn_dcr_crypto_class()). */
static void
nxdn_publish_sacch2_crypto(const dsd_opts* opts, dsd_state* state, uint8_t message_type, uint8_t ota_cipher) {
    if (!nxdn_dcr_is_sb0_message_type(message_type) || !nxdn_live_call_is_nxdn(state)) {
        return;
    }
    const dsd_call_crypto_state classification = nxdn_dcr_crypto_class(state, ota_cipher);
    const dsd_call_crypto_update crypto = {
        .classification = classification,
        .algid = ota_cipher,
        .kid = 0U,
        .mi = 0U,
        .audio_permitted =
            (uint8_t)(classification == DSD_CALL_CRYPTO_CLEAR || classification == DSD_CALL_CRYPTO_DECRYPTABLE),
        .contradicted = (uint8_t)(DSD_CALL_CRYPTO_RX_ALG | DSD_CALL_CRYPTO_RX_KID),
        /* The CRC-checked SACCH-2's own cipher field, not the applied (held) cipher. */
        .enc_observed = ota_cipher == 0U   ? DSD_CALL_ENC_OBSERVED_CLEAR
                        : ota_cipher == 1U ? DSD_CALL_ENC_OBSERVED_ENCRYPTED
                                           : DSD_CALL_ENC_OBSERVED_NONE,
    };
    if (dsd_call_state_update_crypto(state, 0U, DSD_SYNC_NXDN_POS, &crypto) > 0) {
        if (ota_cipher <= 1U) {
            nxdn_note_dcr_working_key(state, nxdn_dcr_key_available(classification));
        }
        dsd_event_sync_slot((dsd_opts*)opts, state, 0U);
    }
}

/* The complete message's cipher field, printed; a scrambler is observed when the message @p acts. */
static void
nxdn_sacch2_note_cipher(const dsd_opts* opts, dsd_state* state, uint8_t cipher, int acts) {
    if (cipher == 0x01) {
        DSD_FPRINTF(stderr, "Scrambler; ");
        // A single CRC-accepted SACCH-2 must not flip the classification the VCALLs
        // established: hold a contradicting observation until it repeats.
        if (acts) {
            /* A DCR SACCH-2 names no key ID, so once its scrambler is the cipher applied the key ID applied is none. */
            state->nxdn_cipher_type = nxdn_cipher_observe_keyed(state, 1U, 0U, 0);
        }
        if (dsd_key_scalar_present(state, 0)) {
            char key_text[24];
            DSD_FPRINTF(stderr, "Key: %s; ",
                        dsd_secret_format_decimal(key_text, sizeof key_text, opts->show_keys, state->R, 0U));
        }
    } else if (cipher != 0x00) {
        DSD_FPRINTF(stderr, "Reserved Comms: %d; ", cipher);
    }
}

static void
nxdn_print_sacch2_complete_message(const dsd_opts* opts, dsd_state* state, const struct nxdn_sacch2_fields* fields,
                                   uint8_t crc_sf_check) {
    const int single_frame_ok = fields->sf_fb && fields->sf_pof && nxdn_sacch2_crc_ok(fields);
    /* Parts 3, 2, 1 and 0, each checked, on consecutive frames and in order (nxdn_dcr_note_part()). */
    const int multi_frame_ok = fields->sf_num == 0 && crc_sf_check == 0 && nxdn_dcr_message_complete(state);
    if (!single_frame_ok && !multi_frame_ok) {
        return;
    }

    const uint8_t cipher = (uint8_t)convert_bits_into_output(state->dmr_pdu_sf[0], 2U);
    const uint16_t user_code = (uint16_t)convert_bits_into_output(state->dmr_pdu_sf[0] + 2, 9U);
    /* A single-frame message rests on one 7-bit CRC, which noise passes one time in 128: printed, and acted on only
       once the transmission is confirmed (nxdn_update_sacch2_identity_state() noted this frame's check). */
    const int acts = nxdn_confirm_is_confirmed(state);
    DSD_FPRINTF(stderr, "UC: %03d; ", user_code);
    nxdn_sacch2_note_cipher(opts, state, cipher, acts);

    if (acts) {
        state->dmr_encL = (state->nxdn_cipher_type != 0 && !dsd_key_scalar_present(state, 0)) ? 1 : 0;
        nxdn_publish_sacch2_crypto(opts, state, fields->sf_mes, cipher);
    }
    const uint8_t mfid = (uint8_t)convert_bits_into_output(state->dmr_pdu_sf[0] + 11, 7U);
    if (mfid != 0) {
        DSD_FPRINTF(stderr, "MFID: %02X; ", mfid);
    }
    if (fields->sf_fb == 0 && fields->sf_num == 0) {
        const unsigned long long mes_hex = (unsigned long long)convert_bits_into_output(state->dmr_pdu_sf[0] + 18, 54);
        DSD_FPRINTF(stderr, "\n");
        DSD_FPRINTF(stderr, " Message: %014llX; ", mes_hex);
    }
}

static void
nxdn_print_sacch2_payload(const dsd_opts* opts, const dsd_state* state, const struct nxdn_sacch2_fields* fields,
                          const uint8_t* m_data) {
    if (opts->payload != 1) {
        return;
    }

    DSD_FPRINTF(stderr, "\n DCR SACCH ");
    for (int i = 0; i < 4; i++) {
        DSD_FPRINTF(stderr, "[%02X]", m_data[i]);
    }
    if (fields->sf_num == 0) {
        DSD_FPRINTF(stderr, "\n DCR SFULL ");
        for (int i = 0; i < 9; i++) {
            DSD_FPRINTF(stderr, "[%02X]",
                        (uint8_t)convert_bits_into_output(state->dmr_pdu_sf[0] + ((size_t)i * 8U), 8U));
        }
    }
}

static void
nxdn_reset_sacch2_if_done(dsd_state* state, const struct nxdn_sacch2_fields* fields) {
    if (fields->sf_num != 0) {
        return;
    }

    DSD_MEMSET(state->dmr_pdu_sf[0], 0, sizeof(state->dmr_pdu_sf[0]));
    DSD_MEMSET(state->nxdn_sacch_frame_segment, 1, sizeof(state->nxdn_sacch_frame_segment));
    DSD_MEMSET(state->nxdn_sacch_frame_segcrc, 1, sizeof(state->nxdn_sacch_frame_segcrc));
    nxdn_dcr_drop_parts(state);
}

void
nxdn_handle_sacch2(const dsd_opts* opts, dsd_state* state, const uint8_t* trellis_buf, const uint8_t* m_data,
                   uint8_t crc, uint8_t check) {
    const struct nxdn_sacch2_fields fields = nxdn_sacch2_fields_from_trellis(trellis_buf, crc, check);
    nxdn_print_sacch2_header(state, &fields);
    const uint8_t crc_sf_check = nxdn_update_sacch2_segment_crc(state, &fields);
    nxdn_store_sacch2_frame(state, trellis_buf, &fields);
    if (fields.sf_fb && fields.sf_pof) {
        /* A single-frame message, stored where a multipart message's first part goes: no part of one, and the parts
           held so far are overwritten. */
        nxdn_dcr_drop_parts(state);
    } else {
        nxdn_dcr_note_part(state, fields.sf_num, nxdn_sacch2_crc_ok(&fields));
    }
    nxdn_update_sacch2_identity_state(opts, state, &fields);
    nxdn_print_sacch2_complete_message(opts, state, &fields, crc_sf_check);
    nxdn_print_sacch2_payload(opts, state, &fields, m_data);
    nxdn_reset_sacch2_if_done(state, &fields);
}

int
nxdn_facch3_udch2_crc_ok(const struct nxdn_facch3_udch2_message* message) {
    return message->crc[0] == message->check[0] && message->crc[1] == message->check[1];
}

static int
nxdn_facch3_udch2_crc_failed(const struct nxdn_facch3_udch2_message* message) {
    return message->crc[0] != message->check[0] || message->crc[1] != message->check[1];
}

void
nxdn_store_facch3_udch2_block(struct nxdn_facch3_udch2_message* message, size_t block, const uint8_t* trellis_buf,
                              const uint8_t* m_data) {
    for (size_t i = 0; i < 80U; i++) {
        message->bits[i + (block * 80U)] = trellis_buf[i];
    }
    for (size_t i = 0; i < 12U; i++) {
        message->bytes[i + (block * 12U)] = m_data[i];
    }
}

static void
nxdn_decode_facch3_udch2_block_soft(const uint8_t* bits, const uint8_t* reliab, size_t block,
                                    struct nxdn_facch3_udch2_message* message) {
    uint8_t deperm[144];
    uint8_t deperm_rel[144];
    uint8_t depunc[192];
    uint8_t depunc_rel[192];
    uint8_t trellis_buf[96];
    uint8_t m_data[12];
    const size_t offset = block * 144U;

    DSD_MEMSET(deperm, 0, sizeof(deperm));
    DSD_MEMSET(deperm_rel, 255, sizeof(deperm_rel));
    DSD_MEMSET(depunc, 0, sizeof(depunc));
    DSD_MEMSET(depunc_rel, 255, sizeof(depunc_rel));
    DSD_MEMSET(trellis_buf, 0, sizeof(trellis_buf));
    DSD_MEMSET(m_data, 0, sizeof(m_data));

    nxdn_depermute_rel_u8(bits + offset, reliab + offset, 144U, PERM_16_9, deperm, deperm_rel);
    nxdn_depuncture_16_9_rel(deperm, deperm_rel, depunc, depunc_rel);
    nxdn_conv_decode_soft(depunc, depunc_rel, sizeof(depunc), m_data, 92);
    DSD_UNPACK_ARRAY_TO_BITS(m_data, trellis_buf, 12);

    message->crc[block] = nxdn_facch_crc12_payload_from_trellis(trellis_buf);
    message->check[block] = nxdn_facch_crc12_check_from_trellis(trellis_buf);
    if (message->crc[block] != message->check[block]) {
        message->crc[block] = 1;
        message->check[block] = 0;
        nxdn_hard_fallback_decode(trellis_buf, sizeof(trellis_buf), m_data, 12U, depunc, 92);
        message->crc[block] = nxdn_facch_crc12_payload_from_trellis(trellis_buf);
        message->check[block] = nxdn_facch_crc12_check_from_trellis(trellis_buf);
    }
    nxdn_store_facch3_udch2_block(message, block, trellis_buf, m_data);
}

static void
nxdn_print_facch3_udch2_name(uint8_t type) {
    DSD_FPRINTF(stderr, "%s", KYEL);
    if (type == 0) {
        DSD_FPRINTF(stderr, " UDCH2");
    }
    if (type == 1) {
        DSD_FPRINTF(stderr, " FACCH3");
    }
    DSD_FPRINTF(stderr, "%s", KNRM);
}

static void
nxdn_decode_facch3_udch2_content(dsd_opts* opts, dsd_state* state, const struct nxdn_facch3_udch2_message* message) {
    if (!nxdn_facch3_udch2_crc_ok(message)) {
        /* As a failed FACCH2/UDCH: the bound data call header's assembly is interrupted (issue #800 B6). */
        nxdn_data_call_drop_header(state);
        return;
    }
    nxdn_confirm_note_evidence(state, NXDN_EVIDENCE_STRONG);

    state->data_header_format[0] = 1;
    NXDN_Elements_Content_decode(opts, state, message->bits, 160U);
}

static void
nxdn_print_udch2_hex_data(const uint8_t* bytes) {
    DSD_FPRINTF(stderr, "\n UDCH2 Data: ");
    for (int i = 0; i < 22; i++) {
        if (i == 10) {
            DSD_FPRINTF(stderr, " ");
        }
        if (i == 10 || i == 11) {
            continue;
        }
        DSD_FPRINTF(stderr, "%02X", bytes[i]);
    }
}

static void
nxdn_print_udch2_soft_data(const struct nxdn_facch3_udch2_message* message) {
    nxdn_print_udch2_hex_data(message->bytes);
    if (nxdn_facch3_udch2_crc_failed(message)) {
        DSD_FPRINTF(stderr, "%s", KRED);
        if (message->crc[0] != message->check[0]) {
            DSD_FPRINTF(stderr, " (CRC ERR P0)");
        }
        if (message->crc[1] != message->check[1]) {
            DSD_FPRINTF(stderr, " (CRC ERR P1)");
        }
        DSD_FPRINTF(stderr, "%s", KNRM);
    }
}

static void
nxdn_print_facch3_udch2_payload_header(uint8_t type) {
    DSD_FPRINTF(stderr, "\n");
    if (type == 0) {
        DSD_FPRINTF(stderr, " UDCH2");
    }
    if (type == 1) {
        DSD_FPRINTF(stderr, " FACCH3");
    }
}

static void
nxdn_print_facch3_udch2_payload_soft(const dsd_opts* opts, const struct nxdn_facch3_udch2_message* message,
                                     uint8_t type) {
    if (opts->payload != 1) {
        return;
    }

    nxdn_print_facch3_udch2_payload_header(type);
    DSD_FPRINTF(stderr, " Payload\n  ");
    for (int i = 0; i < 22; i++) {
        if (i == 10) {
            DSD_FPRINTF(stderr, "\n  ");
        }
        if (i == 10 || i == 11) {
            continue;
        }
        DSD_FPRINTF(stderr, "[%02X]", message->bytes[i]);
    }
    if (nxdn_facch3_udch2_crc_failed(message)) {
        nxdn_print_crc_error_colored();
    }
}

void
nxdn_handle_facch3_udch2_soft(dsd_opts* opts, dsd_state* state, const struct nxdn_facch3_udch2_message* message,
                              uint8_t type) {
    nxdn_print_facch3_udch2_name(type);
    nxdn_decode_facch3_udch2_content(opts, state, message);
    if (type == 0) {
        nxdn_print_udch2_soft_data(message);
    }
    nxdn_print_facch3_udch2_payload_soft(opts, message, type);
}

struct nxdn_message_label {
    uint8_t type;
    const char* label;
};

const char*
nxdn_message_type_label(uint8_t message_type) {
    static const struct nxdn_message_label labels[] = {
        {0x00, " CALL_RESP"},
        {0x01, " VCALL"},
        {0x02, " VCALL_REC_REQ"},
        {0x03, " VCALL_IV"},
        {0x04, " VCALL_ASSGN"},
        {0x05, " VCALL_ASSGN_DUP"},
        {0x06, " CALL_CONN_RESP"},
        {0x07, " TX_REL_EX"},
        {0x08, " TX_REL"},
        {0x09, " DCALL_HEADER"},
        {0x0A, " DCALL_REC_REQ"},
        {0x0B, " DCALL_DATA"},
        {0x0C, " DCALL_ACK"},
        {0x0D, " DCALL_ASSGN_DUP"},
        {0x0E, " DCALL_ASSGN"},
        {0x0F, " HEAD_DLY"},
        {0x10, " IDLE"},
        {0x11, " DISC"},
        {0x17, " DST_ID_INFO"},
        {0x18, " SITE_INFO"},
        {0x19, " SRV_INFO"},
        {0x1A, " CCH_INFO"},
        {0x1B, " ADJ_SITE_INFO"},
        {0x1C, " FAIL_STAT_INFO"},
        {0x20, " REG_RESP"},
        {0x22, " REG_C_RESP"},
        {0x23, " REG_COMM"},
        {0x24, " GRP_REG_RESP"},
        {0x28, " AUTH_INQ_REQ"},
        {0x29, " AUTH_INQ_RESP"},
        {0x2A, " AUTH_INQ_REQ2"},
        {0x2B, " AUTH_INQ_RESP2"},
        {0x30, " STAT_INQ_REQ"},
        {0x31, " STAT_INQ_RESP"},
        {0x32, " STAT_REQ"},
        {0x33, " STAT_RESP"},
        {0x34, " REM_CON_REQ"},
        {0x35, " REM_CON_RESP"},
        {0x36, " REM_CON_E_REQ"},
        {0x37, " REM_CON_E_RESP"},
        {0x38, " SDCALL_REQ_HEADER"},
        {0x39, " SDCALL_REQ_DATA"},
        {0x3A, " SDCALL_IV"},
        {0x3B, " SDCALL_RESP"},
        {0x3F, ""},
        {0x81, ""},
        {0x88, ""},
        {0x90, ""},
        {0xE1, " VCALL_STD_B54"},
        {0xE2, " GPS_HEADER"},
        {0xE3, " GPS_DATA"},
        {0xE4, " BEARER_HEADER"},
        {0xE5, " BEARER_DATA"},
        {0xE7, " ALIAS_STD_B54"},
        {0xE8, " TX_REL_STD_B54"},
    };

    for (size_t i = 0; i < sizeof(labels) / sizeof(labels[0]); i++) {
        if (labels[i].type == message_type) {
            return labels[i].label;
        }
    }
    return NULL;
}

static int
nxdn_message_type_resets_call(uint8_t message_type) {
    return message_type == 0x08U || message_type == 0x11U || message_type == 0xE8U;
}

static void
nxdn_print_facch1_payload(const dsd_opts* opts, const uint8_t* m_data, uint16_t crc, uint16_t check) {
    if (opts->payload != 1) {
        return;
    }
    DSD_FPRINTF(stderr, "\n");
    DSD_FPRINTF(stderr, " FACCH1 Payload ");
    for (int i = 0; i < 12; i++) {
        DSD_FPRINTF(stderr, "[%02X]", m_data[i]);
    }
    if (crc != check) {
        DSD_FPRINTF(stderr, "%s", KRED);
        DSD_FPRINTF(stderr, " (CRC ERR)");
        DSD_FPRINTF(stderr, "%s", KNRM);
    }
}

/*
 * A decoded FACCH1 copy: @p frame is 1 or 2 for the two copies of one message (both halves of the frame carry it), 0
 * for a single copy.
 */
void
nxdn_handle_facch1(dsd_opts* opts, dsd_state* state, const uint8_t* trellis_buf, const uint8_t* m_data, uint16_t crc,
                   uint16_t check, uint8_t frame) {
    static uint8_t facch1_storage[12];
    /* Whether the transmission was confirmed when the first copy's content was decoded: a copy decoded before then had
       its publication withheld (nxdn_confirm.c), so the second copy is no repeat of what was published. */
    static int facch1_confirmed;
    /* Whether the first of two copies failed its CRC. */
    static int facch1_first_failed;

    state->data_header_format[0] = 3;
    if (crc == check) {
        nxdn_confirm_note_evidence(state, NXDN_EVIDENCE_STRONG);
    } else if (frame != 1U && (frame == 0U || facch1_first_failed)) {
        /* No copy of this message decoded: it may have been a data call header that replaced the bound one, so no
           payload may assemble under the old one (issue #800 B6). */
        nxdn_data_call_drop_header(state);
    }
    facch1_first_failed = frame == 1U && crc != check;
    /* The second FACCH1 copy repeats the first: decoded once. Unless the first was decoded before the transmission was
       confirmed, which withheld what it would publish, and this copy confirmed it (an isolated frame's second check):
       then this copy's content is the one that publishes. */
    const int repeat = frame == 2U && memcmp(facch1_storage, m_data, sizeof(facch1_storage)) == 0;
    const int duplicate = repeat && (facch1_confirmed || !nxdn_confirm_is_confirmed(state));
    DSD_MEMSET(facch1_storage, 0, sizeof(facch1_storage));
    facch1_confirmed = 0;
    if (frame == 1U) {
        DSD_MEMCPY(facch1_storage, m_data, sizeof(facch1_storage));
    }
    if (crc == check && !duplicate) {
        if (frame == 1U) {
            facch1_confirmed = nxdn_confirm_is_confirmed(state);
        }
        /* Its 80 message bits, never the CRC-12 and tail bits after them (NXDN TS 1-A §4.5), so a message's
           length check sees a field the FACCH1 does not carry as missing (issue #903). */
        NXDN_Elements_Content_decode(opts, state, trellis_buf, 80U);
    }

    nxdn_print_facch1_payload(opts, m_data, crc, check);
}

/*
 * Soft-decision FACCH1 depermute/decode path: per-bit reliability values weight the convolution decoder, with a
 * hard-decision retry when the CRC-12 fails. Nothing acts on the result here.
 */
nxdn_facch1_decode
nxdn_facch1_decode_soft(const uint8_t bits[144], const uint8_t reliab[144]) {
    nxdn_facch1_decode out;
    uint8_t deperm[144];
    uint8_t deperm_rel[144];
    uint8_t depunc[192];
    uint8_t depunc_rel[192];
    uint8_t m_data[20];

    DSD_MEMSET(&out, 0, sizeof(out));
    DSD_MEMSET(deperm, 0, sizeof(deperm));
    DSD_MEMSET(deperm_rel, 255, sizeof(deperm_rel));
    DSD_MEMSET(depunc, 0, sizeof(depunc));
    DSD_MEMSET(depunc_rel, 255, sizeof(depunc_rel));
    DSD_MEMSET(m_data, 0, sizeof(m_data));

    // Deperm: shuffle bits and reliability in parallel
    nxdn_depermute_rel_u8(bits, reliab, 144U, PERM_16_9, deperm, deperm_rel);
    nxdn_depuncture_16_9_rel(deperm, deperm_rel, depunc, depunc_rel);

    nxdn_conv_decode_soft(depunc, depunc_rel, sizeof(depunc), m_data, 92);
    DSD_UNPACK_ARRAY_TO_BITS(m_data, out.trellis, 12);
    out.crc = nxdn_facch_crc12_payload_from_trellis(out.trellis);
    out.check = nxdn_facch_crc12_check_from_trellis(out.trellis);
    out.soft_checked = out.crc == out.check;

    // Fallback to hard-decision if soft decode fails
    if (out.crc != out.check) {
        nxdn_hard_fallback_decode(out.trellis, sizeof(out.trellis), m_data, 12U, depunc, 92);
        out.crc = nxdn_facch_crc12_payload_from_trellis(out.trellis);
        out.check = nxdn_facch_crc12_check_from_trellis(out.trellis);
    }
    DSD_MEMCPY(out.m_data, m_data, sizeof(out.m_data));
    return out;
}

int
nxdn_facch1_says_type_c(const nxdn_facch1_decode* facch1) {
    if (facch1 == NULL || facch1->crc != facch1->check) {
        return 0;
    }
    const uint8_t message_type = (uint8_t)convert_bits_into_output(&facch1->trellis[2], 6U);
    return message_type == 0x1AU;
}

void
nxdn_deperm_facch_soft(dsd_opts* opts, dsd_state* state, uint8_t bits[144], const uint8_t reliab[144], uint8_t frame) {
    const nxdn_facch1_decode facch1 = nxdn_facch1_decode_soft(bits, reliab);
    nxdn_handle_facch1(opts, state, facch1.trellis, facch1.m_data, facch1.crc, facch1.check, frame);
}

/*
 * The SACCH and SCCH field's shared front end (NXDN TS 1-A §4.5.2, TS 1-E §4.5.1): depermute, depuncture and
 * soft-decode its 60 bits into 32 trellis bits.
 */
static void
nxdn_field_decode_soft(const uint8_t* bits, const uint8_t* reliab, nxdn_field_decode* out, uint8_t* depunc) {
    uint8_t deperm[60];
    uint8_t deperm_rel[60];
    uint8_t depunc_rel[72];

    DSD_MEMSET(out, 0, sizeof(*out));
    DSD_MEMSET(deperm, 0, sizeof(deperm));
    DSD_MEMSET(deperm_rel, 255, sizeof(deperm_rel));
    DSD_MEMSET(depunc, 0, 72U);
    DSD_MEMSET(depunc_rel, 255, sizeof(depunc_rel));

    nxdn_depermute_rel_u8(bits, reliab, 60U, PERM_12_5, deperm, deperm_rel);
    nxdn_depuncture_12_5_rel(deperm, deperm_rel, depunc, depunc_rel);
    nxdn_conv_decode_soft(depunc, depunc_rel, 72U, out->m_data, 32);
    DSD_UNPACK_ARRAY_TO_BITS(out->m_data, out->trellis, 4);
}

/*
 * Soft-decision SACCH depermute/decode path, with a hard-decision retry when the CRC-6 fails. Nothing acts on the
 * result here.
 */
nxdn_field_decode
nxdn_sacch_decode_soft(const uint8_t bits[60], const uint8_t reliab[60]) {
    nxdn_field_decode out;
    uint8_t depunc[72];
    nxdn_field_decode_soft(bits, reliab, &out, depunc);
    out.crc = crc6(out.trellis, 26);
    out.check = (uint8_t)convert_bits_into_output(out.trellis + 26, 6U);
    out.soft_checked = out.crc == out.check;
    if (out.crc != out.check) {
        nxdn_hard_fallback_decode(out.trellis, sizeof(out.trellis), out.m_data, 4U, depunc, 32);
        out.crc = crc6(out.trellis, 26);
        out.check = (uint8_t)convert_bits_into_output(out.trellis + 26, 6U);
    }
    return out;
}

nxdn_channel_result
nxdn_deperm_sacch_soft(dsd_opts* opts, dsd_state* state, uint8_t bits[60], const uint8_t reliab[60]) {
    const nxdn_field_decode sacch = nxdn_sacch_decode_soft(bits, reliab);
    return nxdn_handle_sacch(opts, state, sacch.trellis, sacch.m_data, sacch.crc, sacch.check);
}

void
nxdn_message_type(const dsd_opts* opts, dsd_state* state, uint8_t MessageType) {
    //NOTE: Most Req/Resp (request and respone) share same message type but differ depending on channel type
    //RTCH Outbound will take precedent when differences may occur (except CALL_ASSGN)
    DSD_FPRINTF(stderr, "%s", KYEL);
    const char* label = nxdn_message_type_label(MessageType);
    if (label != NULL) {
        if (label[0] != '\0') {
            DSD_FPRINTF(stderr, "%s", label);
        }
    } else {
        DSD_FPRINTF(stderr, " Unknown Message Type: %02X;", MessageType);
    }
    DSD_FPRINTF(stderr, "%s", KNRM);

    //End the canonical call on explicit release or disconnect signaling. A release or disconnect
    //reaches here only through NXDN_Elements_Content_decode(), which the channel decoders hand
    //CRC-verified content alone, so this is positive end evidence decoded over the air -- the
    //terminator reason lets the event layer keep an audible epoch whose call identity never
    //decoded, where EXPLICIT reads as a retune.
    /* Another channel's release ends nothing here (dsd_state::nxdn_frame_foreign), and neither does one a
       non-superframe SACCH carried on a transmission not yet confirmed: its 6-bit CRC passes noise one time in 64.
       It ends an NXDN call only (nxdn_end_live_call()). */
    if (nxdn_message_type_resets_call(MessageType) && !state->nxdn_frame_foreign && nxdn_confirm_is_confirmed(state)) {
        (void)nxdn_end_live_call(opts, state, DSD_CALL_END_TERMINATOR);
        nxdn_alias_reset(state);
        dsd_nxdn_session_end(state);
        state->nxdn_cipher_type = 0; // Force will reactivate it if needed during voice tx
        nxdn_cipher_class_reset(state);
        if (state->keyloader == 1) {
            state->R = 0;
            state->scalar_key_present[0] = 0;
        }
        DSD_MEMSET(state->nxdn_sacch_frame_segcrc, 1, sizeof(state->nxdn_sacch_frame_segcrc));
        DSD_MEMSET(state->nxdn_sacch_frame_segment, 1, sizeof(state->nxdn_sacch_frame_segment));
    }
}

uint8_t
crc6(const uint8_t buf[], int len) {
    uint8_t s[6];
    for (int i = 0; i < 6; i++) {
        s[i] = 1;
    }
    for (int i = 0; i < len; i++) {
        const uint8_t a = buf[i] ^ s[0];
        s[0] = a ^ s[1];
        s[1] = s[2];
        s[2] = s[3];
        s[3] = a ^ s[4];
        s[4] = a ^ s[5];
        s[5] = a;
    }
    return (uint8_t)convert_bits_into_output(s, 6U);
}

uint16_t
crc16cac(const uint8_t buf[], int len) {
    uint32_t crc = 0xc3ee;                    //not sure why this though
    uint32_t poly = (1 << 12) + (1 << 5) + 1; //poly is fine
    for (int i = 0; i < len; i++) {
        crc = ((crc << 1) | buf[i]) & 0x1ffff;
        if (crc & 0x10000) {
            crc = (crc & 0xffff) ^ poly;
        }
    }
    crc = crc ^ 0xffff;
    return crc & 0xffff;
}

uint8_t
crc7_scch(const uint8_t bits[], int len) {
    uint8_t s[7];
    for (int i = 0; i < 7; i++) {
        s[i] = 1;
    }
    for (int i = 0; i < len; i++) {
        const uint8_t a = bits[i] ^ s[0];
        s[0] = s[1];
        s[1] = s[2];
        s[2] = s[3];
        s[3] = a ^ s[4];
        s[4] = s[5];
        s[5] = s[6];
        s[6] = a;
    }
    return (uint8_t)convert_bits_into_output(s, 7U);
}

/*
 * Soft-decision CAC depermute/decode path.
 */
void
nxdn_deperm_cac_soft(dsd_opts* opts, dsd_state* state, uint8_t bits[300], const uint8_t reliab[300]) {
    uint8_t deperm[300];
    uint8_t deperm_rel[300];
    uint8_t depunc[350];
    uint8_t depunc_rel[350];
    uint8_t trellis_buf[176];
    uint16_t crc = 0;

    DSD_MEMSET(deperm, 0, sizeof(deperm));
    DSD_MEMSET(deperm_rel, 255, sizeof(deperm_rel));
    DSD_MEMSET(depunc, 0, sizeof(depunc));
    DSD_MEMSET(depunc_rel, 255, sizeof(depunc_rel));

    nxdn_depermute_rel(bits, reliab, 300U, PERM_12_25, deperm, deperm_rel);
    nxdn_depuncture_12_group_rel(deperm, deperm_rel, 25U, depunc, depunc_rel);

    uint8_t m_data[22];
    DSD_MEMSET(trellis_buf, 0, sizeof(trellis_buf));
    DSD_MEMSET(m_data, 0, sizeof(m_data));

    nxdn_conv_decode_soft(depunc, depunc_rel, sizeof(depunc), m_data, 171);
    DSD_UNPACK_ARRAY_TO_BITS(m_data, trellis_buf, 22);

    crc = crc16cac(trellis_buf, 171);

    if (crc != 0) {
        nxdn_hard_fallback_decode(trellis_buf, sizeof(trellis_buf), m_data, 22U, depunc, 171);
        crc = crc16cac(trellis_buf, 171);
    }

    nxdn_handle_cac(opts, state, trellis_buf, m_data, crc);
}

/*
 * Soft-decision FACCH2/UDCH depermute/decode path, with a hard-decision retry when the CRC-15 fails. Nothing acts on the
 * result here.
 */
void
nxdn_facch2_udch_decode_soft(const uint8_t bits[348], const uint8_t reliab[348], nxdn_facch2_decode* out) {
    uint8_t deperm[348];
    uint8_t deperm_rel[348];
    uint8_t depunc[406];
    uint8_t depunc_rel[406];

    DSD_MEMSET(out, 0, sizeof(*out));
    DSD_MEMSET(deperm, 0, sizeof(deperm));
    DSD_MEMSET(deperm_rel, 255, sizeof(deperm_rel));
    DSD_MEMSET(depunc, 0, sizeof(depunc));
    DSD_MEMSET(depunc_rel, 255, sizeof(depunc_rel));

    nxdn_depermute_rel(bits, reliab, 348U, PERM_12_29, deperm, deperm_rel);
    nxdn_depuncture_12_group_rel(deperm, deperm_rel, 29U, depunc, depunc_rel);

    nxdn_conv_decode_soft(depunc, depunc_rel, sizeof(depunc), out->m_data, 199);
    DSD_UNPACK_ARRAY_TO_BITS(out->m_data, out->trellis, 26);

    out->crc = nxdn_facch2_udch_crc15_payload_from_trellis(out->trellis);
    out->check = nxdn_facch2_udch_crc15_check_from_trellis(out->trellis);

    if (out->crc != out->check) {
        nxdn_hard_fallback_decode(out->trellis, sizeof(out->trellis), out->m_data, 26U, depunc, 199);
        out->crc = nxdn_facch2_udch_crc15_payload_from_trellis(out->trellis);
        out->check = nxdn_facch2_udch_crc15_check_from_trellis(out->trellis);
    }
}

void
nxdn_deperm_facch2_udch_soft(dsd_opts* opts, dsd_state* state, uint8_t bits[348], const uint8_t reliab[348],
                             uint8_t type) {
    nxdn_facch2_decode facch2;
    nxdn_facch2_udch_decode_soft(bits, reliab, &facch2);
    nxdn_handle_facch2_udch(opts, state, facch2.trellis, facch2.m_data, facch2.crc, facch2.check, type);
}

nxdn_lich48_reading
nxdn_lich48_pick(nxdn_sent_bits_change facch2, nxdn_sent_bits_change dcr) {
    /* A reading with no measured evidence (no reliability on any of its sent bits) cannot beat one that has some; two
       such tie. Otherwise DCR when dcr.weight / dcr.total < facch2.weight / facch2.total, cross-multiplied: each total
       is at most 348 * 255 = 88740, so each product at most 88740 * 88740 < 2^33. A tie stays FACCH2. */
    if (dcr.total == 0U) {
        return NXDN_LICH48_FACCH2;
    }
    if (facch2.total == 0U) {
        return NXDN_LICH48_DCR;
    }
    return (uint64_t)dcr.weight * facch2.total < (uint64_t)facch2.weight * dcr.total ? NXDN_LICH48_DCR
                                                                                     : NXDN_LICH48_FACCH2;
}

/* Both readings checked, so one of them by chance: the one whose decode departs from the smaller share of the
   reliability its sent bits were received with. Only DCR fields that checked on their soft decode take part: a hard
   retry reads raw bits without their reliabilities (nxdn_hard_fallback_decode()), so an erased bit could make it
   check. */
static nxdn_lich48_reading
nxdn_lich48_closer_reading(const nxdn_lich48_fields* fields, const nxdn_lich48_probe* probe) {
    const nxdn_sent_bits_change facch2 =
        nxdn_facch2_sent_bits_changed(&probe->facch2, fields->facch2_bits, fields->facch2_reliab);
    nxdn_sent_bits_change dcr = {0U, 0U, 0U};
    for (int half = 0; half < 2; half++) {
        if (probe->tch[half].soft_checked) {
            const nxdn_sent_bits_change tch =
                nxdn_facch1_sent_bits_changed(&probe->tch[half], fields->tch_bits[half], fields->tch_reliab[half]);
            dcr.bits += tch.bits;
            dcr.weight += tch.weight;
            dcr.total += tch.total;
        }
    }
    if (probe->sacch2.soft_checked) {
        const nxdn_sent_bits_change sacch2 =
            nxdn_sacch_sent_bits_changed(&probe->sacch2, fields->sacch2_bits, fields->sacch2_reliab);
        dcr.bits += sacch2.bits;
        dcr.weight += sacch2.weight;
        dcr.total += sacch2.total;
    }
    return nxdn_lich48_pick(facch2, dcr);
}

nxdn_lich48_reading
nxdn_lich48_resolve(const nxdn_lich48_fields* fields, nxdn_lich48_probe* probe) {
    if (fields == NULL || probe == NULL) {
        return NXDN_LICH48_FACCH2;
    }
    DSD_MEMSET(probe, 0, sizeof(*probe));
    /* Every Viterbi decode starts from the encoder's start state (CNXDNConvolution_start()), so each probe decodes as
       it would alone, whatever was decoded before it. The SACCH2 has the SACCH's code and CRC-6
       (nxdn_deperm_sacch2_soft()), a PICH/TCH half the FACCH1 code and CRC-12 (nxdn_deperm_pich_tch_soft()); a DCR
       reading commits all three. */
    nxdn_facch2_udch_decode_soft(fields->facch2_bits, fields->facch2_reliab, &probe->facch2);
    probe->sacch2 = nxdn_sacch_decode_soft(fields->sacch2_bits, fields->sacch2_reliab);
    probe->tch[0] = nxdn_facch1_decode_soft(fields->tch_bits[0], fields->tch_reliab[0]);
    probe->tch[1] = nxdn_facch1_decode_soft(fields->tch_bits[1], fields->tch_reliab[1]);
    const int facch2_checked = probe->facch2.crc == probe->facch2.check;
    const int tch_checked = probe->tch[0].crc == probe->tch[0].check || probe->tch[1].crc == probe->tch[1].check;
    if (!tch_checked) {
        return NXDN_LICH48_FACCH2;
    }
    if (!facch2_checked) {
        return NXDN_LICH48_DCR;
    }
    /* A checked FACCH2 is contested only by a half that checked on its soft decode (fail closed: a half that checked
       only on its hard retry decides nothing here). */
    if (!probe->tch[0].soft_checked && !probe->tch[1].soft_checked) {
        return NXDN_LICH48_FACCH2;
    }
    return nxdn_lich48_closer_reading(fields, probe);
}

/*
 * Soft-decision SCCH depermute/decode path, with a hard-decision retry when the CRC-7 fails. Nothing acts on the result
 * here.
 */
nxdn_field_decode
nxdn_scch_decode_soft(const uint8_t bits[60], const uint8_t reliab[60]) {
    nxdn_field_decode out;
    uint8_t depunc[72];
    nxdn_field_decode_soft(bits, reliab, &out, depunc);
    out.crc = crc7_scch(out.trellis, 25);
    out.check = nxdn_scch_crc7_check_from_trellis(out.trellis);
    out.soft_checked = out.crc == out.check;
    if (out.crc != out.check) {
        nxdn_hard_fallback_decode(out.trellis, sizeof(out.trellis), out.m_data, 4U, depunc, 32);
        out.crc = crc7_scch(out.trellis, 25);
        out.check = nxdn_scch_crc7_check_from_trellis(out.trellis);
    }
    return out;
}

nxdn_channel_result
nxdn_scch_commit(dsd_opts* opts, dsd_state* state, const nxdn_field_decode* scch, uint8_t direction) {
    nxdn_channel_result result = {0};
    DSD_FPRINTF(stderr, "%s", KYEL);
    DSD_FPRINTF(stderr, " SCCH");

    if (scch->crc == scch->check) {
        /* Content TS 1-E does not define (a reserved prefix, an INFO1 with its Spare bit set) is printed, but is no
           evidence of a transmission and changes nothing past its frame (nxdn_scch_content_valid()). */
        const int valid = nxdn_scch_content_valid(scch->trellis, direction);
        /* The scrambler register is loaded from the key at each superframe's first SCCH and runs on across its four
           frames, four 49-bit VCH slots each, a FACCH1-stolen slot included (NXDN TS 1-F §16.4.2, Fig 16.4-1). Only a
           verified SCCH's structure places the frame. The position is kept for the frame, which sets the register
           there once this frame's signalling chose the cipher and key (nxdn_frame()); a failed SCCH places nothing,
           and the register runs on. */
        if (valid) {
            const uint8_t sf = (uint8_t)((scch->trellis[0] << 1) | scch->trellis[1]);
            result.seed_part = (uint8_t)(nxdn_sacch_part_of_frame(sf) + 1);
            nxdn_confirm_note_evidence(state, NXDN_EVIDENCE_WEAK);
            nxdn_confirm_note_scch(state);
        } else {
            result.scch_invalid = 1U;
        }
        NXDN_decode_scch(opts, state, scch->trellis, direction);
    }

    DSD_FPRINTF(stderr, "%s", KNRM);

    if (opts->payload == 1) {
        DSD_FPRINTF(stderr, "\n SCCH Payload ");
        for (int i = 0; i < 4; i++) {
            DSD_FPRINTF(stderr, "[%02X]", scch->m_data[i]);
        }
        if (scch->crc != scch->check) {
            DSD_FPRINTF(stderr, "%s", KRED);
            DSD_FPRINTF(stderr, " (CRC ERR)");
            DSD_FPRINTF(stderr, "%s", KNRM);
        }
    }
    return result;
}

nxdn_channel_result
nxdn_deperm_scch_soft(dsd_opts* opts, dsd_state* state, uint8_t bits[60], const uint8_t reliab[60], uint8_t direction) {
    const nxdn_field_decode scch = nxdn_scch_decode_soft(bits, reliab);
    return nxdn_scch_commit(opts, state, &scch, direction);
}

/*
 * Soft-decision SACCH2 depermute/decode path.
 */
void
nxdn_deperm_sacch2_soft(const dsd_opts* opts, dsd_state* state, uint8_t bits[60], const uint8_t reliab[60]) {
    uint8_t deperm[60];
    uint8_t deperm_rel[60];
    uint8_t depunc[72];
    uint8_t depunc_rel[72];
    uint8_t trellis_buf[32];

    DSD_MEMSET(deperm, 0, sizeof(deperm));
    DSD_MEMSET(deperm_rel, 255, sizeof(deperm_rel));
    DSD_MEMSET(depunc, 0, sizeof(depunc));
    DSD_MEMSET(depunc_rel, 255, sizeof(depunc_rel));
    DSD_MEMSET(trellis_buf, 0, sizeof(trellis_buf));

    uint8_t crc = 1;
    uint8_t check = 0;

    nxdn_depermute_rel_u8(bits, reliab, 60U, PERM_12_5, deperm, deperm_rel);
    nxdn_depuncture_12_5_rel(deperm, deperm_rel, depunc, depunc_rel);

    uint8_t m_data[5];

    DSD_MEMSET(m_data, 0, sizeof(m_data));

    nxdn_conv_decode_soft(depunc, depunc_rel, sizeof(depunc), m_data, 32);
    DSD_UNPACK_ARRAY_TO_BITS(m_data, trellis_buf, 4);

    crc = crc6(trellis_buf, 26);
    check = (uint8_t)convert_bits_into_output(trellis_buf + 26, 6U);

    if (crc != check) {
        nxdn_hard_fallback_decode(trellis_buf, sizeof(trellis_buf), m_data, 4U, depunc, 32);
        crc = crc6(trellis_buf, 26);
        check = (uint8_t)convert_bits_into_output(trellis_buf + 26, 6U);
    }

    nxdn_handle_sacch2(opts, state, trellis_buf, m_data, crc, check);
}

/*
 * Soft-decision PICH/TCH depermute/decode path.
 */
void
nxdn_deperm_pich_tch_soft(const dsd_opts* opts, dsd_state* state, uint8_t bits[144], const uint8_t reliab[144],
                          uint8_t lich) {
    uint8_t deperm[144];
    uint8_t deperm_rel[144];
    uint8_t depunc[192];
    uint8_t depunc_rel[192];
    uint8_t trellis_buf[96];
    uint16_t crc = 1;
    uint16_t check = 0;

    DSD_MEMSET(deperm, 0, sizeof(deperm));
    DSD_MEMSET(deperm_rel, 255, sizeof(deperm_rel));
    DSD_MEMSET(depunc, 0, sizeof(depunc));
    DSD_MEMSET(depunc_rel, 255, sizeof(depunc_rel));

    nxdn_depermute_rel_u8(bits, reliab, 144U, PERM_16_9, deperm, deperm_rel);
    nxdn_depuncture_16_9_rel(deperm, deperm_rel, depunc, depunc_rel);

    uint8_t m_data[20];
    DSD_MEMSET(m_data, 0, sizeof(m_data));
    DSD_MEMSET(trellis_buf, 0, sizeof(trellis_buf));

    nxdn_conv_decode_soft(depunc, depunc_rel, sizeof(depunc), m_data, 92);
    DSD_UNPACK_ARRAY_TO_BITS(m_data, trellis_buf, 12);

    crc = nxdn_facch_crc12_payload_from_trellis(trellis_buf);
    check = nxdn_facch_crc12_check_from_trellis(trellis_buf);

    if (crc != check) {
        nxdn_hard_fallback_decode(trellis_buf, sizeof(trellis_buf), m_data, 12U, depunc, 92);
        crc = nxdn_facch_crc12_payload_from_trellis(trellis_buf);
        check = nxdn_facch_crc12_check_from_trellis(trellis_buf);
    }

    nxdn_handle_pich_tch(opts, state, trellis_buf, m_data, crc, check, lich);
}

/*
 * Soft-decision FACCH3/UDCH2 depermute/decode path: two 144-bit blocks with separate CRCs, decoded without acting on
 * either (nxdn_handle_facch3_udch2_soft() commits them).
 */
struct nxdn_facch3_udch2_message
nxdn_facch3_udch2_decode_soft(const uint8_t bits[288], const uint8_t reliab[288]) {
    struct nxdn_facch3_udch2_message message;
    DSD_MEMSET(&message, 0, sizeof(message));
    for (size_t block = 0; block < 2U; block++) {
        nxdn_decode_facch3_udch2_block_soft(bits, reliab, block, &message);
    }
    return message;
}

void
nxdn_deperm_facch3_udch2_soft(dsd_opts* opts, dsd_state* state, uint8_t bits[288], const uint8_t reliab[288],
                              uint8_t type) {
    const struct nxdn_facch3_udch2_message message = nxdn_facch3_udch2_decode_soft(bits, reliab);
    nxdn_handle_facch3_udch2_soft(opts, state, &message, type);
}
