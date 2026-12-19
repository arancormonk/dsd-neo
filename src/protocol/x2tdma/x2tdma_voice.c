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

#include <dsd-neo/core/ambe_interleave.h>
#include <dsd-neo/core/ambe_soft.h>
#include <dsd-neo/core/audio.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/dibit.h>
#include <dsd-neo/core/events.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/parse.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/sync_patterns.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/core/vocoder.h>
#include <dsd-neo/protocol/x2tdma/x2tdma.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "x2tdma_frame.h"

typedef struct {
    /* The burst's three AMBE frames, and beside each the confidence of each of its bits (ambe_soft.h): both cleared
       whole with the context, filled together, and joined only when a frame goes to the vocoder. */
    char ambe_fr[4][24];
    char ambe_fr2[4][24];
    char ambe_fr3[4][24];
    uint8_t conf[4][24];
    uint8_t conf2[4][24];
    uint8_t conf3[4][24];
    char sync[25];
    char syncdata[25];
    char lcformat[9];
    char mfid[9];
    char lcinfo[57];
    char cachdata[13];
    char mi[73];
    int mutecurrentslot;
    int eeei;
    int aiei;
    int msMode;
    /* The carrier count (state->carrier_seq) the superframe began on (issue #575). */
    uint32_t carrier_seq;
    /* How many of the oldest of the 144 dibits the first slot is read back from are not the stream's
       (dsd_x2tdma_readback_invalid()). */
    unsigned int readback_invalid;
    /* X2-TDMA sync words read in their places after the one that started the superframe: the other timeslot's bursts,
       and this timeslot's later ones. Nothing else in a superframe can fail a check, so they are what tells it from
       noise that passed one sync word (dsd_state::tdma_carrier). */
    int corroborating_syncs;
    /* The superframe follows a whole one on this carrier with no hunt gap (dsd_state::x2tdma_superframe_*): how direct
       mode, whose other timeslot carries no sync word, corroborates. */
    int follows_superframe;
    /* A superframe before it in this transmission proved itself (dsd_state::x2tdma_corroborated). */
    int transmission_corroborated;
    /* The timeslots whose encryption this superframe learned with no call open
       (dsd_state::x2tdma_superframe_pre_call_crypto, once the superframe is whole). */
    uint8_t pre_call_crypto;
} x2tdma_voice_ctx;

/* The symbols between the end of a whole voice superframe and the end of the next one's sync word when that sync
   follows with no hunt gap: the sync word itself. Twelve bursts of 144 dibits make a superframe; the decoder reads
   all of it after the sync that started it but this last sync word. */
#define X2TDMA_SUPERFRAME_CHAIN_GAP 24

/* Whether the carrier boundary moved the carrier count since the superframe began (issue #575): a replay read adopting
   a recorded retune. What was read before the move belongs to the carrier left, so from there nothing decodes or
   publishes, as on a sync loss. Nor once an input interruption cut the superframe, whose rest is erasures the reader
   stood in. */
static int
x2tdma_carrier_left(const x2tdma_voice_ctx* ctx, const dsd_state* state) {
    return dsd_state_frame_read_lost(state, ctx->carrier_seq);
}

/* Whether anything beyond the sync word that started the superframe says it is X2-TDMA: a later sync word in its place
   (the other timeslot's, read after each burst), or a whole superframe before it with no hunt gap. */
static int
x2tdma_superframe_proves_itself(const x2tdma_voice_ctx* ctx) {
    return ctx->corroborating_syncs > 0 || ctx->follows_superframe;
}

/* Voice plays, and a voice call is observed, only from a corroborated transmission: this superframe proves itself
   (x2tdma_superframe_proves_itself()), or one before it on the carrier did, with no sync loss, acquisition reset or
   carrier boundary since (dsd_state::x2tdma_corroborated). One sync word is no call: matched once on noise, it played
   the superframe behind it and opened a call with no identity. A transmission's first burst (three frames, 60 ms) is
   read past, and in direct mode its whole first superframe (360 ms); a hunt gap later in the call costs nothing. */
static int
x2tdma_superframe_corroborated(const x2tdma_voice_ctx* ctx) {
    return ctx->transmission_corroborated || x2tdma_superframe_proves_itself(ctx);
}

/* A frame and its bits' confidences go to the vocoder as soft decisions. */
static void
x2tdma_process_voice_frame(dsd_opts* opts, dsd_state* state, char ambe_fr[4][24], uint8_t conf[4][24]) {
    dsd_vocoder_soft_bit soft[4][24];
    dsd_ambe_2450_join_soft(ambe_fr, conf, soft);
    processMbeFrameSoft(opts, state, DSD_VOICE_PROTOCOL_X2TDMA, NULL, soft, NULL);
    dsd_play_synthesized_voice(opts, state);
}

/* The next dibit of slot @p j: from the stream after the first slot, else read-back position *@p readback_pos (0 the
   oldest of the 144: the accept's re-read before the sync word, the sync word from dibit_buf), which the polarity
   inversion corrects as digitize() corrects the stream's (the high bit). @p conf (may be NULL) gets its two bits'
   confidences, as the slicer measured them. */
static int
x2tdma_read_slot_dibit(dsd_opts* opts, dsd_state* state, int j, int* readback_pos, uint8_t conf[2]) {
    dsd_dibit_soft_t soft;
    int dibit;

    if (j > 0) {
        if (conf == NULL) {
            return get_dibit_and_analog_signal(opts, state, NULL);
        }
        dibit = getDibitSoft(opts, state, &soft);
        dsd_dibit_bit_confidences(&soft, conf);
        return dibit;
    }

    dibit = dsd_x2tdma_readback_dibit(state, DSD_X2TDMA_VOICE_READBACK, *readback_pos, &soft);
    (*readback_pos)++;
    if (conf != NULL) {
        dsd_dibit_bit_confidences(&soft, conf);
    }
    if (opts->inverted_x2tdma == 1) {
        dibit = (dibit ^ 2);
    }
    return dibit;
}

