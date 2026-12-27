// SPDX-License-Identifier: ISC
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

#include <dsd-neo/core/access_code.h>
#include <dsd-neo/core/ambe_interleave.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/dibit.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/receive.h>
#include <dsd-neo/core/received_identity.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/sync_patterns.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/core/vocoder.h>
#include <dsd-neo/fec/block_codes.h>
#include <dsd-neo/protocol/dmr/dmr.h>
#include <dsd-neo/protocol/dmr/dmr_trunk_sm.h>
#include <dsd-neo/runtime/colors.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <mbelib-neo/mbelib.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "dmr_cach.h"
#include "dmr_cach_assembly.h"
#include "dmr_confidence.h"
#include "dmr_mono_slot.h"
#include "dmr_slot_run.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"

typedef struct dmr_data_sync_ctx_s {
    dsd_opts* opts;
    dsd_state* state;
    int* dibit_p;
    dsd_dibit_soft_t* soft_p;
    char sync[25];
    char syncdata[48];
    uint8_t cachdata[25];
    uint8_t info[196];
    uint8_t rel98[98];
    unsigned char SlotType[20];
    uint8_t burst;
    unsigned int SlotTypeOk;
    int cach_okay;
    int confidence_pending;
    int confidence_reject;
    /* The colour-code gate is locked on this burst's colour code. */
    int confidence_locked;
    /* The slot the burst's own TACT names, and the one the burst loop knows it by (dmr_data_sync_loop_slot()), -1 when
       it does not. */
    uint8_t tact_slot;
    int loop_slot;
    /* The burst went to the loop's slot, its TACT having needed a correction. */
    int by_loop;
    /* The burst went on the hunt's run of bursts, or began one (dmr_data_note_slot_run()). */
    int on_slot_run;
    /* The carrier count (state->carrier_seq) the burst began on (issue #575). */
    uint32_t carrier_seq;
    /* The slot (DSD_DMR_MONO_RX_TS1/TS2) a checked TACT names for a standalone burst the single-slot decoder folds onto
       lane 0 (dmr_mono_folds_standalone_burst()); DSD_DMR_MONO_RX_NONE otherwise, a trunked one included (issue #637).
     */
    uint8_t folded_slot;
    /* Who sent the burst, by its own sync word (dmr_data_collect_sync()), for a service with a direction
       (spec 2.13). */
    dmr_burst_origin origin;
    /* For a voice LC header the single-slot decoder dispatches (dmr_data_mark_header_lane()): the lane it lands on, and
       that lane's call epoch and revision before the dispatch; header_marked 0 for any other burst. */
    uint8_t header_marked;
    uint8_t header_lane;
    uint64_t header_lane_epoch;
    uint64_t header_lane_revision;
} dmr_data_sync_ctx;

static void
dmr_data_sync_init_ctx(dmr_data_sync_ctx* ctx, dsd_opts* opts, dsd_state* state, int loop_slot) {
    DSD_MEMSET(ctx, 0, sizeof(*ctx));
    ctx->opts = opts;
    ctx->state = state;
    ctx->dibit_p = state->dmr_payload_p - 90;
    ctx->soft_p = NULL;
    if (state->dmr_soft_buf && state->dmr_soft_p) {
        ctx->soft_p = state->dmr_soft_p - 90;
    }
    ctx->cach_okay = -1;
    ctx->loop_slot = loop_slot;
    ctx->carrier_seq = state->carrier_seq;
}

/* Whether the carrier boundary moved the carrier count since the burst began (issue #575), or an input interruption
   cut the burst (dsd_state_frame_read_lost()). */
static int
dmr_data_carrier_left(const dmr_data_sync_ctx* ctx) {
    return dsd_state_frame_read_lost(ctx->state, ctx->carrier_seq);
}

/* One dibit of the burst's read-back half and its confidence, from the payload buffer (each dibit with its own soft
   entry, the two pointers kept in step) or the two-slot decoder's cache. */
static int
dmr_data_read_cached_dibit(dmr_data_sync_ctx* ctx, int stereo_idx, uint8_t* rel_value, uint8_t rel_default) {
    int dibit;
    uint8_t reliability = rel_default;

    if (ctx->state->dmr_stereo == 1) {
        dibit = (int)ctx->state->dmr_stereo_payload[stereo_idx];
        reliability = ctx->state->dmr_stereo_reliab[stereo_idx];
    } else {
        dibit = *ctx->dibit_p;
        ctx->dibit_p++;
        if (ctx->soft_p != NULL) {
            reliability = ctx->soft_p->reliability;
            ctx->soft_p++;
        }
        if (ctx->opts->inverted_dmr == 1) {
            dibit ^= 2;
        }
        ctx->state->dmr_stereo_payload[stereo_idx] = dibit;
        ctx->state->dmr_stereo_reliab[stereo_idx] = reliability;
    }
    if (rel_value != NULL) {
        *rel_value = reliability;
    }
    return dibit;
}

