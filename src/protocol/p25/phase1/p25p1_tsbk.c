// SPDX-License-Identifier: ISC
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */
/*-------------------------------------------------------------------------------
 * p25p1_tsbk.c
 * P25p1 Trunking Signal Block Handler (with majority-vote over 3 reps)
 *
 * LWVMOBILE
 * 2022-10 DSD-FME Florida Man Edition
 *-----------------------------------------------------------------------------*/

#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/dibit.h>
#include <dsd-neo/core/file_io.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/p25_patch.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/talkgroup_policy.h>
#include <dsd-neo/core/unit_activity_reason.h>
#include <dsd-neo/protocol/p25/p25.h>
#include <dsd-neo/protocol/p25/p25_12.h>
#include <dsd-neo/protocol/p25/p25_block_phase.h>
#include <dsd-neo/protocol/p25/p25_callsign.h>
#include <dsd-neo/protocol/p25/p25_cc_candidates.h>
#include <dsd-neo/protocol/p25/p25_crc.h>
#include <dsd-neo/protocol/p25/p25_frequency.h>
#include <dsd-neo/protocol/p25/p25_status_symbol.h>
#include <dsd-neo/protocol/p25/p25_trunk_sm.h>
#include <dsd-neo/protocol/p25/p25_vpdu.h>
#include <dsd-neo/runtime/colors.h>
#include <dsd-neo/runtime/frame_sync_hooks.h>
#include <dsd-neo/runtime/rtl_stream_metrics_hooks.h>
#include <stdint.h>
#include <stdio.h>
#include "../p25_cc_update.h"
#include "../p25_mfid90_utils.h"
#include "../p25_search_site.h"
#include "../p25_unit_activity.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "dsd-neo/runtime/trunk_tuning_hooks.h"

enum {
    TSBK_MAX_BLOCKS = 3,
    /* Where the first block starts: the 24-dibit sync and the 32-dibit NID with the status symbol inside it. */
    TSBK_FIRST_BLOCK_START = 57,
    TSBK_DIBITS_PER_REP = 98,
    TSBK_DIBITS_WITH_STATUS = 101,
    TSBK_SOFT_BITS_PER_REP = 196,
    TSBK_BYTES_PER_BLOCK = 12,
    TSBK_BITS_PER_BLOCK = 96
};

static void
tsbk_publish_activity(dsd_state* state, dsd_call_kind kind, uint64_t target, uint64_t source, uint16_t channel,
                      long int frequency, const char* notice) {
    const dsd_call_observation observation = {
        .protocol = state->lastsynctype,
        .slot = 0U,
        .kind = kind,
        .ota_target_id = target,
        .policy_target_id = target,
        .ota_source_id = source,
        .channel = channel,
        .frequency_hz = frequency,
    };
    (void)dsd_recent_activity_publish(state, 0U, &observation, notice, 0U);
}

typedef struct {
    uint8_t tsbk_dibit[TSBK_DIBITS_PER_REP];
    int16_t tsbk_llr[TSBK_SOFT_BITS_PER_REP];
    uint8_t tsbk_byte[TSBK_BYTES_PER_BLOCK];
    int tsbk_decoded_bits[TSBK_BITS_PER_BLOCK];
    /* The block's dibits read so far, status symbols included, and the data dibits among them. */
    int read_count;
    int data_count;
} tsbk_decode_ctx_t;

// Takes no options: the slot preference is the user's, and a control frame leaves it as set (issue #657).
static void
tsbk_prepare_frame_state(dsd_state* state) {
    state->p25_p1_duid_tsbk++;

    // Reset counters and buffers to avoid carryover from voice paths.
    DSD_MEMSET(state->s_l4, 0, sizeof(state->s_l4));
    DSD_MEMSET(state->s_r4, 0, sizeof(state->s_r4));
    DSD_MEMSET(state->s4_fresh, 0, sizeof(state->s4_fresh));

    // Ensure slot index is sane when swapping protocols.
    state->currentslot = 0;
    state->dmr_so = 0;

    p25_status_accum_ensure_started(state);

    // Clear stale active-channel text after a short idle gap.
    (void)dsd_recent_activity_expire(state, 0U, DSD_RECENT_ACTIVITY_TTL_MS);
}

static void
tsbk_init_decode_ctx(tsbk_decode_ctx_t* ctx) {
    DSD_MEMSET(ctx, 0, sizeof(*ctx));
}

static void
tsbk_bits_from_bytes(const uint8_t bytes[TSBK_BYTES_PER_BLOCK], int bits[TSBK_BITS_PER_BLOCK]) {
    int bit_index = 0;
    for (int b = 0; b < TSBK_BYTES_PER_BLOCK; b++) {
        for (int bit = 0; bit < 8; bit++) {
            bits[bit_index++] = ((bytes[b] << bit) & 0x80) >> 7;
        }
    }
}

static int
tsbk_select_crc_candidate(const p25_12_candidate_t candidates[P25_12_MAX_CANDIDATES], int candidate_count,
                          int default_index) {
    for (int c = 0; c < candidate_count; c++) {
        int candidate_bits[TSBK_BITS_PER_BLOCK];
        tsbk_bits_from_bytes(candidates[c].bytes, candidate_bits);
        if (crc16_lb_bridge(candidate_bits, 80) == 0) {
            return c;
        }
    }
    return default_index;
}

static void
tsbk_decode_repetition_bytes(const uint8_t tsbk_dibit[TSBK_DIBITS_PER_REP],
                             const int16_t tsbk_llr[TSBK_SOFT_BITS_PER_REP], uint8_t tsbk_byte[TSBK_BYTES_PER_BLOCK]) {
    p25_12_candidate_t candidates[P25_12_MAX_CANDIDATES];
    int candidate_count = p25_12_soft_llr_list(tsbk_dibit, tsbk_llr, candidates, P25_12_MAX_CANDIDATES);
    if (candidate_count > 0) {
        int selected = tsbk_select_crc_candidate(candidates, candidate_count, 0);
        DSD_MEMCPY(tsbk_byte, candidates[selected].bytes, TSBK_BYTES_PER_BLOCK);
        return;
    }
    (void)p25_12_soft_llr(tsbk_dibit, tsbk_llr, tsbk_byte);
}

/* Reads the block on to its dibit @p end (of TSBK_DIBITS_WITH_STATUS): data dibits into the block, status symbols to the
   status accumulator. */
static void
tsbk_read_repetition_samples(dsd_opts* opts, dsd_state* state, int* skipdibit, tsbk_decode_ctx_t* ctx, int end) {
    while (ctx->read_count < end) {
        dsd_dibit_soft_t soft;
        int dibit = getDibitSoft(opts, state, &soft);
        if ((*skipdibit / 36) != 0) {
            p25_status_accum_add(state, dibit);
            *skipdibit = 0;
        } else if (ctx->data_count < TSBK_DIBITS_PER_REP) {
            const int k = ctx->data_count++;
            ctx->tsbk_dibit[k] = (uint8_t)dibit;
            ctx->tsbk_llr[(k * 2) + 0] = soft.llr[0];
            ctx->tsbk_llr[(k * 2) + 1] = soft.llr[1];
        }
        (*skipdibit)++;
        ctx->read_count++;
    }
}

/* Whether a block's first two data dibits are a pair its first trellis step can send: from state 0 the dibit-pair
   table (p25_12.c) sends 2, 12, 1 or 15, the dibits 0 2, 3 0, 0 1 and 3 3. */
static int
tsbk_first_step_pair(uint8_t first, uint8_t second) {
    const unsigned int pair = ((unsigned int)first << 2) | second;
    return pair == 2U || pair == 12U || pair == 1U || pair == 15U;
}

/* Whether the TSDU ended with the @p blocks blocks before this one, read from the start of this one: such a TSDU pads
   the span up to its next status symbol with null dibits (p25p1_block_unit_dibits(); null bits pad a data unit to a
   status boundary per TIA-102.BAAA-A 5.1.2, as 8.2.4 spells out for a PDU, and OP25's TSDU encoder pads a TSDU so; the
   TSDU's own format is TIA-102.AABB's), where a TSDU that goes on carries this block's trellis-coded data. Reads that
   span (so the read stops where the next frame's sync starts when it was the end) and takes it for the nulls when its
   first two data dibits are a pair no real block sends there and at most a fifth of its data dibits read otherwise.
   The first two are the first trellis step's pair, which from state 0 is one of four (tsbk_first_step_pair()), never
   two nulls, so no real block passes for the nulls without a symbol error there, whatever its data. A count alone does
   not tell them apart: the span's other pairs are every fourth step's, a step from data dibit 1 to data dibit 1 sends
   two nulls, and a block of 0x55 bytes sends little else. The fifth admits nulls a weak signal misreads; in the
   captures measured nulls read 20-21 of 21. */