static void
x2tdma_skip_prev_half(dsd_opts* opts, dsd_state* state, int j, int* readback_pos) {
    int i;

    for (i = 0; i < 54; i++) {
        if (j > 0) {
            (void)get_dibit_and_analog_signal(opts, state, NULL);
        } else {
            (*readback_pos)++;
        }
    }
}

static void
x2tdma_update_currentslot_from_cach(dsd_state* state, int dibit) {
    state->currentslot = (1 & (dibit >> 1)); // bit 1
    if (state->currentslot == 0) {
        state->slot0light[0] = '[';
        state->slot0light[6] = ']';
        state->slot1light[0] = ' ';
        state->slot1light[6] = ' ';
    } else {
        state->slot1light[0] = '[';
        state->slot1light[6] = ']';
        state->slot0light[0] = ' ';
        state->slot0light[6] = ' ';
    }
}

static void
x2tdma_read_cach_from_slot(dsd_opts* opts, dsd_state* state, int j, int* readback_pos, char cachdata[13], int blind) {
    int i;

    for (i = 0; i < 12; i++) {
        cachdata[i] = x2tdma_read_slot_dibit(opts, state, j, readback_pos, NULL);
        if (i == 2 && !blind) {
            x2tdma_update_currentslot_from_cach(state, cachdata[i]);
        }
    }
    cachdata[12] = 0;
}

static void
x2tdma_read_cach_from_stream(dsd_opts* opts, dsd_state* state, char cachdata[13]) {
    int i;

    for (i = 0; i < 12; i++) {
        cachdata[i] = get_dibit_and_analog_signal(opts, state, NULL);
    }
    cachdata[12] = 0;
}

static void
x2tdma_fill_ambe_from_slot(dsd_opts* opts, dsd_state* state, int j, int* readback_pos, char frame[4][24],
                           uint8_t conf[4][24], int start, int count) {
    for (int i = 0; i < count; i++) {
        uint8_t bit_conf[2];
        const int dibit = x2tdma_read_slot_dibit(opts, state, j, readback_pos, bit_conf);
        dsd_ambe_2450_put_dibit(frame, conf, start + i, dibit, bit_conf[0], bit_conf[1]);
    }
}

static void
x2tdma_fill_ambe_from_stream(dsd_opts* opts, dsd_state* state, char frame[4][24], uint8_t conf[4][24], int start,
                             int count) {
    for (int i = 0; i < count; i++) {
        dsd_dibit_soft_t soft;
        uint8_t bit_conf[2];
        const int dibit = getDibitSoft(opts, state, &soft);
        dsd_dibit_bit_confidences(&soft, bit_conf);
        dsd_ambe_2450_put_dibit(frame, conf, start + i, dibit, bit_conf[0], bit_conf[1]);
    }
}

static void
x2tdma_read_sync_from_slot(dsd_opts* opts, dsd_state* state, int j, int* readback_pos, char sync[25],
                           char syncdata[25]) {
    for (int i = 0; i < 24; i++) {
        int dibit = x2tdma_read_slot_dibit(opts, state, j, readback_pos, NULL);
        syncdata[i] = dibit;
        sync[i] = (dibit | 1) + 48;
    }
    sync[24] = 0;
    syncdata[24] = 0;
}

static void
x2tdma_read_sync_from_stream(dsd_opts* opts, dsd_state* state, char sync[25], char syncdata[25]) {
    for (int i = 0; i < 24; i++) {
        int dibit = get_dibit_and_analog_signal(opts, state, NULL);
        syncdata[i] = dibit;
        sync[i] = (dibit | 1) + 48;
    }
    sync[24] = 0;
    syncdata[24] = 0;
}

static void
x2tdma_update_mute_and_lights(x2tdma_voice_ctx* ctx, dsd_state* state) {
    if (dsd_x2tdma_sync_is_data(ctx->sync)) {
        ctx->mutecurrentslot = 1;
        if (state->currentslot == 0) {
            DSD_SNPRINTF(state->slot0light, sizeof state->slot0light, "%s", "[slot0]");
        } else {
            DSD_SNPRINTF(state->slot1light, sizeof state->slot1light, "%s", "[slot1]");
        }
    } else if (dsd_x2tdma_sync_is_voice(ctx->sync)) {
        ctx->mutecurrentslot = 0;
        if (state->currentslot == 0) {
            DSD_SNPRINTF(state->slot0light, sizeof state->slot0light, "%s", "[SLOT0]");
        } else {
            DSD_SNPRINTF(state->slot1light, sizeof state->slot1light, "%s", "[SLOT1]");
        }
    }
}

static void
x2tdma_update_call_transition(dsd_opts* opts, const x2tdma_voice_ctx* ctx, dsd_state* state) {
    const uint8_t slot = (uint8_t)(state->currentslot == 1 ? 1 : 0);
    if (dsd_x2tdma_sync_is_data(ctx->sync)) {
        dsd_call_snapshot call;
        if (dsd_call_state_get(state, slot, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE
            && DSD_SYNC_IS_X2TDMA(call.protocol) && dsd_call_state_end(state, slot, 0.0) > 0) {
            dsd_event_sync_slot(opts, state, slot);
        }
    } else if (dsd_x2tdma_sync_is_voice(ctx->sync) && x2tdma_superframe_corroborated(ctx)) {
        const dsd_call_observation observation = {
            .protocol = state->synctype,
            .slot = slot,
            .kind = DSD_CALL_KIND_VOICE,
        };
        if (dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_CONTINUE) > 0) {
            dsd_event_sync_slot(opts, state, slot);
        }
    }
}