static int
dmr_data_read_live_dibit(dmr_data_sync_ctx* ctx, int stereo_idx, uint8_t* rel_value) {
    int dibit;
    if (ctx->state->dmr_stereo == 0) {
        dsd_dibit_soft_t soft;
        dibit = getDibitSoft(ctx->opts, ctx->state, &soft);
        ctx->state->dmr_stereo_payload[stereo_idx] = dibit;
        ctx->state->dmr_stereo_reliab[stereo_idx] = soft.reliability;
        if (rel_value != NULL) {
            *rel_value = soft.reliability;
        }
    } else {
        dibit = (int)ctx->state->dmr_stereo_payload[stereo_idx];
        if (rel_value != NULL) {
            *rel_value = ctx->state->dmr_stereo_reliab[stereo_idx];
        }
    }
    return dibit;
}

static int
dmr_data_collect_cach(dmr_data_sync_ctx* ctx) {
    uint8_t tact_bits[7];
    int i;
    int dibit;

    for (i = 0; i < 12; i++) {
        dibit = dmr_data_read_cached_dibit(ctx, i, NULL, 0);
        ctx->cachdata[dmr_cach_interleave[((size_t)i * 2)]] = (uint8_t)(1 & (dibit >> 1));
        ctx->cachdata[dmr_cach_interleave[((size_t)i * 2) + 1]] = (uint8_t)(1 & dibit);
    }

    for (i = 0; i < 7; i++) {
        tact_bits[i] = ctx->cachdata[i];
    }

    if (!Hamming_7_4_decode(tact_bits)) {
        ctx->cach_okay = -1;
        ctx->SlotTypeOk = 0;
        return 0;
    }

    ctx->cach_okay = 1;
    ctx->tact_slot = tact_bits[1];
    /* A TACT received whole is believed over the loop: the loop's count is a burst off when the input lost one unseen. */
    ctx->by_loop = ctx->loop_slot >= 0 && dmr_tact_was_corrected(tact_bits, ctx->cachdata);
    ctx->state->currentslot = ctx->by_loop ? ctx->loop_slot : (int)ctx->tact_slot;
    if (ctx->state->dmr_ms_mode == 1) {
        /* The single-slot decoder's one lane keeps the burst's own slot for the receive policy (issue #637). */
        dmr_mono_slot_note(ctx->state, 1, tact_bits[1]);
        ctx->state->currentslot = 0;
    } else if (ctx->opts->dmr_mono == 1 && ctx->state->dmr_stereo == 0) {
        /* A standalone burst on the single-slot decoder is judged by its own CACH slot for its dispatch:
           dmr_data_sync() set the voice lane's proof aside and restores it after. Folded onto lane 0 (without
           trunking, dmr_mono_folds_standalone_burst()), the lane names that slot, and a header the lane's call took
           proves it after (dmr_data_restore_voice_lane()). Under trunking the burst stays on its slot and is decoded
           as the two-slot decoder decodes it, with no lane proof before or after it, as dmrBSBootstrap() decodes the
           voice that follows: the burst carries the one slot identity its call's voice carries (the lane's receive
           slot, dsd_position_dmr_air(), issue #800), and a header for one slot leaves the receive identity of the
           other slot's call alone. */
        if (dmr_mono_folds_standalone_burst(ctx->opts, ctx->state)) {
            ctx->folded_slot = (uint8_t)(DSD_DMR_MONO_RX_TS1 + (tact_bits[1] & 1U));
            ctx->state->dmr_mono_rx_slot = ctx->folded_slot;
        }
    }
    return 1;
}

static void
dmr_data_collect_first_half(dmr_data_sync_ctx* ctx) {
    int i;
    int dibit;
    for (i = 0; i < 49; i++) {
        dibit = dmr_data_read_cached_dibit(ctx, i + 12, &ctx->rel98[i], 200);
        ctx->info[((size_t)2) * i] = (uint8_t)(1 & (dibit >> 1));
        ctx->info[((size_t)2 * i) + 1] = (uint8_t)(1 & dibit);
    }
}

