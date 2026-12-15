// SPDX-License-Identifier: ISC
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */
/*
 * Copyright (C) 2010 DSD Author
 * GPG Key ID: 0x3F1D7FD0 (74EF 430D F7F2 0A48 FCE6  F630 FAA2 635D 3F1D 7FD0)
 *
 * Permission to use, copy, modify, and/or distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND ISC DISCLAIMS ALL WARRANTIES WITH
 * REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF MERCHANTABILITY
 * AND FITNESS.  IN NO EVENT SHALL ISC BE LIABLE FOR ANY SPECIAL, DIRECT,
 * INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES WHATSOEVER RESULTING FROM
 * LOSS OF USE, DATA OR PROFITS, WHETHER IN AN ACTION OF CONTRACT, NEGLIGENCE
 * OR OTHER TORTIOUS ACTION, ARISING OUT OF OR IN CONNECTION WITH THE USE OR
 * PERFORMANCE OF THIS SOFTWARE.
 */

#include <dsd-neo/core/bit_packing.h>

#include <dsd-neo/core/audio.h>
#include <dsd-neo/core/dibit.h>
#include <dsd-neo/core/events.h> // IWYU pragma: keep - private-source tests need the enrichment declaration
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/receive.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/protocol/p25/p25.h>
#include <dsd-neo/protocol/p25/p25_crypto.h>
#include <dsd-neo/protocol/p25/p25_lcw.h>
#include <dsd-neo/protocol/p25/p25_lsd.h>
#include <dsd-neo/protocol/p25/p25_status_symbol.h>
#include <dsd-neo/protocol/p25/p25_trunk_sm.h>
#include <dsd-neo/protocol/p25/p25p1_check_ldu.h>
#include <dsd-neo/protocol/p25/p25p1_hdu.h>
#include <dsd-neo/protocol/p25/p25p1_ldu.h>
#include <dsd-neo/protocol/p25/p25p1_soft.h>
#include <dsd-neo/runtime/colors.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"

#ifdef SOFTID
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/talkgroup_policy.h>
#include "p25p1_current_call.h"
#include "p25p1_sidext.h"
#else
#include <dsd-neo/core/constants.h>
#endif

static void
build_ldu1_rs_reliability(const P25P1SoftDibit* soft_dibits, uint8_t data_reliab[12], uint8_t parity_reliab[12]) {
    for (int i = 0; i < 12; i++) {
        int soft_index = (11 - i) * (3 + 2);
        data_reliab[i] = p25p1_hamming_rs_symbol_reliability(soft_dibits + soft_index);
    }
    for (int i = 0; i < 12; i++) {
        int soft_index = (12 * (3 + 2)) + ((11 - i) * (3 + 2));
        parity_reliab[i] = p25p1_hamming_rs_symbol_reliability(soft_dibits + soft_index);
    }
}

static uint8_t
p25p1_lsd_corrected_byte(const uint8_t bits16[16], char out_bits[9]) {
    uint8_t value = 0;

    for (int i = 0; i < 8; i++) {
        uint8_t bit = (uint8_t)(bits16[i] & 1U);
        value = (uint8_t)((value << 1) | bit);
        if (out_bits != NULL) {
            out_bits[i] = (char)(bit + '0');
        }
    }
    if (out_bits != NULL) {
        out_bits[8] = 0;
    }
    return value;
}

typedef struct {
    char hex_data[12][6];
    char hex_parity[12][6];
    int status_count;
    uint8_t lowspeeddata[32];
    int16_t lowspeed_llr[32];
    char lsd1[9];
    char lsd2[9];
    uint8_t lsd_hex1;
    uint8_t lsd_hex2;
    int lsd1_okay;
    int lsd2_okay;
    P25P1SoftDibit soft_dibits[12 * (3 + 2) + 12 * (3 + 2)];
    int soft_dibit_index;
} ldu1_decode_ctx_t;