static void
x2tdma_update_ms_mode(x2tdma_voice_ctx* ctx) {
    if ((strcmp(ctx->sync, X2TDMA_MS_VOICE_SYNC) == 0) || (strcmp(ctx->sync, X2TDMA_MS_DATA_SYNC) == 0)) {
        ctx->msMode = 1;
    }
}

static void
x2tdma_decode_signal_j1(x2tdma_voice_ctx* ctx) {
    ctx->eeei = (1 & ctx->syncdata[1]);        // bit 0
    ctx->aiei = (1 & (ctx->syncdata[2] >> 1)); // bit 1

    if ((ctx->eeei == 0) && (ctx->aiei == 0)) {
        ctx->lcformat[0] = (1 & (ctx->syncdata[4] >> 1)) + 48;  // bit 1
        ctx->mfid[3] = (1 & ctx->syncdata[4]) + 48;             // bit 0
        ctx->lcinfo[6] = (1 & (ctx->syncdata[5] >> 1)) + 48;    // bit 1
        ctx->lcinfo[16] = (1 & ctx->syncdata[5]) + 48;          // bit 0
        ctx->lcinfo[26] = (1 & (ctx->syncdata[6] >> 1)) + 48;   // bit 1
        ctx->lcinfo[36] = (1 & ctx->syncdata[6]) + 48;          // bit 0
        ctx->lcinfo[46] = (1 & (ctx->syncdata[7] >> 1)) + 48;   // bit 1
        ctx->lcformat[1] = (1 & (ctx->syncdata[8] >> 1)) + 48;  // bit 1
        ctx->mfid[4] = (1 & ctx->syncdata[8]) + 48;             // bit 0
        ctx->lcinfo[7] = (1 & (ctx->syncdata[9] >> 1)) + 48;    // bit 1
        ctx->lcinfo[17] = (1 & ctx->syncdata[9]) + 48;          // bit 0
        ctx->lcinfo[27] = (1 & (ctx->syncdata[10] >> 1)) + 48;  // bit 1
        ctx->lcinfo[37] = (1 & ctx->syncdata[10]) + 48;         // bit 0
        ctx->lcinfo[47] = (1 & (ctx->syncdata[11] >> 1)) + 48;  // bit 1
        ctx->lcformat[2] = (1 & (ctx->syncdata[12] >> 1)) + 48; // bit 1
        ctx->mfid[5] = (1 & ctx->syncdata[12]) + 48;            // bit 0
        ctx->lcinfo[8] = (1 & (ctx->syncdata[13] >> 1)) + 48;   // bit 1
        ctx->lcinfo[18] = (1 & ctx->syncdata[13]) + 48;         // bit 0
        ctx->lcinfo[28] = (1 & (ctx->syncdata[14] >> 1)) + 48;  // bit 1
        ctx->lcinfo[38] = (1 & ctx->syncdata[14]) + 48;         // bit 0
        ctx->lcinfo[48] = (1 & (ctx->syncdata[15] >> 1)) + 48;  // bit 1
        ctx->lcformat[3] = (1 & (ctx->syncdata[16] >> 1)) + 48; // bit 1
        ctx->mfid[6] = (1 & ctx->syncdata[16]) + 48;            // bit 0
        ctx->lcinfo[9] = (1 & (ctx->syncdata[17] >> 1)) + 48;   // bit 1
        ctx->lcinfo[19] = (1 & ctx->syncdata[17]) + 48;         // bit 0
        ctx->lcinfo[29] = (1 & (ctx->syncdata[18] >> 1)) + 48;  // bit 1
        ctx->lcinfo[39] = (1 & ctx->syncdata[18]) + 48;         // bit 0
        ctx->lcinfo[49] = (1 & (ctx->syncdata[19] >> 1)) + 48;  // bit 1
    } else {
        ctx->mi[0] = (1 & (ctx->syncdata[4] >> 1)) + 48;   // bit 1
        ctx->mi[11] = (1 & ctx->syncdata[4]) + 48;         // bit 0
        ctx->mi[22] = (1 & (ctx->syncdata[5] >> 1)) + 48;  // bit 1
        ctx->mi[32] = (1 & ctx->syncdata[5]) + 48;         // bit 0
        ctx->mi[42] = (1 & (ctx->syncdata[6] >> 1)) + 48;  // bit 1
        ctx->mi[52] = (1 & ctx->syncdata[6]) + 48;         // bit 0
        ctx->mi[62] = (1 & (ctx->syncdata[7] >> 1)) + 48;  // bit 1
        ctx->mi[1] = (1 & (ctx->syncdata[8] >> 1)) + 48;   // bit 1
        ctx->mi[12] = (1 & ctx->syncdata[8]) + 48;         // bit 0
        ctx->mi[23] = (1 & (ctx->syncdata[9] >> 1)) + 48;  // bit 1
        ctx->mi[33] = (1 & ctx->syncdata[9]) + 48;         // bit 0
        ctx->mi[43] = (1 & (ctx->syncdata[10] >> 1)) + 48; // bit 1
        ctx->mi[53] = (1 & ctx->syncdata[10]) + 48;        // bit 0
        ctx->mi[63] = (1 & (ctx->syncdata[11] >> 1)) + 48; // bit 1
        ctx->mi[2] = (1 & (ctx->syncdata[12] >> 1)) + 48;  // bit 1
        ctx->mi[13] = (1 & ctx->syncdata[12]) + 48;        // bit 0
        ctx->mi[24] = (1 & (ctx->syncdata[13] >> 1)) + 48; // bit 1
        ctx->mi[34] = (1 & ctx->syncdata[13]) + 48;        // bit 0
        ctx->mi[44] = (1 & (ctx->syncdata[14] >> 1)) + 48; // bit 1
        ctx->mi[54] = (1 & ctx->syncdata[14]) + 48;        // bit 0
        ctx->mi[64] = (1 & (ctx->syncdata[15] >> 1)) + 48; // bit 1
        ctx->mi[3] = (1 & (ctx->syncdata[16] >> 1)) + 48;  // bit 1
        ctx->mi[14] = (1 & ctx->syncdata[16]) + 48;        // bit 0
        ctx->mi[25] = (1 & (ctx->syncdata[17] >> 1)) + 48; // bit 1
        ctx->mi[35] = (1 & ctx->syncdata[17]) + 48;        // bit 0
        ctx->mi[45] = (1 & (ctx->syncdata[18] >> 1)) + 48; // bit 1
        ctx->mi[55] = (1 & ctx->syncdata[18]) + 48;        // bit 0
        ctx->mi[65] = (1 & (ctx->syncdata[19] >> 1)) + 48; // bit 1
    }
}