static void
dmr_data_collect_slot_type_prefix(dmr_data_sync_ctx* ctx) {
    int dibit;
    dibit = dmr_data_read_cached_dibit(ctx, 61, NULL, 0);
    ctx->SlotType[0] = (unsigned char)(1 & (dibit >> 1));
    ctx->SlotType[1] = (unsigned char)(1 & dibit);

    dibit = dmr_data_read_cached_dibit(ctx, 62, NULL, 0);
    ctx->SlotType[2] = (unsigned char)(1 & (dibit >> 1));
    ctx->SlotType[3] = (unsigned char)(1 & dibit);

    dibit = dmr_data_read_cached_dibit(ctx, 63, NULL, 0);
    ctx->SlotType[4] = (unsigned char)(1 & (dibit >> 1));
    ctx->SlotType[5] = (unsigned char)(1 & dibit);

    dibit = dmr_data_read_cached_dibit(ctx, 64, NULL, 0);
    ctx->SlotType[6] = (unsigned char)(1 & (dibit >> 1));
    ctx->SlotType[7] = (unsigned char)(1 & dibit);

    dibit = dmr_data_read_cached_dibit(ctx, 65, NULL, 0);
    ctx->SlotType[8] = (unsigned char)(1 & (dibit >> 1));
    ctx->SlotType[9] = (unsigned char)(1 & dibit);
}

/* The sender a data sync word names (TS 102 361-1 Table 9.2). The dibits were read at the received polarity's
   correction (opts->inverted_dmr), so an inverted carrier's sync reads as its own pattern here. */
static dmr_burst_origin
dmr_data_sync_origin(const char* sync) {
    if (strcmp(sync, DMR_BS_DATA_SYNC) == 0) {
        return DMR_BURST_ORIGIN_BS;
    }
    if (strcmp(sync, DMR_MS_DATA_SYNC) == 0) {
        return DMR_BURST_ORIGIN_MS;
    }
    if (strcmp(sync, DMR_DIRECT_MODE_TS1_DATA_SYNC) == 0) {
        return DMR_BURST_ORIGIN_DIRECT_TS1;
    }
    if (strcmp(sync, DMR_DIRECT_MODE_TS2_DATA_SYNC) == 0) {
        return DMR_BURST_ORIGIN_DIRECT_TS2;
    }
    return DMR_BURST_ORIGIN_UNKNOWN;
}

static void
dmr_data_collect_sync(dmr_data_sync_ctx* ctx) {
    int i;
    int dibit;
    for (i = 0; i < 24; i++) {
        dibit = dmr_data_read_cached_dibit(ctx, i + 66, NULL, 0);
        ctx->syncdata[((size_t)2) * i] = (char)(1 & (dibit >> 1));
        ctx->syncdata[((size_t)2 * i) + 1] = (char)(1 & dibit);
        ctx->sync[i] = (char)((dibit | 1) + 48);
    }
    ctx->sync[24] = 0;
    ctx->origin = dmr_data_sync_origin(ctx->sync);
    /* A direct-mode sync word names its slot. */
    if (ctx->origin == DMR_BURST_ORIGIN_DIRECT_TS1) {
        ctx->state->currentslot = 0;
    } else if (ctx->origin == DMR_BURST_ORIGIN_DIRECT_TS2) {
        ctx->state->currentslot = 1;
    }
}

/* The slot lights the burst's line prints, with its sync; for a burst on the loop's slot after its slot type, whose colour
   code may give it back to its own TACT's (dmr_data_leave_loop_slot_of_another_system()). */
static void
dmr_data_print_slot(const dmr_data_sync_ctx* ctx, int after_slot_type) {
    if (ctx->by_loop != after_slot_type) {
        return;
    }
    if (strcmp(ctx->sync, DMR_BS_DATA_SYNC) == 0) {
        if (ctx->state->currentslot == 0) {
            DSD_SNPRINTF(ctx->state->slot1light, sizeof(ctx->state->slot1light), "[slot1]");
            DSD_SNPRINTF(ctx->state->slot2light, sizeof(ctx->state->slot2light), " slot2 ");
        } else {
            DSD_SNPRINTF(ctx->state->slot1light, sizeof(ctx->state->slot1light), " slot1 ");
            DSD_SNPRINTF(ctx->state->slot2light, sizeof(ctx->state->slot2light), "[slot2]");
        }
    } else if (strcmp(ctx->sync, DMR_DIRECT_MODE_TS1_DATA_SYNC) == 0) {
        DSD_SNPRINTF(ctx->state->slot1light, sizeof(ctx->state->slot1light), "[sLoT1]");
        DSD_SNPRINTF(ctx->state->slot2light, sizeof(ctx->state->slot2light), "[DMODE]");
    } else if (strcmp(ctx->sync, DMR_DIRECT_MODE_TS2_DATA_SYNC) == 0) {
        DSD_SNPRINTF(ctx->state->slot1light, sizeof(ctx->state->slot1light), "[DMODE]");
        DSD_SNPRINTF(ctx->state->slot2light, sizeof(ctx->state->slot2light), "[sLoT2]");
    }

    if (ctx->state->dmr_ms_mode == 0) {
        DSD_FPRINTF(stderr, "%s %s ", ctx->state->slot1light, ctx->state->slot2light);
    }
}