static void
p25p1_ldu1_refresh_vc_hysteresis(const dsd_opts* opts, dsd_state* state) {
    // Hysteresis: if we have very recent activity within a fraction of the
    // hangtime window, refresh the timer early to avoid thrashing between the
    // VC and CC on marginal signals.
    time_t now = dsd_decode_time();
    double hold_hyst = opts->trunk_hangtime * 0.75;
    if (hold_hyst < 0.75) {
        hold_hyst = 0.75; // minimum grace window
    }
    if (state->last_vc_sync_time != 0 && (double)(now - state->last_vc_sync_time) <= hold_hyst
        && dsd_receive_allows(opts, state, DSD_SYNC_P25P1_POS, 0)) {
        state->last_vc_sync_time = now;
        state->last_vc_sync_time_m = dsd_decode_now_mono_s();
    }
}

static void
p25p1_ldu1_init_decode_ctx(dsd_state* state, ldu1_decode_ctx_t* ctx) {
    DSD_MEMSET(ctx, 0, sizeof(*ctx));
    // We skip status dibits every 36 symbols; first IMBE starts 14 symbols
    // before next status, so counter starts at 36-14-1 = 21.
    ctx->status_count = 21;

    // Rotating MIs are only in LDU2; keep this clear for LDU1.
    state->p25vc = 0;
}

static void
p25p1_ldu1_process_imbe_frame(dsd_opts* opts, dsd_state* state, int* status_count, int emit_active) {
    // A frame the vocoder never synthesized (a skipped non-standard c0) mixes nothing in any output (issue #654).
    const int dispatched = process_IMBE(opts, state, status_count);
    // A frame an input interruption cut is no voice activity either (process_IMBE() dropped it).
    if (state->input_interrupted) {
        return;
    }
    if (emit_active) {
        // SM event: ACTIVE (P1 uses slot 0).
        p25_sm_emit_active(opts, state, 0);
    }
    if (dispatched && p25_crypto_audio_permitted(opts, state, 0)) {
        dsd_play_synthesized_voice(opts, state);
    }
}

static void
p25p1_ldu1_read_hex_block(dsd_opts* opts, dsd_state* state, char words[12][6], int start_word, int* status_count,
                          P25P1SoftDibit soft_dibits[], int* soft_dibit_index) {
    for (int w = start_word; w > (start_word - 4); w--) {
        read_and_correct_hex_word(opts, state, &(words[w][0]), status_count, soft_dibits, soft_dibit_index);
    }
}

static uint8_t
p25p1_ldu1_read_lsd_codeword(dsd_opts* opts, dsd_state* state, int* status_count, uint8_t lowspeeddata[32],
                             int16_t lowspeed_llr[32], int data_offset, int llr_offset, char out_bits[9]) {
    char lsd[8];
    char cyclic_parity[8];

    for (int i = 0; i <= 6; i += 2) {
        P25P1SoftDibit soft_dibit;
        read_dibit_soft(opts, state, lsd + i, status_count, &soft_dibit);
        lowspeed_llr[llr_offset + i + 0] = soft_dibit.llr[0];
        lowspeed_llr[llr_offset + i + 1] = soft_dibit.llr[1];
    }
    for (int i = 0; i <= 6; i += 2) {
        P25P1SoftDibit soft_dibit;
        read_dibit_soft(opts, state, cyclic_parity + i, status_count, &soft_dibit);
        lowspeed_llr[llr_offset + 8 + i + 0] = soft_dibit.llr[0];
        lowspeed_llr[llr_offset + 8 + i + 1] = soft_dibit.llr[1];
    }

    uint8_t lsd_hex = 0;
    for (int i = 0; i < 8; i++) {
        lsd_hex = (uint8_t)(lsd_hex << 1);
        out_bits[i] = (char)(lsd[i] + '0');
        lsd_hex |= (uint8_t)lsd[i];
        lowspeeddata[data_offset + i] = (uint8_t)lsd[i];
        lowspeeddata[data_offset + 8 + i] = (uint8_t)cyclic_parity[i];
    }
    out_bits[8] = 0;
    return lsd_hex;
}

static void
p25p1_ldu1_collect_lsd(dsd_opts* opts, dsd_state* state, ldu1_decode_ctx_t* ctx) {
    ctx->lsd_hex1 = p25p1_ldu1_read_lsd_codeword(opts, state, &ctx->status_count, ctx->lowspeeddata, ctx->lowspeed_llr,
                                                 0, 0, ctx->lsd1);
    ctx->lsd_hex2 = p25p1_ldu1_read_lsd_codeword(opts, state, &ctx->status_count, ctx->lowspeeddata, ctx->lowspeed_llr,
                                                 16, 16, ctx->lsd2);

    // Need to skip two octets for the LSD bytes.
    state->dropL += 2;
    state->octet_counter += 2;
}