static int
tsbk_read_trailing_nulls(dsd_opts* opts, dsd_state* state, int* skipdibit, tsbk_decode_ctx_t* ctx, int blocks) {
    const int span =
        (int)p25p1_block_unit_dibits(blocks) - (TSBK_FIRST_BLOCK_START + (blocks * TSBK_DIBITS_WITH_STATUS));
    if (span <= 0 || span >= TSBK_DIBITS_WITH_STATUS) {
        return 0;
    }
    tsbk_read_repetition_samples(opts, state, skipdibit, ctx, span);
    int misread = 0;
    for (int i = 0; i < ctx->data_count; i++) {
        misread += (ctx->tsbk_dibit[i] != 0U) ? 1 : 0;
    }
    return ctx->data_count >= 2 && !tsbk_first_step_pair(ctx->tsbk_dibit[0], ctx->tsbk_dibit[1])
           && misread * 5 <= ctx->data_count;
}

/* Reads the rest of the block (from where a trailing-null check left it) and decodes it; returns its CRC verdict. */
static int
tsbk_decode_block(dsd_opts* opts, dsd_state* state, int* skipdibit, tsbk_decode_ctx_t* ctx) {
    tsbk_read_repetition_samples(opts, state, skipdibit, ctx, TSBK_DIBITS_WITH_STATUS);
    tsbk_decode_repetition_bytes(ctx->tsbk_dibit, ctx->tsbk_llr, ctx->tsbk_byte);
    tsbk_bits_from_bytes(ctx->tsbk_byte, ctx->tsbk_decoded_bits);
    return crc16_lb_bridge(ctx->tsbk_decoded_bits, 80);
}

static void
tsbk_update_fec_counters(const dsd_opts* opts, dsd_state* state, int err) {
    if (err == 0) {
        p25_sm_note_validated_cc(opts, state);
        /* Activity to a scan quiet check (issue #834), by the block's own CRC whatever its NID made of the NAC, and
           before its message is dispatched, which may retune. */
        dsd_frame_sync_hook_content_evidence(opts, state, DSD_CONTENT_EVIDENCE_PROVEN, 0U);
        state->p25_p1_fec_ok++;
#ifdef USE_RADIO
        dsd_rtl_stream_metrics_hook_p25p1_ber_update(1, 0);
#endif
    } else {
        state->p25_p1_fec_err++;
#ifdef USE_RADIO
        dsd_rtl_stream_metrics_hook_p25p1_ber_update(0, 1);
#endif
    }
}

/* The TSBK in the MAC form process_MAC_VPDU_bridged_p1() decodes as one message: its opcode as the abbreviated Phase 2
   opcode at PDU[1] and TSBK octet n at PDU[n] for n = 2..9 (the MFID and the CRC are not carried). PDU[0] (0x07, the
   TSBK DUID) only labels the payload print; nothing reads it as a transport marker, and nothing past PDU[9] is read. */
static void
tsbk_build_mac_like_pdu(const uint8_t tsbk_byte[TSBK_BYTES_PER_BLOCK], unsigned long long int PDU[24]) {
    PDU[0] = 0x07;
    PDU[1] = tsbk_byte[0] & 0x3F;
    PDU[2] = tsbk_byte[2];
    PDU[3] = tsbk_byte[3];
    PDU[4] = tsbk_byte[4];
    PDU[5] = tsbk_byte[5];
    PDU[6] = tsbk_byte[6];
    PDU[7] = tsbk_byte[7];
    PDU[8] = tsbk_byte[8];
    PDU[9] = tsbk_byte[9];
    PDU[10] = 0; // the CRC is not part of the message
    PDU[11] = 0;
    PDU[1] ^= 0x40; // abbreviated Phase 2 opcode: B1B2 = 01 (3D -> 7D)
}

static void
tsbk_handle_mfid90_regroup_add_del(dsd_state* state, const uint8_t tsbk_byte[TSBK_BYTES_PER_BLOCK], int add_cmd) {
    int sg = (tsbk_byte[2] << 8) | tsbk_byte[3];
    int ga1 = (tsbk_byte[4] << 8) | tsbk_byte[5];
    int ga2 = (tsbk_byte[6] << 8) | tsbk_byte[7];
    int ga3 = (tsbk_byte[8] << 8) | tsbk_byte[9];
    const char* action = add_cmd ? "Add" : "Delete";
    DSD_FPRINTF(stderr, "\n MFID90 (Moto) Group Regroup %s Command\n", action);
    DSD_FPRINTF(stderr, "  SG: %d", sg);
    if (ga1 != 0) {
        DSD_FPRINTF(stderr, " GA1: %d", ga1);
        if (add_cmd) {
            p25_patch_add_wgid(state, sg, ga1);
        } else {
            p25_patch_remove_wgid(state, sg, ga1);
        }
    }
    if (ga2 != 0) {
        DSD_FPRINTF(stderr, " GA2: %d", ga2);
        if (add_cmd) {
            p25_patch_add_wgid(state, sg, ga2);
        } else {
            p25_patch_remove_wgid(state, sg, ga2);
        }
    }
    if (ga3 != 0) {
        DSD_FPRINTF(stderr, " GA3: %d", ga3);
        if (add_cmd) {
            p25_patch_add_wgid(state, sg, ga3);
        } else {
            p25_patch_remove_wgid(state, sg, ga3);
        }
    }
    DSD_FPRINTF(stderr, "\n");
    if (add_cmd) {
        p25_patch_update(state, sg, /*is_patch*/ 1, /*active*/ 1);
    }
}

static void
tsbk_handle_mfid90_grant(dsd_opts* opts, dsd_state* state, const uint8_t tsbk_byte[TSBK_BYTES_PER_BLOCK]) {
    int service_options = tsbk_byte[2];
    int channel = (tsbk_byte[3] << 8) | tsbk_byte[4];
    int sg = (tsbk_byte[5] << 8) | tsbk_byte[6];
    int source_address = (tsbk_byte[7] << 16) | (tsbk_byte[8] << 8) | tsbk_byte[9];
    DSD_FPRINTF(stderr, "\n MFID90 (Moto) Group Regroup Channel Grant\n");
    DSD_FPRINTF(stderr, "  SVC [%02X] CHAN [%04X] SG: %d SRC: %d", service_options, channel, sg, source_address);
    long int freq = process_channel_to_freq(opts, state, channel);
    char suf[32];
    p25_format_chan_suffix(state, (uint16_t)channel, -1, suf, sizeof suf);
    char notice[DSD_RECENT_ACTIVITY_TEXT_SIZE];
    DSD_SNPRINTF(notice, sizeof notice, "MFID90 GRG Grant: %04X%s SG: %d; ", channel, suf, sg);
    /* A call's source: a special address names no radio (issue #1041). */
    tsbk_publish_activity(state, DSD_CALL_KIND_GROUP_VOICE, (uint64_t)sg,
                          p25_source_id_subscriber_or_zero((uint32_t)source_address), (uint16_t)channel, freq, notice);
    DSD_FPRINTF(stderr, "\n");
    if (opts->trunk_enable == 1 && freq != 0) {
        p25_sm_seed_cc_from_current_tuner_if_unknown(opts, state);
        p25_sm_event_t ev = p25_sm_ev_group_grant(channel, 0, sg, source_address, service_options);
        ev.identity_checked = P25_SM_IDENTITY_CHECKED_ALL; // the TSBK passed its CRC-16
        p25_sm_event(p25_sm_get_ctx(), opts, state, &ev);
    }
    // The grant names the supergroup (a CRC-good block: tsbk_dispatch_message()): its row stays, its members do not.
    p25_patch_update(state, sg, /*is_patch*/ 1, /*active*/ 1);
    p25_sm_note_regroup_grant(p25_sm_get_ctx(), sg);
}