static void
x2tdma_decode_signal_j2(x2tdma_voice_ctx* ctx) {
    if ((ctx->eeei == 0) && (ctx->aiei == 0)) {
        ctx->lcformat[4] = (1 & (ctx->syncdata[4] >> 1)) + 48;  // bit 1
        ctx->mfid[7] = (1 & ctx->syncdata[4]) + 48;             // bit 0
        ctx->lcinfo[10] = (1 & (ctx->syncdata[5] >> 1)) + 48;   // bit 1
        ctx->lcinfo[20] = (1 & ctx->syncdata[5]) + 48;          // bit 0
        ctx->lcinfo[30] = (1 & (ctx->syncdata[6] >> 1)) + 48;   // bit 1
        ctx->lcinfo[40] = (1 & ctx->syncdata[6]) + 48;          // bit 0
        ctx->lcinfo[50] = (1 & (ctx->syncdata[7] >> 1)) + 48;   // bit 1
        ctx->lcformat[5] = (1 & (ctx->syncdata[8] >> 1)) + 48;  // bit 1
        ctx->lcinfo[0] = (1 & ctx->syncdata[8]) + 48;           // bit 0
        ctx->lcinfo[11] = (1 & (ctx->syncdata[9] >> 1)) + 48;   // bit 1
        ctx->lcinfo[21] = (1 & ctx->syncdata[9]) + 48;          // bit 0
        ctx->lcinfo[31] = (1 & (ctx->syncdata[10] >> 1)) + 48;  // bit 1
        ctx->lcinfo[41] = (1 & ctx->syncdata[10]) + 48;         // bit 0
        ctx->lcinfo[51] = (1 & (ctx->syncdata[11] >> 1)) + 48;  // bit 1
        ctx->lcformat[6] = (1 & (ctx->syncdata[12] >> 1)) + 48; // bit 1
        ctx->lcinfo[1] = (1 & ctx->syncdata[12]) + 48;          // bit 0
        ctx->lcinfo[12] = (1 & (ctx->syncdata[13] >> 1)) + 48;  // bit 1
        ctx->lcinfo[22] = (1 & ctx->syncdata[13]) + 48;         // bit 0
        ctx->lcinfo[32] = (1 & (ctx->syncdata[14] >> 1)) + 48;  // bit 1
        ctx->lcinfo[42] = (1 & ctx->syncdata[14]) + 48;         // bit 0
        ctx->lcinfo[52] = (1 & (ctx->syncdata[15] >> 1)) + 48;  // bit 1
        ctx->lcformat[7] = (1 & (ctx->syncdata[16] >> 1)) + 48; // bit 1
        ctx->lcinfo[2] = (1 & ctx->syncdata[16]) + 48;          // bit 0
        ctx->lcinfo[13] = (1 & (ctx->syncdata[17] >> 1)) + 48;  // bit 1
        ctx->lcinfo[23] = (1 & ctx->syncdata[17]) + 48;         // bit 0
        ctx->lcinfo[33] = (1 & (ctx->syncdata[18] >> 1)) + 48;  // bit 1
        ctx->lcinfo[43] = (1 & ctx->syncdata[18]) + 48;         // bit 0
        ctx->lcinfo[53] = (1 & (ctx->syncdata[19] >> 1)) + 48;  // bit 1
    } else {
        ctx->mi[4] = (1 & (ctx->syncdata[4] >> 1)) + 48;   // bit 1
        ctx->mi[15] = (1 & ctx->syncdata[4]) + 48;         // bit 0
        ctx->mi[26] = (1 & (ctx->syncdata[5] >> 1)) + 48;  // bit 1
        ctx->mi[36] = (1 & ctx->syncdata[5]) + 48;         // bit 0
        ctx->mi[46] = (1 & (ctx->syncdata[6] >> 1)) + 48;  // bit 1
        ctx->mi[56] = (1 & ctx->syncdata[6]) + 48;         // bit 0
        ctx->mi[66] = (1 & (ctx->syncdata[7] >> 1)) + 48;  // bit 1
        ctx->mi[5] = (1 & (ctx->syncdata[8] >> 1)) + 48;   // bit 1
        ctx->mi[16] = (1 & ctx->syncdata[8]) + 48;         // bit 0
        ctx->mi[27] = (1 & (ctx->syncdata[9] >> 1)) + 48;  // bit 1
        ctx->mi[37] = (1 & ctx->syncdata[9]) + 48;         // bit 0
        ctx->mi[47] = (1 & (ctx->syncdata[10] >> 1)) + 48; // bit 1
        ctx->mi[57] = (1 & ctx->syncdata[10]) + 48;        // bit 0
        ctx->mi[67] = (1 & (ctx->syncdata[11] >> 1)) + 48; // bit 1
        ctx->mi[6] = (1 & (ctx->syncdata[12] >> 1)) + 48;  // bit 1
        ctx->mi[17] = (1 & ctx->syncdata[12]) + 48;        // bit 0
        ctx->mi[28] = (1 & (ctx->syncdata[13] >> 1)) + 48; // bit 1
        ctx->mi[38] = (1 & ctx->syncdata[13]) + 48;        // bit 0
        ctx->mi[48] = (1 & (ctx->syncdata[14] >> 1)) + 48; // bit 1
        ctx->mi[58] = (1 & ctx->syncdata[14]) + 48;        // bit 0
        ctx->mi[68] = (1 & (ctx->syncdata[15] >> 1)) + 48; // bit 1
        ctx->mi[7] = (1 & (ctx->syncdata[16] >> 1)) + 48;  // bit 1
        ctx->mi[18] = (1 & ctx->syncdata[16]) + 48;        // bit 0
        ctx->mi[29] = (1 & (ctx->syncdata[17] >> 1)) + 48; // bit 1
        ctx->mi[39] = (1 & ctx->syncdata[17]) + 48;        // bit 0
        ctx->mi[49] = (1 & (ctx->syncdata[18] >> 1)) + 48; // bit 1
        ctx->mi[59] = (1 & ctx->syncdata[18]) + 48;        // bit 0
        ctx->mi[69] = (1 & (ctx->syncdata[19] >> 1)) + 48; // bit 1
    }
}