static void
p25p1_ldu1_collect_voice_and_data(dsd_opts* opts, dsd_state* state, ldu1_decode_ctx_t* ctx) {
    p25p1_ldu1_process_imbe_frame(opts, state, &ctx->status_count, 1);
    p25p1_ldu1_process_imbe_frame(opts, state, &ctx->status_count, 0);
    p25p1_ldu1_read_hex_block(opts, state, ctx->hex_data, 11, &ctx->status_count, ctx->soft_dibits,
                              &ctx->soft_dibit_index);

    p25p1_ldu1_process_imbe_frame(opts, state, &ctx->status_count, 0);
    p25p1_ldu1_read_hex_block(opts, state, ctx->hex_data, 7, &ctx->status_count, ctx->soft_dibits,
                              &ctx->soft_dibit_index);

    p25p1_ldu1_process_imbe_frame(opts, state, &ctx->status_count, 0);
    p25p1_ldu1_read_hex_block(opts, state, ctx->hex_data, 3, &ctx->status_count, ctx->soft_dibits,
                              &ctx->soft_dibit_index);

    p25p1_ldu1_process_imbe_frame(opts, state, &ctx->status_count, 0);
    p25p1_ldu1_read_hex_block(opts, state, ctx->hex_parity, 11, &ctx->status_count, ctx->soft_dibits,
                              &ctx->soft_dibit_index);

    p25p1_ldu1_process_imbe_frame(opts, state, &ctx->status_count, 0);
    p25p1_ldu1_read_hex_block(opts, state, ctx->hex_parity, 7, &ctx->status_count, ctx->soft_dibits,
                              &ctx->soft_dibit_index);

    p25p1_ldu1_process_imbe_frame(opts, state, &ctx->status_count, 0);
    p25p1_ldu1_read_hex_block(opts, state, ctx->hex_parity, 3, &ctx->status_count, ctx->soft_dibits,
                              &ctx->soft_dibit_index);

    p25p1_ldu1_process_imbe_frame(opts, state, &ctx->status_count, 0);
    p25p1_ldu1_collect_lsd(opts, state, ctx);

    p25p1_ldu1_process_imbe_frame(opts, state, &ctx->status_count, 0);
}

static void
p25p1_ldu1_finalize_status(dsd_opts* opts, dsd_state* state) {
    // Trailing status symbol: feed to accumulator for advisory source classification.
    dsd_dibit_soft_t status_soft;
    int ss = getDibitSoft(opts, state, &status_soft);
    p25_status_accum_add(state, ss);

    // Classify accumulated status symbols and set advisory AFC gate flag.
    p25_status_accum_classify(state);
}

static int
p25p1_ldu1_apply_rs_fec(dsd_state* state, char hex_data[12][6], char hex_parity[12][6], P25P1SoftDibit soft_dibits[]) {
    int irrecoverable_errors = check_and_fix_reedsolomon_24_12_13((char*)hex_data, (char*)hex_parity);
    if (irrecoverable_errors == 1) {
        uint8_t data_reliab[12];
        uint8_t parity_reliab[12];
        build_ldu1_rs_reliability(soft_dibits, data_reliab, parity_reliab);
        if (p25p1_rs_24_12_13_soft_reliability((char*)hex_data, (char*)hex_parity, data_reliab, parity_reliab) == 0) {
            state->p25_p1_soft_rs_ok++;
            irrecoverable_errors = 0;
        }
    }

    if (irrecoverable_errors == 1) {
        state->p25_p1_voice_fec_err++;
        state->debug_header_critical_errors++;
        return irrecoverable_errors;
    }

    state->p25_p1_voice_fec_ok++;

    return irrecoverable_errors;
}