static void
tsbk_handle_mfid90_grant_update(dsd_opts* opts, dsd_state* state, const uint8_t tsbk_byte[TSBK_BYTES_PER_BLOCK]) {
    int ch1 = (tsbk_byte[2] << 8) | tsbk_byte[3];
    int sg1 = (tsbk_byte[4] << 8) | tsbk_byte[5];
    int ch2 = (tsbk_byte[6] << 8) | tsbk_byte[7];
    int sg2 = (tsbk_byte[8] << 8) | tsbk_byte[9];
    DSD_FPRINTF(stderr, "\n MFID90 (Moto) Group Regroup Channel Grant Update\n");
    DSD_FPRINTF(stderr, "  CH1 [%04X] SG1: %d  CH2 [%04X] SG2: %d", ch1, sg1, ch2, sg2);
    long int freq1 = (ch1 != 0) ? process_channel_to_freq(opts, state, ch1) : 0;
    long int freq2 = (ch2 != 0) ? process_channel_to_freq(opts, state, ch2) : 0;
    char suf1[32], suf2[32];
    p25_format_chan_suffix(state, (uint16_t)ch1, -1, suf1, sizeof suf1);
    p25_format_chan_suffix(state, (uint16_t)ch2, -1, suf2, sizeof suf2);
    char notice[DSD_RECENT_ACTIVITY_TEXT_SIZE];
    DSD_SNPRINTF(notice, sizeof notice, "MFID90 GRG Upd: %04X%s SG: %d; ", ch1, suf1, sg1);
    tsbk_publish_activity(state, DSD_CALL_KIND_GROUP_VOICE, (uint64_t)sg1, 0U, (uint16_t)ch1, freq1, notice);
    DSD_FPRINTF(stderr, "\n");
    if (opts->trunk_enable == 1 && ch1 != 0 && freq1 != 0) {
        p25_sm_seed_cc_from_current_tuner_if_unknown(opts, state);
        p25_sm_event_t ev = p25_sm_ev_group_grant_update(ch1, 0, sg1, /*src*/ 0, P25_SM_SVC_UNKNOWN);
        ev.identity_checked = P25_SM_IDENTITY_CHECKED_ALL; // the TSBK passed its CRC-16
        p25_sm_event(p25_sm_get_ctx(), opts, state, &ev);
    }
    if (opts->trunk_enable == 1 && ch2 != 0 && freq2 != 0) {
        p25_sm_seed_cc_from_current_tuner_if_unknown(opts, state);
        p25_sm_event_t ev = p25_sm_ev_group_grant_update(ch2, 0, sg2, /*src*/ 0, P25_SM_SVC_UNKNOWN);
        ev.identity_checked = P25_SM_IDENTITY_CHECKED_ALL; // the TSBK passed its CRC-16
        p25_sm_event(p25_sm_get_ctx(), opts, state, &ev);
    }
    // Each supergroup the update names keeps its row (a CRC-good block); the second only with its own channel.
    p25_patch_update(state, sg1, /*is_patch*/ 1, /*active*/ 1);
    p25_sm_note_regroup_grant(p25_sm_get_ctx(), sg1);
    if (ch2 != 0) {
        p25_patch_update(state, sg2, /*is_patch*/ 1, /*active*/ 1);
        p25_sm_note_regroup_grant(p25_sm_get_ctx(), sg2);
    }
}

static uint16_t
tsbk_u16(const uint8_t tsbk_byte[TSBK_BYTES_PER_BLOCK], int offset) {
    return (uint16_t)((tsbk_byte[offset] << 8) | tsbk_byte[offset + 1]);
}

static int
tsbk_u24(const uint8_t tsbk_byte[TSBK_BYTES_PER_BLOCK], int offset) {
    return (tsbk_byte[offset] << 16) | (tsbk_byte[offset + 1] << 8) | tsbk_byte[offset + 2];
}

static int
tsbk_channel_is_present(uint16_t channel) {
    return channel != 0xFFFFU;
}

static int
tsbk_can_tune_data_grant(const dsd_opts* opts, dsd_state* state, long int freq) {
    if (!opts || !state || opts->trunk_enable != 1 || opts->trunk_is_tuned != 0 || freq == 0) {
        return 0;
    }
    p25_sm_seed_cc_from_current_tuner_if_unknown(opts, state);
    return state->p25_cc_freq != 0;
}

static int
tsbk_handle_individual_data_channel_grant(dsd_opts* opts, dsd_state* state,
                                          const uint8_t tsbk_byte[TSBK_BYTES_PER_BLOCK]) {
    uint16_t channel = tsbk_u16(tsbk_byte, 2);
    int target = tsbk_u24(tsbk_byte, 4);
    int source = tsbk_u24(tsbk_byte, 7);
    long int freq = 0;
    DSD_FPRINTF(stderr, "\n Individual Data Channel Grant - Obsolete");
    DSD_FPRINTF(stderr, "\n  CHAN [%04X] Target [%d] Source [%d]", channel, target, source);
    if (tsbk_channel_is_present(channel)) {
        freq = process_channel_to_freq(opts, state, channel);
    }
    if (opts && state && opts->trunk_enable == 1 && tsbk_channel_is_present(channel) && freq != 0) {
        dsd_tg_policy_decision decision;
        if (dsd_tg_policy_evaluate_private_call(opts, state, p25_source_id_subscriber_or_zero((uint32_t)source),
                                                (uint32_t)target, 0, 1, &decision)
                != 0
            || !decision.tune_allowed) {
            return 1;
        }
        if (tsbk_can_tune_data_grant(opts, state, freq)) {
            p25_sm_event_t ev = p25_sm_ev_indiv_data_grant(channel, 0, target, source, P25_SM_SVC_UNKNOWN);
            ev.identity_checked = P25_SM_IDENTITY_CHECKED_ALL; // the TSBK passed its CRC-16
            p25_sm_event(p25_sm_get_ctx(), opts, state, &ev);
        }
    }
    return 1;
}

static int
tsbk_handle_group_data_channel_grant(dsd_opts* opts, dsd_state* state, const uint8_t tsbk_byte[TSBK_BYTES_PER_BLOCK]) {
    uint8_t svc_bits = tsbk_byte[2];
    uint16_t channel = tsbk_u16(tsbk_byte, 3);
    uint16_t group = tsbk_u16(tsbk_byte, 5);
    int src = tsbk_u24(tsbk_byte, 7);
    long int freq = 0;
    DSD_FPRINTF(stderr, "\n Group Data Channel Grant - Obsolete");
    DSD_FPRINTF(stderr, "\n  SVC [%02X] CHAN [%04X] Group [%d][%04X] Source [%d]", svc_bits, channel, group, group,
                src);
    if (tsbk_channel_is_present(channel)) {
        freq = process_channel_to_freq(opts, state, channel);
    }
    if (tsbk_channel_is_present(channel) && tsbk_can_tune_data_grant(opts, state, freq)) {
        p25_sm_event_t ev = p25_sm_ev_group_data_grant(channel, 0, group, src, svc_bits);
        ev.identity_checked = P25_SM_IDENTITY_CHECKED_ALL; // the TSBK passed its CRC-16
        p25_sm_event(p25_sm_get_ctx(), opts, state, &ev);
    }
    return 1;
}

static int
tsbk_handle_group_data_channel_announcement(const dsd_opts* opts, dsd_state* state,
                                            const uint8_t tsbk_byte[TSBK_BYTES_PER_BLOCK]) {
    uint16_t channel_a = tsbk_u16(tsbk_byte, 2);
    uint16_t group_a = tsbk_u16(tsbk_byte, 4);
    uint16_t channel_b = tsbk_u16(tsbk_byte, 6);
    uint16_t group_b = tsbk_u16(tsbk_byte, 8);
    DSD_FPRINTF(stderr, "\n Group Data Channel Announcement - Obsolete");
    DSD_FPRINTF(stderr, "\n  CHAN-A [%04X] Group-A [%d][%04X] CHAN-B [%04X] Group-B [%d][%04X]", channel_a, group_a,
                group_a, channel_b, group_b, group_b);
    if (channel_a != 0) {
        (void)process_channel_to_freq(opts, state, channel_a);
    }
    if (channel_b != 0) {
        (void)process_channel_to_freq(opts, state, channel_b);
    }
    return 1;
}

static int
tsbk_handle_group_data_channel_announcement_explicit(const dsd_opts* opts, dsd_state* state,
                                                     const uint8_t tsbk_byte[TSBK_BYTES_PER_BLOCK]) {
    uint8_t svc = tsbk_byte[2];
    uint8_t reserved = tsbk_byte[3];
    uint16_t channel_t = tsbk_u16(tsbk_byte, 4);
    uint16_t channel_r = tsbk_u16(tsbk_byte, 6);
    uint16_t group = tsbk_u16(tsbk_byte, 8);
    DSD_FPRINTF(stderr, "\n Group Data Channel Announcement Explicit - Obsolete");
    DSD_FPRINTF(stderr, "\n  SVC [%02X] RES [%02X] CHAN-T [%04X] CHAN-R [%04X] Group [%d][%04X]", svc, reserved,
                channel_t, channel_r, group, group);
    if (channel_t != 0) {
        (void)process_channel_to_freq(opts, state, channel_t);
    }
    if (channel_r != 0) {
        (void)process_channel_to_freq(opts, state, channel_r);
    }
    return 1;
}