/* The colour-code gate's note of the burst's code. A control burst's (a CSBK, an MBC header or continuation) counts
   toward the lock, but its evidence and scan activity wait for the control PDU it belongs to to pass the control gate
   (dmr_confidence_note_control_burst()): a colour code that matches the lock proves nothing the PDU does not. */
static dmr_confidence_result
dmr_data_note_confidence(const dmr_data_sync_ctx* ctx) {
    const unsigned int color_code = ctx->state->color_code;
    if (ctx->burst == 0x03U || ctx->burst == 0x04U || ctx->burst == 0x05U) {
        return dmr_confidence_note_control_burst(ctx->opts, ctx->state, color_code);
    }
    return dmr_confidence_note_data_burst(ctx->opts, ctx->state, color_code);
}

/* The burst loop's slot holds for the system it was counted on. A burst of another colour code than the locked one is
   another system's, in whatever slot phase that one has: its own TACT names its slot. Before the gate notes it: the one
   that moves the lock is search evidence for its slot, and is dispatched. */
static void
dmr_data_leave_loop_slot_of_another_system(dmr_data_sync_ctx* ctx) {
    dsd_state* state = ctx->state;
    if (ctx->loop_slot < 0 || state->dmr_confidence_locked == 0U
        || state->dmr_confidence_color_code == (uint8_t)state->color_code) {
        return;
    }
    ctx->loop_slot = -1; /* the order proved the slots of the system it was counted on */
    if (state->currentslot == ctx->tact_slot) {
        return;
    }
    state->currentslot = ctx->tact_slot;
    dmr_note_burst_lane(ctx->opts, state);
}

/* Whether the burst names another colour code than the last one checked on the carrier since it was found, as the published
   code or the received identity still holds it (each can be cleared without the other): it is another system's, and until the
   gate locks on the new code the last one's code, site and address layout would be taken for it. */
static int
dmr_data_names_another_system(const dsd_state* state) {
    const dsd_received_identity* id = &state->rx_id;
    if (state->dmr_color_code <= 15U && state->dmr_color_code != state->color_code) {
        return 1;
    }
    return id->family == (uint8_t)DSD_RXID_FAMILY_DMR && (id->fresh & DSD_RXID_ACCESS) != 0U
           && id->access_kind == (uint8_t)DSD_ACCESS_CODE_COLOR_CODE && id->access != state->color_code;
}

/* A PI or voice LC header not read for want of a colour code, with a DMR call still on its lane or open to be regained after a sync
   loss: what that call said of its encryption does not speak for the header's call, whose voice is held until its own LC. A header with
   no such call, as calls begin, holds none. The lane is the one the voice is on: slot 1's for both slots where they are folded. */
static void
dmr_data_hold_behind_unread_header(const dmr_data_sync_ctx* ctx) {
    dsd_state* state = ctx->state;
    if (ctx->burst > 1U) {
        return;
    }
    const int folded = dmr_mono_folds_standalone_burst(ctx->opts, state);
    const uint8_t lane = state->currentslot == 1 && !folded ? 1U : 0U;
    dsd_call_snapshot call;
    if (dsd_call_state_get(state, lane, &call) > 0 && DSD_SYNC_IS_DMR(call.protocol)
        && (call.phase == DSD_CALL_PHASE_ACTIVE || dsd_call_snapshot_may_reacquire(&call, dsd_decode_now_mono_s()))) {
        dmr_enc_class_hold_slot(state, lane);
        state->dmr_lane_voice_held = 1U;
    }
}