static void
x2tdma_decode_signal_j3(const x2tdma_voice_ctx* ctx, dsd_state* state) {
    int burstd = (1 & ctx->syncdata[1]); // bit 0

    state->algid[0] = (1 & (ctx->syncdata[4] >> 1)) + 48; // bit 1
    state->algid[1] = (1 & ctx->syncdata[4]) + 48;        // bit 0
    state->algid[2] = (1 & (ctx->syncdata[5] >> 1)) + 48; // bit 1
    state->algid[3] = (1 & ctx->syncdata[5]) + 48;        // bit 0
    if (burstd == 0) {
        state->algid[4] = (1 & (ctx->syncdata[8] >> 1)) + 48; // bit 1
        state->algid[5] = (1 & ctx->syncdata[8]) + 48;        // bit 0
        state->algid[6] = (1 & (ctx->syncdata[9] >> 1)) + 48; // bit 1
        state->algid[7] = (1 & ctx->syncdata[9]) + 48;        // bit 0

        state->keyid[0] = (1 & (ctx->syncdata[10] >> 1)) + 48;  // bit 1
        state->keyid[1] = (1 & ctx->syncdata[10]) + 48;         // bit 0
        state->keyid[2] = (1 & (ctx->syncdata[11] >> 1)) + 48;  // bit 1
        state->keyid[3] = (1 & ctx->syncdata[11]) + 48;         // bit 0
        state->keyid[4] = (1 & (ctx->syncdata[12] >> 1)) + 48;  // bit 1
        state->keyid[5] = (1 & ctx->syncdata[12]) + 48;         // bit 0
        state->keyid[6] = (1 & (ctx->syncdata[13] >> 1)) + 48;  // bit 1
        state->keyid[7] = (1 & ctx->syncdata[13]) + 48;         // bit 0
        state->keyid[8] = (1 & (ctx->syncdata[14] >> 1)) + 48;  // bit 1
        state->keyid[9] = (1 & ctx->syncdata[14]) + 48;         // bit 0
        state->keyid[10] = (1 & (ctx->syncdata[15] >> 1)) + 48; // bit 1
        state->keyid[11] = (1 & ctx->syncdata[15]) + 48;        // bit 0
        state->keyid[12] = (1 & (ctx->syncdata[16] >> 1)) + 48; // bit 1
        state->keyid[13] = (1 & ctx->syncdata[16]) + 48;        // bit 0
        state->keyid[14] = (1 & (ctx->syncdata[17] >> 1)) + 48; // bit 1
        state->keyid[15] = (1 & ctx->syncdata[17]) + 48;        // bit 0
    } else {
        DSD_SNPRINTF(state->algid, sizeof(state->algid), "________");
        DSD_SNPRINTF(state->keyid, sizeof(state->keyid), "________________");
    }
}