static int
tsbk_handle_standard_osp_data_channel(dsd_opts* opts, dsd_state* state, const uint8_t tsbk_byte[TSBK_BYTES_PER_BLOCK]) {
    uint8_t opcode = (uint8_t)(tsbk_byte[0] & 0x3F);

    switch (opcode) {
        case 0x10: return tsbk_handle_individual_data_channel_grant(opts, state, tsbk_byte);
        case 0x11: return tsbk_handle_group_data_channel_grant(opts, state, tsbk_byte);
        case 0x12: return tsbk_handle_group_data_channel_announcement(opts, state, tsbk_byte);
        case 0x13: return tsbk_handle_group_data_channel_announcement_explicit(opts, state, tsbk_byte);
        default: break;
    }
    return 0;
}

static void
tsbk_handle_mfid90_extended_function(dsd_state* state, const uint8_t tsbk_byte[TSBK_BYTES_PER_BLOCK]) {
    int class_id = tsbk_byte[2];
    int operand = tsbk_byte[3];
    int argument = tsbk_u24(tsbk_byte, 4);
    int target = tsbk_u24(tsbk_byte, 7);
    int sg = argument & 0xFFFF;

    DSD_FPRINTF(stderr, "\n MFID90 (Moto) Extended Function Command\n");
    DSD_FPRINTF(stderr, "  Class [%02X] Operand [%02X] Arg [%06X] Target [%d]", class_id, operand, argument, target);
    if (class_id == 0x02 && operand == 0x00) {
        DSD_FPRINTF(stderr, " Create Supergroup");
        if (sg != 0) {
            p25_patch_prepare_grg_update(state, sg, /*is_patch*/ 1, /*active*/ 1, /*ssn*/ -1);
            if (target != 0) {
                p25_patch_add_wuid(state, sg, (uint32_t)target);
            }
        }
    } else if (class_id == 0x02 && operand == 0x01) {
        DSD_FPRINTF(stderr, " Cancel Supergroup");
        if (sg != 0) {
            p25_patch_clear_sg(state, sg);
        }
    }
    DSD_FPRINTF(stderr, "\n");
}

static void
tsbk_handle_mfid90_traffic_channel_id(const uint8_t tsbk_byte[TSBK_BYTES_PER_BLOCK]) {
    DSD_FPRINTF(stderr, "\n MFID90 (Moto) Traffic Channel ID\n");
    DSD_FPRINTF(stderr, "  MSG: %02X%02X%02X%02X%02X%02X%02X%02X\n", tsbk_byte[2], tsbk_byte[3], tsbk_byte[4],
                tsbk_byte[5], tsbk_byte[6], tsbk_byte[7], tsbk_byte[8], tsbk_byte[9]);
}

static void
tsbk_handle_mfid90_queued_deny(const dsd_opts* opts, dsd_state* state, const uint8_t tsbk_byte[TSBK_BYTES_PER_BLOCK],
                               int is_deny) {
    int has_additional = ((tsbk_byte[2] & 0x80) != 0);
    int svc_type = tsbk_byte[2] & 0x3F;
    int reason_code = tsbk_byte[3];
    int addl_info = tsbk_u24(tsbk_byte, 4);
    int target_addr = tsbk_u24(tsbk_byte, 7);
    const char* reason_str =
        dsd_ua_reason_text(is_deny ? DSD_UA_REASON_P25_DENY : DSD_UA_REASON_P25_QUEUED, (uint16_t)reason_code);

    DSD_FPRINTF(stderr, "\n MFID90 (Moto) %s Response\n", is_deny ? "Deny" : "Queued");
    DSD_FPRINTF(stderr, "  SVC [%02X] Reason [%s]", svc_type, reason_str);
    if (has_additional) {
        DSD_FPRINTF(stderr, " Addl [%06X]", addl_info);
        char notice[DSD_RECENT_ACTIVITY_TEXT_SIZE];
        DSD_SNPRINTF(notice, sizeof notice, "MOT %s Target: %d Reason: %s Info: %06X; ", is_deny ? "DENY" : "QUEUED",
                     target_addr, reason_str, addl_info);
        tsbk_publish_activity(state, DSD_CALL_KIND_DATA, (uint64_t)target_addr, 0U, 0U, 0, notice);
    } else {
        char notice[DSD_RECENT_ACTIVITY_TEXT_SIZE];
        DSD_SNPRINTF(notice, sizeof notice, "MOT %s Target: %d Reason: %s; ", is_deny ? "DENY" : "QUEUED", target_addr,
                     reason_str);
        tsbk_publish_activity(state, DSD_CALL_KIND_DATA, (uint64_t)target_addr, 0U, 0U, 0, notice);
    }
    DSD_FPRINTF(stderr, " Target [%d]\n", target_addr);

    /* Counted and shown only: the response answers some unit's request and names no assignment, so the carrier being
       followed stays (the acquisition watchdog ends one that never carries voice), as on the standard Deny/Queued
       path (p25p2_vpdu.c). */
    if (opts) {
        if (is_deny) {
            state->p25_sm_deny_count++;
        } else {
            state->p25_sm_queued_count++;
        }
    }
    /* The TSBK passed its CRC: tsbk_dispatch_message() dispatches no other. */
    const p25_ua_origin origin = {opts, state, 0U, 0U, 1U};
    const p25_ua_response response = {(uint8_t)is_deny,        (uint8_t)svc_type,   (uint8_t)reason_code,
                                      (uint8_t)has_additional, (uint32_t)addl_info, (uint32_t)target_addr};
    p25_ua_deny_queued(&origin, &response);
}

static void
tsbk_handle_mfid90_ack(dsd_state* state, const uint8_t tsbk_byte[TSBK_BYTES_PER_BLOCK]) {
    int svc_type = tsbk_byte[2] & 0x3F;
    int source = tsbk_u24(tsbk_byte, 4);
    int target = tsbk_u24(tsbk_byte, 7);

    DSD_FPRINTF(stderr, "\n MFID90 (Moto) Acknowledge Response\n");
    DSD_FPRINTF(stderr, "  Service [%02X] Source [%d] Target [%d]\n", svc_type, source, target);
    char notice[DSD_RECENT_ACTIVITY_TEXT_SIZE];
    DSD_SNPRINTF(notice, sizeof notice, "MOT ACK Target: %d Source: %d Service: %02X; ", target, source, svc_type);
    tsbk_publish_activity(state, DSD_CALL_KIND_DATA, (uint64_t)target, (uint64_t)source, 0U, 0, notice);
}

static void
tsbk_handle_mfid90_scan_marker(const uint8_t tsbk_byte[TSBK_BYTES_PER_BLOCK]) {
    int mk = (tsbk_byte[2] >> 4) & 0x0F;
    int ms = tsbk_byte[3];
    int value = (tsbk_byte[4] << 8) | tsbk_byte[5];
    DSD_FPRINTF(stderr, "\n MFID90 (Moto) Scan Marker Broadcast\n");
    DSD_FPRINTF(stderr, "  MK: %d MS: %d Value: %d\n", mk, ms, value);
}

static void
tsbk_handle_mfid90_emergency(const uint8_t tsbk_byte[TSBK_BYTES_PER_BLOCK]) {
    int source = (tsbk_byte[7] << 16) | (tsbk_byte[8] << 8) | tsbk_byte[9];
    DSD_FPRINTF(stderr, "\n MFID90 (Moto) Emergency Alarm Activation\n");
    DSD_FPRINTF(stderr, "  Source: %d", source);
    DSD_FPRINTF(stderr, " %s** EMERGENCY **%s\n", KRED, KYEL);
}

static void
tsbk_handle_mfid90_base_station_id(const dsd_opts* opts, const dsd_state* state,
                                   const uint8_t tsbk_byte[TSBK_BYTES_PER_BLOCK]) {
    char cwid[9];
    uint16_t channel = 0;
    (void)p25_mfid90_base_station_id_decode(tsbk_byte, cwid, sizeof cwid, &channel);

    DSD_FPRINTF(stderr, "\n MFID90 (Moto) Control Channel Base Station ID\n");
    DSD_FPRINTF(stderr, "  CHAN [%04X]", channel);
    if (channel != 0) {
        char suf[32];
        p25_format_chan_suffix(state, channel, -1, suf, sizeof suf);
        DSD_FPRINTF(stderr, "%s", suf);
        if (state && channel < DSD_TRUNK_CHAN_MAP_SIZE && state->trunk_chan_map[channel] > 0) {
            DSD_FPRINTF(stderr, " Freq: %.6lf MHz", (double)state->trunk_chan_map[channel] / 1000000.0);
        }
    }
    if (cwid[0] != '\0') {
        DSD_FPRINTF(stderr, " CWID: %s", cwid);
    } else {
        DSD_FPRINTF(stderr, " CWID: none");
    }
    if (opts && state && opts->frontend_display.show_p25_callsign_decode
        && (state->p2_wacn != 0 || state->p2_sysid != 0)) {
        char callsign[7];
        p25_wacn_sysid_to_callsign((uint32_t)state->p2_wacn, (uint16_t)state->p2_sysid, callsign);
        DSD_FPRINTF(stderr, " Network Callsign: %s", callsign);
    }
    DSD_FPRINTF(stderr, "\n");
}