static int
dmr_data_collect_slot_type_suffix(dmr_data_sync_ctx* ctx) {
    int i;
    int dibit;
    for (i = 0; i < 5; i++) {
        dibit = dmr_data_read_live_dibit(ctx, i + 90, NULL);
        ctx->SlotType[(i * 2) + 10] = (unsigned char)(1 & (dibit >> 1));
        ctx->SlotType[(i * 2) + 11] = (unsigned char)(1 & dibit);
    }
    /* An input interruption cut the slot type (a Signal search left the burst): its live half is erasures the reader
       stood in. Or the carrier boundary moved while it was read (a replay read adopting a recorded retune), so it
       straddles two carriers. Either way nothing of it decodes, neither the colour code (the received identity) nor
       the confidence and search evidence it would feed. dmr_data_sync() reads on and drops the burst at its carrier
       check, which this fails too; a cut burst is no FEC error, so the slot type does not report one. */
    if (dmr_data_carrier_left(ctx)) {
        ctx->SlotTypeOk = 1;
        return 1;
    }

    if (!Golay_20_8_decode(ctx->SlotType)) {
        ctx->SlotTypeOk = 0;
        return 0;
    }

    ctx->SlotTypeOk = 1;
    ctx->state->color_code =
        (ctx->SlotType[0] << 3) + (ctx->SlotType[1] << 2) + (ctx->SlotType[2] << 1) + ctx->SlotType[3];
    ctx->state->color_code_ok = ctx->SlotTypeOk;
    ctx->burst =
        (uint8_t)((ctx->SlotType[4] << 3) + (ctx->SlotType[5] << 2) + (ctx->SlotType[6] << 1) + ctx->SlotType[7]);

    if (ctx->state->dmr_ms_mode == 0) {
        dmr_data_leave_loop_slot_of_another_system(ctx);
        dmr_confidence_result confidence = dmr_data_note_confidence(ctx);
        ctx->confidence_locked = confidence == DMR_CONFIDENCE_LOCKED;
        if (confidence == DMR_CONFIDENCE_REJECT) {
            ctx->confidence_reject = 1;
        } else if (confidence != DMR_CONFIDENCE_LOCKED && ctx->burst != 9U) {
            ctx->confidence_pending = 1;
            dmr_data_hold_behind_unread_header(ctx);
        }
    } else {
        /* An MS data burst is not held for the colour-code gate while it has no lock, but its colour code is the
           carrier's only once the gate locked on it (issue #834): the slot type has Golay(20,8) and no checksum
           (TS 102 361-1 Table B.1), and about one random word in three decodes, so one data sync that noise passed
           would publish a random code and end the call on the carrier. It counts toward the lock, so a voice LC header
           opens the voice gate on the call's first EMB that agrees with it (dmr_ms.c). One whose code conflicts with
           the locked one is dropped, as on BS: dispatched, a header of another system's call that follows on the
           carrier would publish its identity under the old code. Sustained, that code relocks the gate. Nor is one
           dispatched with the gate unlocked but another code still the carrier's, as after the burst loop ended with its
           reception (issue #1176): it waits for the lock. */
        const dmr_confidence_result confidence = dmr_data_note_confidence(ctx);
        if (confidence == DMR_CONFIDENCE_LOCKED) {
            dmr_ras_note_color_code(ctx->state, ctx->state->color_code);
            ctx->state->dmr_color_code = ctx->state->color_code;
            dsd_rxid_note_access(ctx->state, DSD_RXID_FAMILY_DMR, (uint8_t)DSD_ACCESS_CODE_COLOR_CODE,
                                 (uint16_t)ctx->state->color_code);
        } else if (confidence == DMR_CONFIDENCE_REJECT) {
            ctx->confidence_reject = 1;
        } else if (dmr_data_names_another_system(ctx->state)) {
            ctx->confidence_pending = 1;
            if (ctx->burst <= 1U) {
                /* A PI or voice LC header: its call's voice may open the gate before an LC says again how it is encrypted. */
                ctx->state->dmr_lane_voice_held = 1U;
            }
        }
    }

    if (ctx->state->currentslot == 0) {
        ctx->state->dmrburstL = ctx->burst;
    }
    if (ctx->state->currentslot == 1) {
        ctx->state->dmrburstR = ctx->burst;
    }
    return 1;
}

static void
dmr_data_collect_second_half(dmr_data_sync_ctx* ctx) {
    int i;
    int dibit;
    for (i = 0; i < 49; i++) {
        dibit = dmr_data_read_live_dibit(ctx, i + 95, &ctx->rel98[i + 49]);
        ctx->info[(2 * i) + 98] = (uint8_t)(1 & (dibit >> 1));
        ctx->info[(2 * i) + 99] = (uint8_t)(1 & dibit);
    }
}

static void
dmr_data_dispatch_burst(dmr_data_sync_ctx* ctx) {
    if (ctx->confidence_reject != 0) {
        ctx->SlotTypeOk = 0;
        return;
    }
    if (ctx->confidence_pending != 0) {
        DSD_FPRINTF(stderr, "\n");
        return;
    }

    /* A data burst in the burst loop bounds the voice of its slot, where that slot is certain: the loop's order names it
       (dmr_bs_loop_slot_holds()), and the burst's TACT, corrected or not, names it too. The colour-code gate took the
       burst. */
    if (ctx->loop_slot >= 0 && ctx->state->currentslot == ctx->loop_slot && ctx->tact_slot == ctx->loop_slot) {
        dsd_mbe_end_voice(ctx->state, ctx->loop_slot, DSD_VOICE_PROTOCOL_DMR);
    }

    /* The burst's CACH is handed over after its dispatch, which may move the receiver
       (dmr_cach_dispatch_kept_receiver()). */
    const dmr_cach_receiver before = dmr_cach_receiver_now(ctx->state);
    if (ctx->burst == 6 || ctx->burst == 7 || ctx->burst == 8 || ctx->burst == 10) {
        dmr_sm_emit_data_sync(ctx->opts, ctx->state, ctx->state->currentslot);
    }
    dmr_data_burst_handler_origin(ctx->opts, ctx->state, ctx->info, ctx->burst, ctx->rel98, ctx->origin);
    if (ctx->state->dmr_ms_mode == 0) {
        if (dmr_cach_dispatch_kept_receiver(ctx->state, &before)) {
            (void)dmr_cach(ctx->opts, ctx->state, ctx->cachdata);
        }
    }
    DSD_FPRINTF(stderr, "\n");
}