static void
x2tdma_decode_signal_j4(x2tdma_voice_ctx* ctx) {
    if ((ctx->eeei == 0) && (ctx->aiei == 0)) {
        ctx->mfid[0] = (1 & (ctx->syncdata[4] >> 1)) + 48;     // bit 1
        ctx->lcinfo[3] = (1 & ctx->syncdata[4]) + 48;          // bit 0
        ctx->lcinfo[14] = (1 & (ctx->syncdata[5] >> 1)) + 48;  // bit 1
        ctx->lcinfo[24] = (1 & ctx->syncdata[5]) + 48;         // bit 0
        ctx->lcinfo[34] = (1 & (ctx->syncdata[6] >> 1)) + 48;  // bit 1
        ctx->lcinfo[44] = (1 & ctx->syncdata[6]) + 48;         // bit 0
        ctx->lcinfo[54] = (1 & (ctx->syncdata[7] >> 1)) + 48;  // bit 1
        ctx->mfid[1] = (1 & (ctx->syncdata[8] >> 1)) + 48;     // bit 1
        ctx->lcinfo[4] = (1 & ctx->syncdata[8]) + 48;          // bit 0
        ctx->lcinfo[15] = (1 & (ctx->syncdata[9] >> 1)) + 48;  // bit 1
        ctx->lcinfo[25] = (1 & ctx->syncdata[9]) + 48;         // bit 0
        ctx->lcinfo[35] = (1 & (ctx->syncdata[10] >> 1)) + 48; // bit 1
        ctx->lcinfo[45] = (1 & ctx->syncdata[10]) + 48;        // bit 0
        ctx->lcinfo[55] = (1 & (ctx->syncdata[11] >> 1)) + 48; // bit 1
        ctx->mfid[2] = (1 & (ctx->syncdata[12] >> 1)) + 48;    // bit 1
        ctx->lcinfo[5] = (1 & ctx->syncdata[12]) + 48;         // bit 0
    } else {
        ctx->mi[8] = (1 & (ctx->syncdata[4] >> 1)) + 48;   // bit 1
        ctx->mi[19] = (1 & ctx->syncdata[4]) + 48;         // bit 0
        ctx->mi[30] = (1 & (ctx->syncdata[5] >> 1)) + 48;  // bit 1
        ctx->mi[40] = (1 & ctx->syncdata[5]) + 48;         // bit 0
        ctx->mi[50] = (1 & (ctx->syncdata[6] >> 1)) + 48;  // bit 1
        ctx->mi[60] = (1 & ctx->syncdata[6]) + 48;         // bit 0
        ctx->mi[70] = (1 & (ctx->syncdata[7] >> 1)) + 48;  // bit 1
        ctx->mi[9] = (1 & (ctx->syncdata[8] >> 1)) + 48;   // bit 1
        ctx->mi[20] = (1 & ctx->syncdata[8]) + 48;         // bit 0
        ctx->mi[31] = (1 & (ctx->syncdata[9] >> 1)) + 48;  // bit 1
        ctx->mi[41] = (1 & ctx->syncdata[9]) + 48;         // bit 0
        ctx->mi[51] = (1 & (ctx->syncdata[10] >> 1)) + 48; // bit 1
        ctx->mi[61] = (1 & ctx->syncdata[10]) + 48;        // bit 0
        ctx->mi[71] = (1 & (ctx->syncdata[11] >> 1)) + 48; // bit 1
        ctx->mi[10] = (1 & (ctx->syncdata[12] >> 1)) + 48; // bit 1
        ctx->mi[21] = (1 & ctx->syncdata[12]) + 48;        // bit 0
    }
}

static void
x2tdma_decode_signaling(int j, x2tdma_voice_ctx* ctx, dsd_state* state) {
    switch (j) {
        case 1: x2tdma_decode_signal_j1(ctx); break;
        case 2: x2tdma_decode_signal_j2(ctx); break;
        case 3: x2tdma_decode_signal_j3(ctx, state); break;
        case 4: x2tdma_decode_signal_j4(ctx); break;
        default: break;
    }
}

/* The encryption burst @p j's voice frames are judged by (dsd_state::x2tdma_slot_crypto), set before they decode. The
   indicators arrive in the second burst (x2tdma_decode_signal_j1()), so the first burst's frames keep what the previous
   superframe of the same transmission said, and are unknown in its first superframe: a clear <-> encrypted change
   inside a call applies from the second burst. The transmission, not the call epoch: a fade the call state heals is
   the same transmission. So is the superframe a call opens on when it follows, with no hunt gap, one read on the same
   timeslot before any call was open (direct mode, whose first superframe nothing corroborates): its first burst keeps
   the verdict that superframe learned there under no call. A verdict another timeslot learned, or one left from before
   the last superframe, is not this one's. */