static void
tsbk_handle_mfid90_display_raw(const char* label, const uint8_t tsbk_byte[TSBK_BYTES_PER_BLOCK]) {
    DSD_FPRINTF(stderr, "\n MFID90 (Moto) %s\n", label);
    DSD_FPRINTF(stderr, "  MSG: %02X%02X%02X%02X%02X%02X%02X%02X\n", tsbk_byte[2], tsbk_byte[3], tsbk_byte[4],
                tsbk_byte[5], tsbk_byte[6], tsbk_byte[7], tsbk_byte[8], tsbk_byte[9]);
}

static int
tsbk_mfid90_data_channel_valid(uint16_t channel) {
    return (((channel >> 12) & 0x0F) != 0x0F) && ((channel & 0x0FFF) != 0x0FFF);
}

static void
tsbk_mfid90_print_data_channel(const dsd_state* state, const char* label, uint16_t channel, long int frequency,
                               const char* prefix) {
    char suffix[32];
    p25_format_chan_suffix(state, channel, -1, suffix, sizeof suffix);
    DSD_FPRINTF(stderr, "%s%s [%04X]%s", prefix, label, channel, suffix);
    if (frequency > 0) {
        DSD_FPRINTF(stderr, " Freq: %.6lf MHz", (double)frequency / 1000000.0);
    }
}

static void
tsbk_mfid90_build_data_notice(const dsd_state* state, uint16_t downlink, int downlink_valid, uint16_t uplink,
                              int uplink_valid, char notice[DSD_RECENT_ACTIVITY_TEXT_SIZE]) {
    if (!downlink_valid && !uplink_valid) {
        DSD_SNPRINTF(notice, DSD_RECENT_ACTIVITY_TEXT_SIZE, "MOT TDMA Data: Not Active; ");
        return;
    }
    if (downlink_valid && uplink_valid) {
        char downlink_suffix[32];
        char uplink_suffix[32];
        p25_format_chan_suffix(state, downlink, -1, downlink_suffix, sizeof downlink_suffix);
        p25_format_chan_suffix(state, uplink, -1, uplink_suffix, sizeof uplink_suffix);
        DSD_SNPRINTF(notice, DSD_RECENT_ACTIVITY_TEXT_SIZE, "MOT TDMA Data: DL %04X%s UL %04X%s; ", downlink,
                     downlink_suffix, uplink, uplink_suffix);
        return;
    }

    const uint16_t channel = downlink_valid ? downlink : uplink;
    char suffix[32];
    p25_format_chan_suffix(state, channel, -1, suffix, sizeof suffix);
    DSD_SNPRINTF(notice, DSD_RECENT_ACTIVITY_TEXT_SIZE, "MOT TDMA Data: %04X%s; ", channel, suffix);
}

static void
tsbk_handle_mfid90_tdma_data_channel(const dsd_opts* opts, dsd_state* state,
                                     const uint8_t tsbk_byte[TSBK_BYTES_PER_BLOCK]) {
    uint16_t downlink = tsbk_u16(tsbk_byte, 4);
    uint16_t uplink = tsbk_u16(tsbk_byte, 6);
    int downlink_valid = tsbk_mfid90_data_channel_valid(downlink);
    int uplink_valid = tsbk_mfid90_data_channel_valid(uplink);
    long int downlink_freq = downlink_valid ? process_channel_to_freq(opts, state, downlink) : 0;
    long int uplink_freq = uplink_valid ? process_channel_to_freq(opts, state, uplink) : 0;

    DSD_FPRINTF(stderr, "\n MFID90 (Moto) TDMA Data Channel\n");
    if (downlink_valid) {
        tsbk_mfid90_print_data_channel(state, "DL", downlink, downlink_freq, "  ");
    }
    if (uplink_valid) {
        tsbk_mfid90_print_data_channel(state, "UL", uplink, uplink_freq, downlink_valid ? " " : "  ");
    }
    char notice[DSD_RECENT_ACTIVITY_TEXT_SIZE];
    if (!downlink_valid && !uplink_valid) {
        DSD_FPRINTF(stderr, "  Not Active");
    }
    tsbk_mfid90_build_data_notice(state, downlink, downlink_valid, uplink, uplink_valid, notice);
    const uint16_t activity_channel = downlink_valid ? downlink : (uplink_valid ? uplink : 0U);
    const long int activity_freq = downlink_valid ? downlink_freq : uplink_freq;
    tsbk_publish_activity(state, DSD_CALL_KIND_DATA, 0U, 0U, activity_channel, activity_freq, notice);
    DSD_FPRINTF(stderr, "\n");
}

static int
tsbk_handle_mfid90_regroup_grants(dsd_opts* opts, dsd_state* state, const uint8_t tsbk_byte[TSBK_BYTES_PER_BLOCK],
                                  int opcode) {
    switch (opcode) {
        case 0x00: tsbk_handle_mfid90_regroup_add_del(state, tsbk_byte, 1); break;
        case 0x01: tsbk_handle_mfid90_regroup_add_del(state, tsbk_byte, 0); break;
        case 0x02: tsbk_handle_mfid90_grant(opts, state, tsbk_byte); break;
        case 0x03: tsbk_handle_mfid90_grant_update(opts, state, tsbk_byte); break;
        case 0x04: tsbk_handle_mfid90_extended_function(state, tsbk_byte); break;
        case 0x05: tsbk_handle_mfid90_traffic_channel_id(tsbk_byte); break;
        default: return 0;
    }
    return 1;
}

static int
tsbk_handle_mfid90_responses(const dsd_opts* opts, dsd_state* state, const uint8_t tsbk_byte[TSBK_BYTES_PER_BLOCK],
                             int opcode) {
    switch (opcode) {
        case 0x06: tsbk_handle_mfid90_queued_deny(opts, state, tsbk_byte, /*is_deny*/ 0); break;
        case 0x07: tsbk_handle_mfid90_queued_deny(opts, state, tsbk_byte, /*is_deny*/ 1); break;
        case 0x08: tsbk_handle_mfid90_ack(state, tsbk_byte); break;
        case 0x09: tsbk_handle_mfid90_scan_marker(tsbk_byte); break;
        case 0x0A: tsbk_handle_mfid90_emergency(tsbk_byte); break;
        case 0x0B: tsbk_handle_mfid90_base_station_id(opts, state, tsbk_byte); break;
        default: return 0;
    }
    return 1;
}

static void
tsbk_handle_mfid90_misc(const dsd_opts* opts, dsd_state* state, const uint8_t tsbk_byte[TSBK_BYTES_PER_BLOCK],
                        int opcode) {
    switch (opcode) {
        case 0x0E: tsbk_handle_mfid90_display_raw("Control Channel Planned Shutdown", tsbk_byte); break;
        case 0x0F: tsbk_handle_mfid90_display_raw("Opcode 15", tsbk_byte); break;
        case 0x16: tsbk_handle_mfid90_tdma_data_channel(opts, state, tsbk_byte); break;
        default: break;
    }
}

static void
tsbk_handle_mfid90(dsd_opts* opts, dsd_state* state, const uint8_t tsbk_byte[TSBK_BYTES_PER_BLOCK]) {
    int opcode = tsbk_byte[0] & 0x3F;
    DSD_FPRINTF(stderr, "%s", KYEL);
    if (!tsbk_handle_mfid90_regroup_grants(opts, state, tsbk_byte, opcode)
        && !tsbk_handle_mfid90_responses(opts, state, tsbk_byte, opcode)) {
        tsbk_handle_mfid90_misc(opts, state, tsbk_byte, opcode);
    }
    DSD_FPRINTF(stderr, "%s", KNRM);
}