static void
p25p1_ldu1_unpack_lc_fields(char hex_data[12][6], uint8_t lcformat[9], uint8_t mfid[9], uint8_t lcinfo[57]) {
    lcformat[8] = 0;
    mfid[8] = 0;
    lcinfo[56] = 0;

    for (int i = 0; i < 6; i++) {
        lcformat[i] = (uint8_t)(hex_data[11][i] + '0');
    }
    lcformat[6] = (uint8_t)(hex_data[10][0] + '0');
    lcformat[7] = (uint8_t)(hex_data[10][1] + '0');

    for (int i = 0; i < 4; i++) {
        mfid[i] = (uint8_t)(hex_data[10][i + 2] + '0');
        mfid[i + 4] = (uint8_t)(hex_data[9][i] + '0');
    }

    lcinfo[0] = (uint8_t)(hex_data[9][4] + '0');
    lcinfo[1] = (uint8_t)(hex_data[9][5] + '0');
    int idx = 2;
    for (int word = 8; word >= 0; word--) {
        for (int bit = 0; bit < 6; bit++) {
            lcinfo[idx++] = (uint8_t)(hex_data[word][bit] + '0');
        }
    }
}

static void
p25p1_ldu1_build_lcw_buffers(const uint8_t lcformat[9], const uint8_t mfid[9], const uint8_t lcinfo[57],
                             uint8_t LCW_bytes[9], uint8_t LCW_bits[72]) {
    DSD_MEMSET(LCW_bytes, 0, 9);
    DSD_MEMSET(LCW_bits, 0, 72);

    LCW_bytes[0] = (uint8_t)convert_bits_into_output(&lcformat[0], 8);
    LCW_bytes[1] = (uint8_t)convert_bits_into_output(&mfid[0], 8);
    for (int i = 0; i < 7; i++) {
        ptrdiff_t o = (ptrdiff_t)i * 8;
        LCW_bytes[i + 2] = (uint8_t)convert_bits_into_output(&lcinfo[o], 8);
    }

    dsd_unpack_bytes_to_bits(LCW_bytes, 9U, LCW_bits, 72U, 9U);
}

/* The link control of the LDU1 entered at @p entry. One that does not decode was still this LDU1's, so a voice user
   waiting for its Source ID Extension waits no longer: the extension was due here (issue #1062). */
static void
p25p1_ldu1_handle_lcw_output(dsd_opts* opts, dsd_state* state, uint8_t LCW_bits[72], int irrecoverable_errors,
                             const dsd_p25p1_unit_place* entry) {
    if (irrecoverable_errors == 0) {
        DSD_FPRINTF(stderr, "%s", KYEL);
        p25_lcw_at(opts, state, LCW_bits, 0, entry);
        DSD_FPRINTF(stderr, "%s", KNRM);
        return;
    }
    dsd_state_p25p1_sidext_clear(state);
    DSD_FPRINTF(stderr, "%s", KRED);
    DSD_FPRINTF(stderr, " LCW FEC ERR ");
    DSD_FPRINTF(stderr, "%s\n", KNRM);
}

static void
p25p1_ldu1_correct_lsd(const dsd_state* state, ldu1_decode_ctx_t* ctx) {
    // LSD FEC (16,8) — correct single-bit errors in full codeword.
    ctx->lsd1_okay = p25_lsd_fec_16x8_soft(ctx->lowspeeddata + 0, ctx->lowspeed_llr + 0);
    ctx->lsd2_okay = p25_lsd_fec_16x8_soft(ctx->lowspeeddata + 16, ctx->lowspeed_llr + 16);
    ctx->lsd_hex1 = p25p1_lsd_corrected_byte(ctx->lowspeeddata + 0, ctx->lsd1);
    ctx->lsd_hex2 = p25p1_lsd_corrected_byte(ctx->lowspeeddata + 16, ctx->lsd2);

    // LSD is also encrypted when voice is encrypted.
    if (state->payload_algid != 0x80) {
        ctx->lsd_hex1 = 0;
        ctx->lsd_hex2 = 0;
    }
}