static void
dmr_data_finalize(dsd_opts* opts, dsd_state* state, unsigned int SlotTypeOk, int cach_okay) {
    if (SlotTypeOk == 0 || cach_okay != 1) {
        DSD_FPRINTF(stderr, "%s", KRED);
        DSD_FPRINTF(stderr, "| CACH/Burst FEC ERR");
        DSD_FPRINTF(stderr, "%s", KNRM);
        DSD_FPRINTF(stderr, "\n");
        dmr_reset_blocks(opts, state);
    }

    if (state->dmr_stereo == 0) {
        skipDibit(opts, state, 12 + 49 + 5);
    }

    if (opts->trunk_enable == 1 && opts->trunk_is_tuned == 1 && state->is_con_plus == 1) {
        int clear = 0;
        if (state->dmrburstL == 9 && state->dmrburstR == 9) {
            clear = 1;
        }
        if (clear == 1) {
            state->last_cc_sync_time = 0;
            state->last_cc_sync_time_m = 0.0;
            state->last_vc_sync_time = 0;
            state->last_vc_sync_time_m = 0.0;
        }
    }
}

/* The converse of dmr_bs_polarity_is_inverted() (issue #729): a BS voice sync received at the other polarity reads as a
   data sync, so a voice call at the wrong polarity arrives as a data burst on every slot's burst A whose slot type never
   decodes. Its first AMBE frame proves it: at the other polarity it passes the AMBE FEC with at most one correction,
   which noise or a data burst does about once in ten thousand. Two such bursts with no data burst decoding between
   them take the other polarity for the session, as the menu's toggle and -xr do; the hunt then finds the call. */
static int
dmr_data_burst_is_voice_inverted(const dmr_data_sync_ctx* ctx) {
    if (ctx->state->dmr_ms_mode != 0 || strcmp(ctx->sync, DMR_BS_DATA_SYNC) != 0) {
        return 0;
    }
    char frame[4][24];
    DSD_MEMSET(frame, 0, sizeof(frame));
    for (int i = 0; i < 36; i++) {
        const dsd_ambe_2450_dibit_map_entry* map = &dsd_ambe_2450_dibit_map[i];
        const int dibit = ctx->state->dmr_stereo_payload[12 + i] ^ 2;
        frame[map->high_row][map->high_col] = (char)(1 & (dibit >> 1));
        frame[map->low_row][map->low_col] = (char)(1 & dibit);
    }
    char ambe_d[49];
    mbe_process_result result;
    DSD_MEMSET(&result, 0, sizeof(result));
    if (mbe_decodeAmbe3600x2450Frame((const char (*)[24])frame, ambe_d, &result) < 0) {
        return 0;
    }
    return result.total_errors <= 1;
}

static void
dmr_data_note_polarity_evidence(dsd_opts* opts, dsd_state* state, const dmr_data_sync_ctx* ctx) {
    if (ctx->SlotTypeOk != 0 && ctx->cach_okay == 1) {
        state->dmr_inverted_voice_evidence = 0;
        return;
    }
    if (ctx->cach_okay != 1 || !dmr_data_burst_is_voice_inverted(ctx)) {
        return;
    }
    if (++state->dmr_inverted_voice_evidence < 2U) {
        return;
    }
    state->dmr_inverted_voice_evidence = 0;
    opts->inverted_dmr = opts->inverted_dmr ? 0 : 1;
    DSD_FPRINTF(stderr, "%s DMR: data bursts that are voice at the other polarity; decoding %s polarity%s\n", KYEL,
                opts->inverted_dmr ? "inverted" : "normal", KNRM);
}

/* A voice LC header the single-slot decoder is about to fold onto lane 0 (issue #637, dmr_mono_folds_standalone_burst():
   never under trunking, which sets no lane proof): that lane's call epoch and revision, which
   dmr_data_header_opened_lane_call() compares after the dispatch. Any other burst marks nothing and reads no call, so a
   data burst, a PI header or an idle burst costs nothing here. */