static void
tsbk_handle_mfid_a4(dsd_state* state, const uint8_t tsbk_byte[TSBK_BYTES_PER_BLOCK]) {
    if ((tsbk_byte[0] & 0x3F) != 0x30) {
        return;
    }

    int sg = (tsbk_byte[3] << 8) | tsbk_byte[4];
    int key = (tsbk_byte[5] << 8) | tsbk_byte[6];
    int alg = tsbk_byte[7];
    int wgid = (tsbk_byte[8] << 8) | tsbk_byte[9];
    int wuid = (tsbk_byte[7] << 16) | (tsbk_byte[8] << 8) | tsbk_byte[9];
    int tga = tsbk_byte[2] >> 5;
    int ssn = tsbk_byte[2] & 0x1F;
    int is_patch = ((tga & 0x4) == 0) ? 1 : 0;
    int active = (tga & 0x1) ? 1 : 0;
    DSD_FPRINTF(stderr, "%s", KYEL);
    DSD_FPRINTF(stderr, "\n MFID A4 (Harris) Group Regroup Explicit Encryption Command\n");
    DSD_FPRINTF(stderr, "  SG: %d; KEY ID: %04X; ", sg, key);
    if ((tga & 0x2) == 2) {
        DSD_FPRINTF(stderr, "ALG: %02X; WGID: %d; ", alg, wgid);
    } else {
        DSD_FPRINTF(stderr, "WUID: %d; ", wuid);
    }
    DSD_FPRINTF(stderr, (tga & 0x4) ? " Simulselect" : " Patch");
    DSD_FPRINTF(stderr, (tga & 0x1) ? " Active;" : " Inactive;");
    DSD_FPRINTF(stderr, " SSN: %02d \n", ssn);
    if (!p25_patch_prepare_grg_update(state, sg, is_patch, active, ssn)) {
        return;
    }
    if ((tga & 0x2) == 2) {
        if (wgid != 0) {
            p25_patch_add_wgid(state, sg, wgid);
        }
        p25_patch_set_kas(state, sg, key, alg, ssn);
    } else {
        if (wuid != 0) {
            p25_patch_add_wuid(state, sg, (uint32_t)wuid);
        }
        p25_patch_set_kas(state, sg, key, -1, ssn);
    }
}

static uint32_t
tsbk_wacn_from_24(const uint8_t tsbk_byte[TSBK_BYTES_PER_BLOCK]) {
    return ((uint32_t)tsbk_byte[3] << 12) | ((uint32_t)tsbk_byte[4] << 4) | ((uint32_t)tsbk_byte[5] >> 4);
}

static uint16_t
tsbk_sys_from_44(const uint8_t tsbk_byte[TSBK_BYTES_PER_BLOCK]) {
    return (uint16_t)(((uint16_t)(tsbk_byte[5] & 0x0F) << 8) | (uint16_t)tsbk_byte[6]);
}

static void
tsbk_isp_print_src_tgt(const char* label, const uint8_t tsbk_byte[TSBK_BYTES_PER_BLOCK], const char* target_label) {
    int target = tsbk_u24(tsbk_byte, 4);
    int source = tsbk_u24(tsbk_byte, 7);
    DSD_FPRINTF(stderr, "\n %s (ISP protected/inbound)", label);
    DSD_FPRINTF(stderr, " FM [%d] %s [%d]", source, target_label ? target_label : "TO", target);
}

static void
tsbk_isp_print_group_request(const char* label, const uint8_t tsbk_byte[TSBK_BYTES_PER_BLOCK], int has_service) {
    int svc = tsbk_byte[2];
    int group = tsbk_u16(tsbk_byte, 5);
    int source = tsbk_u24(tsbk_byte, 7);
    DSD_FPRINTF(stderr, "\n %s (ISP protected/inbound)", label);
    DSD_FPRINTF(stderr, " FM [%d] Group [%d][%04X]", source, group, group);
    if (has_service) {
        DSD_FPRINTF(stderr, " SVC [%02X]", svc);
    }
}

static void
tsbk_isp_print_status(const char* label, const uint8_t tsbk_byte[TSBK_BYTES_PER_BLOCK], int has_status) {
    int target = tsbk_u24(tsbk_byte, 4);
    int source = tsbk_u24(tsbk_byte, 7);
    DSD_FPRINTF(stderr, "\n %s (ISP protected/inbound)", label);
    DSD_FPRINTF(stderr, " FM [%d] TO [%d]", source, target);
    if (has_status) {
        /* The Status field's first octet is the User Status, the second the Unit Status (TIA-102.AABC-D §2.3.29). */
        DSD_FPRINTF(stderr, " USER STATUS [%02X] UNIT STATUS [%02X]", tsbk_byte[2], tsbk_byte[3]);
    }
}

static void
tsbk_isp_print_wacn_sys_src(const char* label, const uint8_t tsbk_byte[TSBK_BYTES_PER_BLOCK]) {
    uint32_t wacn = tsbk_wacn_from_24(tsbk_byte);
    uint16_t sysid = tsbk_sys_from_44(tsbk_byte);
    int source = tsbk_u24(tsbk_byte, 7);
    DSD_FPRINTF(stderr, "\n %s (ISP protected/inbound)", label);
    DSD_FPRINTF(stderr, " FM [%d] WACN [%05X] SYSID [%03X]", source, wacn, sysid);
}

static int
tsbk_handle_isp_service_messages(uint8_t opcode, const uint8_t tsbk_byte[TSBK_BYTES_PER_BLOCK]) {
    switch (opcode) {
        case 0x00: tsbk_isp_print_group_request("Group Voice Service Request", tsbk_byte, 1); return 1;
        case 0x04:
            tsbk_isp_print_src_tgt("Unit-to-Unit Voice Service Request", tsbk_byte, "TO");
            DSD_FPRINTF(stderr, " SVC [%02X]", tsbk_byte[2]);
            return 1;
        case 0x05:
            tsbk_isp_print_src_tgt("Unit-to-Unit Answer Response", tsbk_byte, "TO");
            DSD_FPRINTF(stderr, " SVC [%02X] RESPONSE [%02X]", tsbk_byte[2], tsbk_byte[3]);
            return 1;
        case 0x08:
            tsbk_isp_print_src_tgt("Telephone Interconnect Explicit Dial Request", tsbk_byte, "TO");
            DSD_FPRINTF(stderr, " SVC [%02X]", tsbk_byte[2]);
            return 1;
        case 0x09:
            tsbk_isp_print_src_tgt("Telephone Interconnect PSTN Request", tsbk_byte, "TO");
            DSD_FPRINTF(stderr, " SVC [%02X]", tsbk_byte[2]);
            return 1;
        case 0x0A:
            tsbk_isp_print_src_tgt("Telephone Interconnect Answer Response", tsbk_byte, "TO");
            DSD_FPRINTF(stderr, " SVC [%02X] RESPONSE [%02X]", tsbk_byte[2], tsbk_byte[3]);
            return 1;
        case 0x10:
            tsbk_isp_print_src_tgt("Individual Data Service Request", tsbk_byte, "TO");
            DSD_FPRINTF(stderr, " SVC [%02X]", tsbk_byte[2]);
            return 1;
        case 0x11: tsbk_isp_print_group_request("Group Data Service Request", tsbk_byte, 1); return 1;
        case 0x12:
            DSD_FPRINTF(stderr, "\n SNDCP Data Channel Request (ISP protected/inbound)");
            DSD_FPRINTF(stderr, " FM [%d] DSO [%02X] DAC [%04X]", tsbk_u24(tsbk_byte, 7), tsbk_byte[2],
                        tsbk_u16(tsbk_byte, 3));
            return 1;
        case 0x13:
            DSD_FPRINTF(stderr, "\n SNDCP Data Page Response (ISP protected/inbound)");
            DSD_FPRINTF(stderr, " FM [%d] DSO [%02X] RESPONSE [%02X] DAC [%04X]", tsbk_u24(tsbk_byte, 7), tsbk_byte[2],
                        tsbk_byte[3], tsbk_u16(tsbk_byte, 4));
            return 1;
        case 0x14:
            DSD_FPRINTF(stderr, "\n SNDCP Reconnect Request (ISP protected/inbound)");
            DSD_FPRINTF(stderr, " FM [%d] DSO [%02X] DAC [%04X] DATA_TO_SEND [%d]", tsbk_u24(tsbk_byte, 7),
                        tsbk_byte[2], tsbk_u16(tsbk_byte, 3), (tsbk_byte[5] & 0x80) ? 1 : 0);
            return 1;
        default: return 0;
    }
}