static void
p25p1_ldu1_print_payload(const dsd_opts* opts, const uint8_t LCW_bytes[9], const ldu1_decode_ctx_t* ctx) {
    if (opts->payload != 1) {
        return;
    }

    DSD_FPRINTF(stderr, "%s", KCYN);
    DSD_FPRINTF(stderr, " P25 LCW Payload ");
    for (int i = 0; i < 9; i++) {
        DSD_FPRINTF(stderr, "[%02X]", LCW_bytes[i]);
    }

    DSD_FPRINTF(stderr, "%s", KCYN);
    DSD_FPRINTF(stderr, "    LSD: %02X %02X ", ctx->lsd_hex1, ctx->lsd_hex2);
    if ((ctx->lsd_hex1 > 0x19) && (ctx->lsd_hex1 < 0x7F) && (ctx->lsd1_okay == 1)) {
        DSD_FPRINTF(stderr, "(%c", ctx->lsd_hex1);
    } else {
        DSD_FPRINTF(stderr, "( ");
    }
    if ((ctx->lsd_hex2 > 0x19) && (ctx->lsd_hex2 < 0x7F) && (ctx->lsd2_okay == 1)) {
        DSD_FPRINTF(stderr, "%c)", ctx->lsd_hex2);
    } else {
        DSD_FPRINTF(stderr, " )");
    }
    if (ctx->lsd1_okay == 0) {
        DSD_FPRINTF(stderr, " L1 ERR");
    }
    if (ctx->lsd2_okay == 0) {
        DSD_FPRINTF(stderr, " L2 ERR");
    }
    DSD_FPRINTF(stderr, "%s\n", KNRM);
}

#ifdef SOFTID
static int
p25p1_ldu1_softid_append_segment(dsd_state* state, const ldu1_decode_ctx_t* ctx) {
    int k = 0;
    if (state->dmr_alias_format[0] != 0x02) {
        return k;
    }

    k = state->data_block_counter[0];
    if ((ctx->lsd_hex1 > 0x19) && (ctx->lsd_hex1 < 0x7F) && (ctx->lsd1_okay == 1)) {
        state->dmr_alias_block_segment[0][0][k / 4][k % 4] = (char)ctx->lsd_hex1;
    }
    k++;
    if ((ctx->lsd_hex2 > 0x19) && (ctx->lsd_hex2 < 0x7F) && (ctx->lsd2_okay == 1)) {
        state->dmr_alias_block_segment[0][0][k / 4][k % 4] = (char)ctx->lsd_hex2;
    }
    k++;
    state->data_block_counter[0] = k;
    return k;
}

static void
p25p1_ldu1_softid_reset_format(dsd_state* state, const ldu1_decode_ctx_t* ctx) {
    if (ctx->lsd_hex1 != 0x02 || ctx->lsd1_okay != 1 || ctx->lsd2_okay != 1) {
        return;
    }
    state->dmr_alias_format[0] = 0x02;
    uint8_t len = ctx->lsd_hex2;
    if (len > 8) {
        len = 8;
    }
    state->dmr_alias_block_len[0] = len;
    state->data_block_counter[0] = 0;
}

static void
p25p1_ldu1_softid_finalize_alias(dsd_state* state, int k) {
    if (k < state->dmr_alias_block_len[0] || state->dmr_alias_format[0] != 0x02) {
        return;
    }

    char str[16];
    dsd_call_snapshot call;
    const int has_call = p25p1_current_call(state, &call);
    int tsrc = has_call && call.ota_source_id <= UINT32_MAX ? (int)call.ota_source_id : 0;
    k = 0;
    for (int i = 0; i < 16; i++) {
        str[i] = 0;
    }

    DSD_FPRINTF(stderr, "%s", KCYN);
    DSD_FPRINTF(stderr, " LSD Soft ID: ");
    for (int i = 0; i < 4; i++) {
        for (int j = 0; j < 4; j++) {
            DSD_FPRINTF(stderr, "%c", state->dmr_alias_block_segment[0][0][i][j]);
            if (state->dmr_alias_block_segment[0][0][i][j] != 0) {
                str[k++] = state->dmr_alias_block_segment[0][0][i][j];
            }
        }
    }

    if (tsrc != 0) {
        // A learned alias names a radio and is always mode D: an encrypted radio's calls are locked out by the
        // encryption ledger, and a DE row would read as a talkgroup lockout once the list is saved and reloaded.
        /* Learned only for a checked local working address (dsd_call_state_source_learnable()); shown either way. */
        dsd_tg_policy_entry alias_entry;
        if (dsd_call_state_source_learnable(state, &call)
            && dsd_tg_policy_make_exact_entry((uint32_t)tsrc, "D", str, DSD_TG_POLICY_SOURCE_RUNTIME_ALIAS,
                                              &alias_entry)
                   == 0) {
            (void)dsd_tg_policy_learn_exact(state, &alias_entry);
        }
        (void)dsd_event_enrich_alias(state, 0U, DSD_SYNC_P25P1_POS, call.epoch, str);
    }

    DSD_FPRINTF(stderr, "%s", KNRM);
    DSD_FPRINTF(stderr, "\n");
}