static void
dmr_data_mark_header_lane(dmr_data_sync_ctx* ctx) {
    const dsd_state* state = ctx->state;
    if (ctx->burst != 1U || ctx->folded_slot == DSD_DMR_MONO_RX_NONE || ctx->opts->dmr_mono != 1
        || state->dmr_stereo != 0) {
        return;
    }
    ctx->header_lane = 0U;
    (void)dsd_call_state_get_revision(state, ctx->header_lane, &ctx->header_lane_epoch, &ctx->header_lane_revision);
    ctx->header_marked = 1U;
}

/* Whether the burst was a voice LC header that the call it names took (issue #637): the call on the lane the header
   landed on (dmr_data_mark_header_lane()) is active on the header's slot and this dispatch observed it (a new epoch, or
   the epoch marked for that lane moved on). That call is the one the lane carries next, so the proof the previous call
   left must not end it. A header the LC check refused observed nothing, and a PI header does not open the call. */
static int
dmr_data_header_opened_lane_call(const dsd_state* state, const dmr_data_sync_ctx* ctx) {
    if (!ctx->header_marked) {
        return 0;
    }
    dsd_call_snapshot after;
    if (dsd_call_state_get(state, ctx->header_lane, &after) <= 0 || after.phase != DSD_CALL_PHASE_ACTIVE) {
        return 0;
    }
    const uint8_t slot = (uint8_t)(ctx->folded_slot - DSD_DMR_MONO_RX_TS1 + 1U);
    return after.receive_identity.slot == slot
           && (after.epoch != ctx->header_lane_epoch || after.revision != ctx->header_lane_revision);
}

/* After a standalone burst (issue #637): what one the receive policy rejects or is still checking left in its lane's
   position cache (an LRRP fix, a data call line) goes before the voice lane's proof @p mono_slot / @p mono_candidate
   comes back, since the terminal judges that lane by the proof, not by the slot the burst was heard on. The proof comes
   back only onto the carrier it was proven on (a boundary during the burst, a replay retune, forgot it for good), and a
   voice LC header the call on its lane took (dmr_data_header_opened_lane_call()) applies the mono-slot rule on top of
   it. Under trunking (-fr -T) no proof comes back. */
static void
dmr_data_restore_voice_lane(const dsd_opts* opts, dsd_state* state, const dmr_data_sync_ctx* ctx, uint8_t mono_slot,
                            uint8_t mono_candidate) {
    if (state->carrier_seq != ctx->carrier_seq) {
        return;
    }
    if (ctx->cach_okay == 1 && !dsd_receive_allows(opts, state, DSD_SYNC_DMR_BS_DATA_POS, state->currentslot & 1)) {
        state->dmr_lrrp_gps[state->currentslot & 1][0] = '\0';
    }
    if (opts->dmr_mono == 1 && opts->trunk_enable == 1) {
        /* Under trunking the single-slot decoder runs a repeater's bursts on both slots (dmr_bootstrap_mono()): a lane
           proof left from conventional decoding (trunking turned on without a retune) is gone, its candidate too, as
           dmrBSBootstrap() forgets it, so it never names the slot of a call this burst opened on its own slot. */
        dmr_mono_slot_forget(state);
        return;
    }
    state->dmr_mono_rx_slot = mono_slot;
    state->dmr_mono_rx_candidate = mono_candidate;
    if (dmr_data_header_opened_lane_call(state, ctx)) {
        dmr_mono_slot_note(state, 1, (unsigned int)(ctx->folded_slot - DSD_DMR_MONO_RX_TS1));
    }
}

/* A burst of another sender kind on its lane interrupts what the lane held (issue #800, fail closed), by its sync word
   alone, whether or not anything of the burst decodes: an MS-sourced or direct-mode burst names its lane before it is
   read (dmr_data_note_unread()), a repeater's once its CACH is read, both lanes when it is not
   (dmr_data_note_cach()). Returns whether the burst is a repeater's. */
static int
dmr_data_note_unread(const dsd_opts* opts, dsd_state* state) {
    const int repeater_burst = DSD_SYNC_IS_DMR_BS(state->synctype);
    if (!repeater_burst || dsd_state_sync_readback_invalid(state) != 0U) {
        dmr_note_unread_burst(opts, state);
    }
    return repeater_burst;
}

static void
dmr_data_note_cach(const dsd_opts* opts, dsd_state* state, int repeater_burst, int cach_read) {
    if (!repeater_burst) {
        return;
    }
    if (cach_read) {
        dmr_note_burst_lane(opts, state);
    } else {
        dmr_note_unread_burst(opts, state);
    }
}

/* A repeater's burst the hunt read whole, for the run of bursts the next voice burst takes its slot from
   (dmr_slot_run.h): only one the colour-code gate took, on one stream timeline, goes on it; any other breaks the run
   (dmr_data_sync_run()). Before the burst's dispatch, which may move the receiver: the run then stays with the reception it
   was heard on. */