static int
tsbk_handle_isp_status_control_messages(uint8_t opcode, const uint8_t tsbk_byte[TSBK_BYTES_PER_BLOCK]) {
    switch (opcode) {
        case 0x18: tsbk_isp_print_status("Status Update Request", tsbk_byte, 1); return 1;
        case 0x19: tsbk_isp_print_status("Status Query Response", tsbk_byte, 1); return 1;
        case 0x1A: tsbk_isp_print_status("Status Query Request", tsbk_byte, 0); return 1;
        case 0x1C:
            tsbk_isp_print_src_tgt("Message Update Request", tsbk_byte, "TO");
            DSD_FPRINTF(stderr, " SHORT DATA [%04X]", tsbk_u16(tsbk_byte, 2));
            return 1;
        case 0x1F: tsbk_isp_print_src_tgt("Call Alert Request", tsbk_byte, "TO"); return 1;
        case 0x20:
            tsbk_isp_print_src_tgt("Unit Acknowledge Response", tsbk_byte, "TO");
            DSD_FPRINTF(stderr, " ACK SVC [%02X]", tsbk_byte[2] & 0x3F);
            return 1;
        case 0x23:
            DSD_FPRINTF(stderr, "\n Cancel Service Request (ISP protected/inbound)");
            DSD_FPRINTF(stderr, " FM [%d] VALID [%d] SVC [%02X] REASON [%02X] INFO [%06X]", tsbk_u24(tsbk_byte, 7),
                        (tsbk_byte[2] & 0x80) ? 1 : 0, tsbk_byte[2] & 0x3F, tsbk_byte[3], tsbk_u24(tsbk_byte, 4));
            return 1;
        case 0x24:
            DSD_FPRINTF(stderr, "\n Extended Function Response (ISP protected/inbound)");
            DSD_FPRINTF(stderr, " FM [%d] FUNC [%04X] ARG [%06X]", tsbk_u24(tsbk_byte, 7), tsbk_u16(tsbk_byte, 2),
                        tsbk_u24(tsbk_byte, 4));
            return 1;
        case 0x27: {
            int group = tsbk_u16(tsbk_byte, 5);
            int source = tsbk_u24(tsbk_byte, 7);
            DSD_FPRINTF(stderr, "\n Emergency Alarm Request (ISP protected/inbound)");
            DSD_FPRINTF(stderr, " Source [%d] Group [%d][%04X]", source, group, group);
            DSD_FPRINTF(stderr, " %s** EMERGENCY **%s", KRED, KYEL);
            return 1;
        }
        default: return 0;
    }
}

static int
tsbk_handle_isp_registration_messages(uint8_t opcode, const uint8_t tsbk_byte[TSBK_BYTES_PER_BLOCK]) {
    switch (opcode) {
        case 0x28: {
            int sysid = ((tsbk_byte[3] & 0x0F) << 8) | tsbk_byte[4];
            int group = tsbk_u16(tsbk_byte, 5);
            int source = tsbk_u24(tsbk_byte, 7);
            DSD_FPRINTF(stderr, "\n Group Affiliation Request (ISP protected/inbound)");
            DSD_FPRINTF(stderr, " FM [%d] SYSID [%03X] Group [%d][%04X]", source, sysid, group, group);
            return 1;
        }
        case 0x29:
            DSD_FPRINTF(stderr, "\n Group Affiliation Query Response (ISP protected/inbound)");
            DSD_FPRINTF(stderr, " FM [%d] Announcement Group [%d][%04X] Group [%d][%04X]", tsbk_u24(tsbk_byte, 7),
                        tsbk_u16(tsbk_byte, 3), tsbk_u16(tsbk_byte, 3), tsbk_u16(tsbk_byte, 5), tsbk_u16(tsbk_byte, 5));
            return 1;
        case 0x2B: tsbk_isp_print_wacn_sys_src("Unit De-Registration Request", tsbk_byte); return 1;
        case 0x2C:
            tsbk_isp_print_wacn_sys_src("Unit Registration Request", tsbk_byte);
            DSD_FPRINTF(stderr, " EMERGENCY [%d] CAPABILITY [%02X]", (tsbk_byte[2] & 0x80) ? 1 : 0,
                        tsbk_byte[2] & 0x7F);
            return 1;
        case 0x2D:
            DSD_FPRINTF(stderr, "\n Location Registration Request (ISP protected/inbound)");
            DSD_FPRINTF(stderr, " FM [%d] EMERGENCY [%d] CAPABILITY [%02X] LRA [%02X] Group [%d][%04X]",
                        tsbk_u24(tsbk_byte, 7), (tsbk_byte[2] & 0x80) ? 1 : 0, tsbk_byte[2] & 0x7F, tsbk_byte[4],
                        tsbk_u16(tsbk_byte, 5), tsbk_u16(tsbk_byte, 5));
            return 1;
        case 0x30: tsbk_isp_print_wacn_sys_src("Protection Parameter Request", tsbk_byte); return 1;
        case 0x32: tsbk_isp_print_wacn_sys_src("Identifier/Frequency Band Update Request", tsbk_byte); return 1;
        default: return 0;
    }
}

static int
tsbk_handle_isp_auth_roaming_messages(uint8_t opcode, const uint8_t tsbk_byte[TSBK_BYTES_PER_BLOCK]) {
    switch (opcode) {
        case 0x2E:
        case 0x2F:
            tsbk_isp_print_src_tgt(opcode == 0x2E ? "Authentication Query (obsolete)"
                                                  : "Authentication Response (obsolete)",
                                   tsbk_byte, "TO");
            return 1;
        case 0x36: tsbk_isp_print_src_tgt("Roaming Address Request", tsbk_byte, "TO"); return 1;
        case 0x37:
            tsbk_isp_print_wacn_sys_src("Roaming Address Response", tsbk_byte);
            DSD_FPRINTF(stderr, " MSN [%d] FINAL [%d]", tsbk_byte[2] & 0x0F, (tsbk_byte[2] & 0x80) ? 1 : 0);
            return 1;
        case 0x38:
        case 0x39:
        case 0x3A:
        case 0x3B:
            DSD_FPRINTF(stderr, "\n Authentication Message (ISP protected/inbound)");
            DSD_FPRINTF(stderr, " OP [%02X] SRC [%d] DATA [%02X%02X%02X%02X%02X%02X%02X%02X]", opcode,
                        tsbk_u24(tsbk_byte, 7), tsbk_byte[2], tsbk_byte[3], tsbk_byte[4], tsbk_byte[5], tsbk_byte[6],
                        tsbk_byte[7], tsbk_byte[8], tsbk_byte[9]);
            return 1;
        default: return 0;
    }
}

static void
tsbk_isp_print_unsupported(uint8_t opcode, const uint8_t tsbk_byte[TSBK_BYTES_PER_BLOCK]) {
    DSD_FPRINTF(stderr, "\n Unsupported ISP opcode (protected/inbound) OP [%02X]", opcode);
    DSD_FPRINTF(stderr, " DATA [%02X%02X%02X%02X%02X%02X%02X%02X]", tsbk_byte[2], tsbk_byte[3], tsbk_byte[4],
                tsbk_byte[5], tsbk_byte[6], tsbk_byte[7], tsbk_byte[8], tsbk_byte[9]);
}

static void
tsbk_handle_isp_messages(const uint8_t tsbk_byte[TSBK_BYTES_PER_BLOCK]) {
    uint8_t opcode = (uint8_t)(tsbk_byte[0] & 0x3F);
    DSD_FPRINTF(stderr, "%s", KYEL);

    /*
     * Standard protected TSBKs carry inbound ISP messages. Field offsets below
     * mirror SDRTrunk's phase1/message/tsbk/standard/isp classes. These are
     * subscriber-to-network requests/responses, so this path logs metadata only
     * and intentionally does not retune or feed the outbound grant state machine.
     */
    int handled = tsbk_handle_isp_service_messages(opcode, tsbk_byte);
    if (!handled) {
        handled = tsbk_handle_isp_status_control_messages(opcode, tsbk_byte);
    }
    if (!handled) {
        handled = tsbk_handle_isp_registration_messages(opcode, tsbk_byte);
    }
    if (!handled) {
        handled = tsbk_handle_isp_auth_roaming_messages(opcode, tsbk_byte);
    }
    if (!handled) {
        tsbk_isp_print_unsupported(opcode, tsbk_byte);
    }
    DSD_FPRINTF(stderr, "\n");
}