static void
p25p1_ldu1_handle_softid(dsd_state* state, const ldu1_decode_ctx_t* ctx) {
    /* On a transmission whose talker is in doubt the characters may be two radios' (issue #1062). */
    if (p25p1_open_call_in_doubt(state)) {
        p25p1_forget_soft_id_alias(state);
        return;
    }
    int k = p25p1_ldu1_softid_append_segment(state, ctx);
    p25p1_ldu1_softid_reset_format(state, ctx);
    p25p1_ldu1_softid_finalize_alias(state, k);
}
#endif

void
processLDU1(dsd_opts* opts, dsd_state* state) {
    state->p25_p1_duid_ldu1++;

    p25p1_ldu1_refresh_vc_hysteresis(opts, state);
    // Do not refresh last_vc_sync_time again until FEC passes below.

    // Start status-symbol collection unless dispatcher already did so.
    p25_status_accum_ensure_started(state);

    // Keep slot index sane when swapping protocol contexts.
    state->currentslot = 0;

    ldu1_decode_ctx_t ctx;
    p25p1_ldu1_init_decode_ctx(state, &ctx);

    const uint32_t carrier_seq = state->carrier_seq;
    /* Where this LDU1 stands: its sync and NID are read, nothing of its body yet. */
    const dsd_p25p1_unit_place entry = dsd_state_p25p1_unit_place_now(state);
    p25p1_ldu1_collect_voice_and_data(opts, state, &ctx);
    if (opts->errorbars == 1) {
        DSD_FPRINTF(stderr, "\n");
    }
    if (opts->p25status == 1) {
        DSD_FPRINTF(stderr, "lsd1: %s lsd2: %s\n", ctx.lsd1, ctx.lsd2);
    }

    p25p1_ldu1_finalize_status(opts, state);
    if (dsd_state_frame_read_lost(state, carrier_seq)) {
        /* The carrier boundary moved the carrier count while the LDU was read (issue #575). The link control is read
           whole by the seventh voice frame but decodes only now, so it would publish the carrier left's call after the
           boundary ended it: the link control and low-speed data are dropped, as on a sync loss. So are those of an
           LDU an input interruption cut, whose rest is erasures the reader stood in. No voice user's Source ID
           Extension is answered either (issue #1062). */
        dsd_state_p25p1_sidext_clear(state);
        return;
    }
    const unsigned int soft_rs_before = state->p25_p1_soft_rs_ok;
    int irrecoverable_errors = p25p1_ldu1_apply_rs_fec(state, ctx.hex_data, ctx.hex_parity, ctx.soft_dibits);
    if (irrecoverable_errors == 0 && dsd_receive_allows(opts, state, DSD_SYNC_P25P1_POS, 0)) {
        // Passed FEC checks: mark recent voice activity for trunk hangtime tracking so we don't prematurely return to
        // CC mid-call, for traffic the receive policy admits only (issue #637).
        state->last_vc_sync_time = dsd_decode_time();
        state->last_vc_sync_time_m = dsd_decode_now_mono_s();
    }

    uint8_t lcformat[9];
    uint8_t mfid[9];
    uint8_t lcinfo[57];
    uint8_t LCW_bytes[9];
    uint8_t LCW_bits[72];
    p25p1_ldu1_unpack_lc_fields(ctx.hex_data, lcformat, mfid, lcinfo);
    p25p1_ldu1_build_lcw_buffers(lcformat, mfid, lcinfo, LCW_bytes, LCW_bits);
    // Only the hard decode checks the link control; p25p1_ldu1_apply_rs_fec() counts each soft-erasure recovery.
    state->p25_p1_lcw_soft = (uint8_t)(state->p25_p1_soft_rs_ok != soft_rs_before);
    p25p1_ldu1_handle_lcw_output(opts, state, LCW_bits, irrecoverable_errors, &entry);
    state->p25_p1_lcw_soft = 0U;

    p25p1_ldu1_correct_lsd(state, &ctx);
    p25p1_ldu1_print_payload(opts, LCW_bytes, &ctx);

#ifdef SOFTID
    p25p1_ldu1_handle_softid(state, &ctx);
#else
    UNUSED2(ctx.lsd1_okay, ctx.lsd2_okay);
#endif // SOFTID
}