static void
dmr_data_note_slot_run(dmr_data_sync_ctx* ctx, const dmr_slot_run_place* at) {
    dsd_state* state = ctx->state;
    if (state->dmr_stereo != 0 || ctx->confidence_locked == 0 || ctx->origin != DMR_BURST_ORIGIN_BS
        || state->symbol_clock_epoch != at->epoch) {
        return;
    }
    dmr_slot_run_note(state, at, ctx->tact_slot, (uint8_t)state->color_code);
    ctx->on_slot_run = 1;
}

static void
dmr_data_sync_run(dsd_opts* opts, dsd_state* state, int loop_slot) {
    const int repeater_burst = dmr_data_note_unread(opts, state);
    /* A read-back not all the stream's (dsd_state_sync_readback_invalid(): a cold start or an acquisition reset left no
       soft history to re-read what noCarrier() cleared) holds the burst's CACH, then the first half of its payload and
       slot type: nothing of the burst decodes. Its live half is read past, as a decoded burst's is. */
    if (dsd_state_sync_readback_invalid(state) != 0U) {
        if (state->dmr_stereo == 0) {
            skipDibit(opts, state, 5 + 49);
            skipDibit(opts, state, 12 + 49 + 5);
        }
        DSD_FPRINTF(stderr, "\n");
        dmr_slot_run_clear(state);
        return;
    }
    const dmr_slot_run_place at = dmr_slot_run_here(opts, state);
    dmr_data_sync_ctx ctx;
    dmr_data_sync_init_ctx(&ctx, opts, state, loop_slot);
    char debug_line[192];
    debug_line[0] = '\0';
    /* The receive slot (issue #637). A standalone data burst is decoded as a two-slot burst, by its CACH's own slot, so
       it is judged by that slot and not by the one the single-slot decoder proved for its voice lane, which is kept for
       the voice that follows. A data burst the single-slot decoder reads (MS mode) takes its slot as its voice does: a
       direct-mode sync word names it, a repeater's CACH proves it, and otherwise it stays Checking. */
    const int standalone = state->dmr_ms_mode != 1;
    const uint8_t mono_slot = state->dmr_mono_rx_slot;
    const uint8_t mono_candidate = state->dmr_mono_rx_candidate;
    if (standalone) {
        dmr_mono_slot_forget(state);
    } else {
        dmr_mono_slot_begin(state);
    }

    const int cach_read = dmr_data_collect_cach(&ctx);
    dmr_data_note_cach(opts, state, repeater_burst, cach_read);
    if (cach_read) {
        dmr_data_collect_first_half(&ctx);
        dmr_data_collect_slot_type_prefix(&ctx);
        dmr_data_collect_sync(&ctx);
        dmr_data_print_slot(&ctx, 0);
        const int slot_type_read = dmr_data_collect_slot_type_suffix(&ctx);
        dmr_data_print_slot(&ctx, 1);
        if (slot_type_read) {
            dmr_data_collect_second_half(&ctx);
            if (dmr_data_carrier_left(&ctx)) {
                /* The carrier boundary moved while the burst's live half was read (issue #575): the CACH read before
                   it may complete a short LC of the carrier left, which would decode after the boundary ended that
                   carrier's calls. Or an input interruption cut the live half, which is erasures the reader stood in.
                   Nothing in the burst dispatches, and what earlier bursts gathered goes, as on a sync loss; neither
                   is a burst FEC error. */
                dmr_reset_blocks(opts, state);
            } else {
                dmr_data_note_slot_run(&ctx, &at);
                if (opts->dmr_debug_burst != 0) {
                    (void)dmr_debug_format_burst(debug_line, sizeof(debug_line), state, state->currentslot, ctx.burst);
                }
                if (standalone) {
                    dmr_data_mark_header_lane(&ctx);
                }
                dmr_data_dispatch_burst(&ctx);
            }
        }
    }

    if (ctx.on_slot_run == 0 && state->dmr_stereo == 0) {
        dmr_slot_run_clear(state);
    }
    dmr_data_finalize(opts, state, ctx.SlotTypeOk, ctx.cach_okay);
    dmr_data_note_polarity_evidence(opts, state, &ctx);
    if (standalone) {
        dmr_data_restore_voice_lane(opts, state, &ctx, mono_slot, mono_candidate);
    }
    if (debug_line[0] != '\0') {
        DSD_FPRINTF(stderr, "%s\n", debug_line);
    }
}

void
dmr_data_sync(dsd_opts* opts, dsd_state* state) {
    dmr_data_sync_run(opts, state, -1);
}

void
dmr_data_sync_loop_slot(dsd_opts* opts, dsd_state* state, uint8_t slot) {
    dmr_data_sync_run(opts, state, slot & 1U);
}