static void
x2tdma_note_slot_crypto(x2tdma_voice_ctx* ctx, dsd_state* state, int j) {
    const int slot = state->currentslot == 1 ? 1 : 0;
    dsd_call_snapshot call;
    uint64_t transmission = 0U;
    if (dsd_call_state_get(state, (uint8_t)slot, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE
        && DSD_SYNC_IS_X2TDMA(call.protocol)) {
        transmission = dsd_call_snapshot_transmission(&call);
    }
    const unsigned int slot_bit = 1U << (unsigned int)slot;
    if (j > 0) {
        state->x2tdma_slot_crypto[slot] =
            (ctx->eeei != 0 || ctx->aiei != 0) ? DSD_X2TDMA_CRYPTO_ENCRYPTED : DSD_X2TDMA_CRYPTO_CLEAR;
        if (transmission == 0U) {
            ctx->pre_call_crypto |= (uint8_t)slot_bit;
        }
    } else if (transmission == 0U
               || (state->x2tdma_slot_crypto_transmission[slot] != transmission
                   && !(state->x2tdma_slot_crypto_transmission[slot] == 0U && ctx->follows_superframe
                        && (state->x2tdma_superframe_pre_call_crypto & slot_bit) != 0U))) {
        state->x2tdma_slot_crypto[slot] = DSD_X2TDMA_CRYPTO_UNKNOWN;
    }
    state->x2tdma_slot_crypto_transmission[slot] = transmission;
}

static void
x2tdma_process_voice_frames(dsd_opts* opts, dsd_state* state, x2tdma_voice_ctx* ctx) {
    x2tdma_fill_ambe_from_stream(opts, state, ctx->ambe_fr2, ctx->conf2, 18, 18);
    if (x2tdma_carrier_left(ctx, state)) {
        return;
    }

    const int plays = ctx->mutecurrentslot == 0 && x2tdma_superframe_corroborated(ctx);
    if (ctx->mutecurrentslot == 0) {
        if (state->firstframe == 1) {
            // We don't know if anything before first sync after no carrier is valid.
            state->firstframe = 0;
        } else if (plays) {
            x2tdma_process_voice_frame(opts, state, ctx->ambe_fr, ctx->conf);
            x2tdma_process_voice_frame(opts, state, ctx->ambe_fr2, ctx->conf2);
        }
    }

    x2tdma_fill_ambe_from_stream(opts, state, ctx->ambe_fr3, ctx->conf3, 0, 36);
    if (x2tdma_carrier_left(ctx, state)) {
        return;
    }
    /* A data or idle timeslot mixes nothing: every voice frame of either timeslot was mixed right after it was
       decoded, so nothing is pending (issue #654). */
    if (plays) {
        x2tdma_process_voice_frame(opts, state, ctx->ambe_fr3, ctx->conf3);
    }
}

static void
x2tdma_update_next_slot_lights(const x2tdma_voice_ctx* ctx, dsd_state* state) {
    if ((strcmp(ctx->sync, X2TDMA_BS_DATA_SYNC) == 0) || (ctx->msMode == 1)) {
        if (state->currentslot == 0) {
            DSD_SNPRINTF(state->slot1light, sizeof(state->slot1light), " slot1 ");
        } else {
            DSD_SNPRINTF(state->slot0light, sizeof(state->slot0light), " slot0 ");
        }
    } else if (strcmp(ctx->sync, X2TDMA_BS_VOICE_SYNC) == 0) {
        if (state->currentslot == 0) {
            DSD_SNPRINTF(state->slot1light, sizeof(state->slot1light), " SLOT1 ");
        } else {
            DSD_SNPRINTF(state->slot0light, sizeof(state->slot0light), " SLOT0 ");
        }
    }
}

/* Counts the sync word just read when it is an X2-TDMA one, unless it is the superframe's first (@p j 0: the sync that
   started it, read back from the buffer). @p j is -1 for the other timeslot's sync word. */
static void
x2tdma_note_corroborating_sync(x2tdma_voice_ctx* ctx, int j) {
    if (j != 0 && (dsd_x2tdma_sync_is_voice(ctx->sync) || dsd_x2tdma_sync_is_data(ctx->sync))) {
        ctx->corroborating_syncs++;
    }
}

/* The first slot read back when the read-back's CACH is not the stream's (dsd_x2tdma_readback_invalid(), of the 144:
   the other slot's half, then the CACH): the CACH names the slot, so nothing of this one decodes, neither its voice
   nor the call it would observe. Its sync is read and its live half read past. */
static int
x2tdma_process_blind_slot(dsd_opts* opts, dsd_state* state, x2tdma_voice_ctx* ctx, int* readback_pos) {
    x2tdma_fill_ambe_from_slot(opts, state, 0, readback_pos, ctx->ambe_fr, ctx->conf, 0, 36);
    x2tdma_fill_ambe_from_slot(opts, state, 0, readback_pos, ctx->ambe_fr2, ctx->conf2, 0, 18);
    x2tdma_read_sync_from_slot(opts, state, 0, readback_pos, ctx->sync, ctx->syncdata);
    x2tdma_update_ms_mode(ctx);
    if (dsd_x2tdma_sync_is_voice(ctx->sync)) {
        /* The frames before the first sync after no carrier are the ones the next burst need not skip: these were. */
        state->firstframe = 0;
    }
    x2tdma_fill_ambe_from_stream(opts, state, ctx->ambe_fr2, ctx->conf2, 18, 18);
    x2tdma_fill_ambe_from_stream(opts, state, ctx->ambe_fr3, ctx->conf3, 0, 36);
    return !x2tdma_carrier_left(ctx, state);
}

/* One slot of the superframe; 0 once the carrier boundary moved the carrier count since the superframe began. */
static int
x2tdma_process_slot_iteration(dsd_opts* opts, dsd_state* state, x2tdma_voice_ctx* ctx, int j, int* readback_pos) {
    const int blind = j == 0 && ctx->readback_invalid > 54U;
    x2tdma_skip_prev_half(opts, state, j, readback_pos);
    x2tdma_read_cach_from_slot(opts, state, j, readback_pos, ctx->cachdata, blind);
    if (blind && !x2tdma_process_blind_slot(opts, state, ctx, readback_pos)) {
        return 0;
    }
    if (blind) {
        x2tdma_read_cach_from_stream(opts, state, ctx->cachdata);
        skipDibit(opts, state, 54);
        x2tdma_read_sync_from_stream(opts, state, ctx->sync, ctx->syncdata);
        x2tdma_note_corroborating_sync(ctx, -1);
        return 1;
    }

    x2tdma_fill_ambe_from_slot(opts, state, j, readback_pos, ctx->ambe_fr, ctx->conf, 0, 36);
    x2tdma_fill_ambe_from_slot(opts, state, j, readback_pos, ctx->ambe_fr2, ctx->conf2, 0, 18);

    x2tdma_read_sync_from_slot(opts, state, j, readback_pos, ctx->sync, ctx->syncdata);
    if (x2tdma_carrier_left(ctx, state)) {
        return 0;
    }
    x2tdma_note_corroborating_sync(ctx, j);
    x2tdma_update_mute_and_lights(ctx, state);
    x2tdma_update_call_transition(opts, ctx, state);
    x2tdma_update_ms_mode(ctx);

    if ((j == 0) && (opts->errorbars == 1)) {
        DSD_FPRINTF(stderr, "%s %s  VOICE e:", state->slot0light, state->slot1light);
    }

    x2tdma_decode_signaling(j, ctx, state);
    x2tdma_note_slot_crypto(ctx, state, j);
    x2tdma_process_voice_frames(opts, state, ctx);
    if (x2tdma_carrier_left(ctx, state)) {
        return 0;
    }

    x2tdma_read_cach_from_stream(opts, state, ctx->cachdata);
    skipDibit(opts, state, 54);
    x2tdma_read_sync_from_stream(opts, state, ctx->sync, ctx->syncdata);
    /* One read across a carrier boundary counts for nothing: the superframe then publishes nothing at all. */
    x2tdma_note_corroborating_sync(ctx, -1);
    x2tdma_update_next_slot_lights(ctx, state);

    if (j == 5) {
        skipDibit(opts, state, 54);
        skipDibit(opts, state, 12);
        skipDibit(opts, state, 54);
    }
    return 1;
}

static void
x2tdma_update_call_crypto(dsd_opts* opts, dsd_state* state, const x2tdma_voice_ctx* ctx) {
    const uint8_t slot = (uint8_t)(state->currentslot == 1 ? 1 : 0);
    dsd_call_snapshot call;
    if (dsd_call_state_get(state, slot, &call) <= 0 || call.phase != DSD_CALL_PHASE_ACTIVE
        || !DSD_SYNC_IS_X2TDMA(call.protocol)) {
        return;
    }

    dsd_call_crypto_update crypto = {
        .classification = DSD_CALL_CRYPTO_CLEAR,
        .audio_permitted = 1U,
    };
    if (ctx->eeei != 0 || ctx->aiei != 0) {
        uint32_t algid = 0U;
        uint32_t kid = 0U;
        uint64_t mi = 0U;
        if (dsd_parse_binary_u32_n(state->algid, 8U, &algid) == 0
            && dsd_parse_binary_u32_n(state->keyid, 16U, &kid) == 0 && dsd_parse_binary_u64_n(ctx->mi, 64U, &mi) == 0) {
            crypto.classification = DSD_CALL_CRYPTO_ENCRYPTED;
            crypto.algid = (uint8_t)algid;
            crypto.kid = (uint16_t)kid;
            crypto.mi = mi;
            // The call's own sync fields named its key ID, with no check of their own (issue #995).
            crypto.kid_evidence = (uint8_t)DSD_CALL_KID_EVIDENCE_UNCHECKED;
            crypto.evidence_alg = crypto.algid;
            crypto.evidence_kid = crypto.kid;
        } else {
            crypto.classification = DSD_CALL_CRYPTO_ENCRYPTED_PENDING;
        }
        crypto.audio_permitted = 0U;
    }
    (void)dsd_call_state_update_crypto(state, slot, DSD_SYNC_X2TDMA_VOICE_POS, &crypto);
    dsd_event_sync_slot(opts, state, slot);
}

static void
x2tdma_print_call_crypto(const dsd_opts* opts, const dsd_state* state, const x2tdma_voice_ctx* ctx) {
    if (ctx->mutecurrentslot != 0 || opts->p25enc != 1) {
        return;
    }

    uint32_t algidbits = 0;
    uint32_t kidbits = 0;
    int algidhex = (dsd_parse_binary_u32_n(state->algid, 8, &algidbits) == 0) ? (int)algidbits : 0;
    int kidhex = (dsd_parse_binary_u32_n(state->keyid, 16, &kidbits) == 0) ? (int)kidbits : 0;
    DSD_FPRINTF(stderr, "mi: %s algid: $%x kid: $%x\n", ctx->mi, algidhex, kidhex);
}

void
processX2TDMAvoice(dsd_opts* opts, dsd_state* state) {
    // extracts AMBE frames from X2TDMA frame
    int j;
    int readback_pos = 0;
    x2tdma_voice_ctx ctx;

    DSD_MEMSET(&ctx, 0, sizeof(ctx));
    ctx.lcformat[8] = 0;
    ctx.mfid[8] = 0;
    ctx.lcinfo[56] = 0;
    ctx.mutecurrentslot = 0;
    ctx.eeei = 0;
    ctx.aiei = 0;
    ctx.msMode = 0;
    dsd_x2tdma_init_mi_placeholder(ctx.mi);
    ctx.carrier_seq = state->carrier_seq;
    /* The superframe's sync word was the last thing read: a superframe that ended exactly one sync word before it, on
       this carrier, is the one this follows with no hunt gap. */
    ctx.follows_superframe =
        state->x2tdma_superframe_valid != 0U && state->x2tdma_superframe_carrier_seq == ctx.carrier_seq
        && (uint32_t)(state->symbolcnt - state->x2tdma_superframe_end_symbol) == (uint32_t)X2TDMA_SUPERFRAME_CHAIN_GAP;
    ctx.transmission_corroborated =
        state->x2tdma_corroborated != 0U && state->x2tdma_corroborated_carrier_seq == ctx.carrier_seq;

    /* Read before any symbol is: how much of the 144 read back is not the stream's. The first slot reads them by
       position (dsd_x2tdma_readback_dibit()): the 120 before the sync word as the accept re-read them, the sync word
       from dibit_buf. */
    ctx.readback_invalid = dsd_x2tdma_readback_invalid(state, DSD_X2TDMA_VOICE_READBACK);
    for (j = 0; j < 6; j++) {
        if (!x2tdma_process_slot_iteration(opts, state, &ctx, j, &readback_pos)) {
            break;
        }
    }

    /* The encryption is assembled from the whole superframe's signalling: none of it is published once the carrier
       boundary moved the carrier count during the superframe (issue #575). */
    const int carrier_kept = !x2tdma_carrier_left(&ctx, state);
    if (carrier_kept) {
        x2tdma_update_call_crypto(opts, state, &ctx);
        /* A whole superframe on one carrier whose later sync words agree, or that follows another whole one with no
           hunt gap (direct mode, whose other timeslot carries no sync word): the carrier is X2-TDMA, two-slot TDMA. */
        if (x2tdma_superframe_proves_itself(&ctx)) {
            state->tdma_carrier = 1U;
            state->x2tdma_corroborated = 1U;
            state->x2tdma_corroborated_carrier_seq = ctx.carrier_seq;
        }
        state->x2tdma_superframe_valid = 1U;
        state->x2tdma_superframe_carrier_seq = ctx.carrier_seq;
        state->x2tdma_superframe_end_symbol = state->symbolcnt;
        state->x2tdma_superframe_pre_call_crypto = ctx.pre_call_crypto;
    } else {
        state->x2tdma_superframe_valid = 0U;
    }

    if (opts->errorbars == 1) {
        DSD_FPRINTF(stderr, "\n");
    }
    if (carrier_kept) {
        x2tdma_print_call_crypto(opts, state, &ctx);
    }
}