static void
tsbk_handle_mfid90_isp_messages(const uint8_t tsbk_byte[TSBK_BYTES_PER_BLOCK]) {
    uint8_t opcode = (uint8_t)(tsbk_byte[0] & 0x3F);
    DSD_FPRINTF(stderr, "%s", KYEL);

    switch (opcode) {
        case 0x00: {
            uint8_t svc = tsbk_byte[2];
            uint16_t sg = tsbk_u16(tsbk_byte, 5);
            uint32_t source = (uint32_t)tsbk_u24(tsbk_byte, 7);
            DSD_FPRINTF(stderr, "\n MFID90 (Moto) Group Regroup Voice Request (ISP protected/inbound)");
            DSD_FPRINTF(stderr, " FM [%u] SG [%u][%04X] SVC [%02X]", source, sg, sg, svc);
            break;
        }
        case 0x01: {
            uint16_t function = tsbk_u16(tsbk_byte, 2);
            uint32_t argument = (uint32_t)tsbk_u24(tsbk_byte, 4);
            uint32_t source = (uint32_t)tsbk_u24(tsbk_byte, 7);
            DSD_FPRINTF(stderr, "\n MFID90 (Moto) Extended Function Response (ISP protected/inbound)");
            DSD_FPRINTF(stderr, " FM [%u] FUNC [%04X] ARG [%06X]", source, function, argument);
            break;
        }
        default:
            DSD_FPRINTF(stderr, "\n Unsupported MFID90 ISP opcode (protected/inbound) OP [%02X]", opcode);
            DSD_FPRINTF(stderr, " DATA [%02X%02X%02X%02X%02X%02X%02X%02X]", tsbk_byte[2], tsbk_byte[3], tsbk_byte[4],
                        tsbk_byte[5], tsbk_byte[6], tsbk_byte[7], tsbk_byte[8], tsbk_byte[9]);
            break;
    }

    DSD_FPRINTF(stderr, "\n%s", KNRM);
}

static void
tsbk_handle_network_status(const dsd_opts* opts, dsd_state* state, const uint8_t tsbk_byte[TSBK_BYTES_PER_BLOCK]) {
    int lra = tsbk_byte[2];
    long int wacn = (tsbk_byte[3] << 12) | (tsbk_byte[4] << 4) | (tsbk_byte[5] >> 4);
    int sysid = ((tsbk_byte[5] & 0xF) << 8) | tsbk_byte[6];
    int channel = (tsbk_byte[7] << 8) | tsbk_byte[8];
    DSD_FPRINTF(stderr, "%s", KYEL);
    DSD_FPRINTF(stderr, "\n Network Status Broadcast TSBK - Abbreviated \n");
    DSD_FPRINTF(stderr, "  LRA [%02X] WACN [%05lX] SYSID [%03X] NAC [%03llX]", lra, wacn, sysid, state->p2_cc);
    if (opts->frontend_display.show_p25_callsign_decode) {
        char callsign[7];
        p25_wacn_sysid_to_callsign((uint32_t)wacn, (uint16_t)sysid, callsign);
        DSD_FPRINTF(stderr, " [%s]", callsign);
    }
    /* The checked broadcast names the system the patch table belongs to, whatever the seed or the tuning gate below. */
    (void)dsd_p25_patch_note_system(state, (uint32_t)wacn, (uint16_t)sysid);
    long int cc_freq = process_channel_to_freq(opts, state, channel);
    int accepted_cc = p25_cc_update_primary_from_network_status(opts, state, cc_freq);
    const int cc_metadata_allowed = accepted_cc || !p25_cc_update_is_voice_tuned(opts);
    if (cc_metadata_allowed) {
        if (state->p2_hardset == 0) {
            (void)p25_update_system_identity(state, (unsigned long long)wacn, (unsigned long long)sysid);
        }

        p25_store_site_lra(state, (uint8_t)lra);
        p25_sm_set_cc_modulation(opts, state, 0, "tsbk-net-sts", cc_freq);
    }
    if (accepted_cc) {
        const long neigh[1] = {state->p25_cc_freq};
        p25_cc_record_neighbor_frequencies(opts, state, neigh, 1);
        if (!dsd_state_trunk_lcn_user_list_present(opts, state)
            && (state->trunk_lcn_freq[0] == 0 || state->trunk_lcn_freq[0] != state->p25_cc_freq)) {
            (void)dsd_state_trunk_lcn_freq_write(state, 0, state->p25_cc_freq);
        }
        p25_confirm_idens_for_current_site(state);
    } else if (cc_freq > 0) {
        DSD_FPRINTF(stderr, "\n  P25 TSBK NET_STS: ignoring CC update while voice-tuned (freq=%ld)", cc_freq);
    } else {
        DSD_FPRINTF(stderr, "\n  P25 TSBK NET_STS: ignoring invalid channel->freq (CHAN-T=%04X)", channel);
    }
    p25_search_note_network(state, (uint32_t)wacn, (uint16_t)sysid, (uint8_t)lra);
    p25_search_note_p1_network_code(state, (uint32_t)wacn, (uint16_t)sysid);
}

static void
tsbk_dispatch_message(dsd_opts* opts, dsd_state* state, const tsbk_decode_ctx_t* ctx, int err, int MFID, int protectbit,
                      unsigned long long int PDU[24]) {
    if (err != 0) {
        return;
    }

    if (protectbit == 1) {
        if (MFID < 0x2) {
            tsbk_handle_isp_messages(ctx->tsbk_byte);
        } else if (MFID == 0x90) {
            tsbk_handle_mfid90_isp_messages(ctx->tsbk_byte);
        }
        return;
    }

    if (MFID < 0x2 && PDU[1] != 0x7B) {
        if (tsbk_handle_standard_osp_data_channel(opts, state, ctx->tsbk_byte)) {
            return;
        }
        DSD_FPRINTF(stderr, "%s", KYEL);
        process_MAC_VPDU_bridged_p1(opts, state, PDU);
        DSD_FPRINTF(stderr, "%s", KNRM);
        return;
    }
    if (MFID == 0x90) {
        tsbk_handle_mfid90(opts, state, ctx->tsbk_byte);
        return;
    }
    if (MFID == 0xA4) {
        tsbk_handle_mfid_a4(state, ctx->tsbk_byte);
        return;
    }
    /* Standard opcodes apply to MFID $00/$01 alone (TIA-102.AABC): another manufacturer's opcode 0x3B is its own
       message, never a network status that could move the control channel or rename the system. */
    if (MFID < 0x2 && (ctx->tsbk_byte[0] & 0x3F) == 0x3B) {
        tsbk_handle_network_status(opts, state, ctx->tsbk_byte);
    }
}

int
processTSBK(dsd_opts* opts, dsd_state* state) {
    tsbk_prepare_frame_state(state);

    int skipdibit = 36 - 14;
    int crc_passed = 0;
    /* The last block failed its CRC with its last-block flag clear: a flag the CRC did not vouch for. */
    int unvouched_more = 0;
    for (int block = 0; block < TSBK_MAX_BLOCKS; block++) {
        tsbk_decode_ctx_t ctx;
        unsigned long long int PDU[24];
        DSD_MEMSET(PDU, 0, sizeof(PDU));
        tsbk_init_decode_ctx(&ctx);

        /* Read on behind such a flag, a TSDU that ended there took the next frame's sync and NID for its next blocks
           and lost that frame: the span its end pads with nulls says which. */
        if (unvouched_more && tsbk_read_trailing_nulls(opts, state, &skipdibit, &ctx, block)) {
            break;
        }
        int err = tsbk_decode_block(opts, state, &skipdibit, &ctx);
        /* An input interruption cut the block (a Signal search left the frame): the rest of it is erasures the reader
           stood in, which the list decoder may still fit to a CRC by chance. Neither it nor a block after it counts or
           dispatches, as on a sync loss. */
        if (state->input_interrupted) {
            break;
        }
        /* A CRC-good TSBK is Phase 1 control: an identifier with both IDEN tables resolves to its FDMA entry while it
           is noted and dispatched, whatever the stored control-channel type says. */
        const int outer_block_phase = err == 0 ? p25_block_phase_enter(DSD_P25_CC_PHASE_FDMA) : p25_block_phase();
        tsbk_update_fec_counters(opts, state, err);
        crc_passed |= err == 0;

        int MFID = ctx.tsbk_byte[1];
        int protectbit = (ctx.tsbk_byte[0] >> 6) & 0x1;
        int last_block = (ctx.tsbk_byte[0] >> 7) & 0x1;
        tsbk_build_mac_like_pdu(ctx.tsbk_byte, PDU);
        tsbk_dispatch_message(opts, state, &ctx, err, MFID, protectbit, PDU);
        p25_block_phase_leave(outer_block_phase);

        if (last_block) {
            /* The TSDU's length on air, when a block that passed its CRC says it is the last: a flag the CRC did not
               vouch for may end the read early or late (p25p1_block_unit_dibits()). */
            if (err == 0) {
                state->p25_p1_unit_dibits = p25p1_block_unit_dibits(block + 1);
            }
            break;
        }
        unvouched_more = err != 0;
    }

    DSD_FPRINTF(stderr, "%s", KNRM);
    DSD_FPRINTF(stderr, "\n");

    p25_status_accum_classify(state);

    // When on a CC, rotate the symbol out file every hour, if enabled
    rotate_symbol_out_file(opts, state);
    return crc_passed;
}
