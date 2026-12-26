// SPDX-License-Identifier: ISC
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*-------------------------------------------------------------------------------
 * dmr_ms.c
 * DMR MS/Simplex/Direct Mode Voice Handling and Data Gathering Routines
 *
 * LWVMOBILE
 * 2022-12 DSD-FME Florida Man Edition
 *-----------------------------------------------------------------------------*/

#include <dsd-neo/core/ambe_soft.h>
#include <dsd-neo/core/audio.h>
#include <dsd-neo/core/dibit.h>
#include <dsd-neo/core/dsd_time.h>
#include <dsd-neo/core/events.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/sync_patterns.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/core/time_format.h>
#include <dsd-neo/core/vocoder.h>
#include <dsd-neo/crypto/dmr_keystream.h>
#include <dsd-neo/dsp/symbol_anchor.h>
#include <dsd-neo/fec/block_codes.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/protocol/dmr/dmr.h>
#include <dsd-neo/protocol/dmr/dmr_trunk_sm.h>
#include <dsd-neo/runtime/colors.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/telemetry.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "dmr_cach.h"
#include "dmr_confidence.h"
#include "dmr_mono_slot.h"
#include "dmr_reception.h"
#include "dmr_vcrypt.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"

typedef struct dmr_ms_voice_frames {
    char ambe_fr[4][24];
    char ambe_fr2[4][24];
    char ambe_fr3[4][24];
    /* The confidence of each bit of ambe_fr, ambe_fr2 and ambe_fr3, in the same cells (<dsd-neo/core/ambe_soft.h>):
       the keystreams change the hard bits alone, and the two are joined at the vocoder. */
    uint8_t conf[3][4][24];
    char ambe_fr4[4][24];
    uint8_t m1[4][24];
    uint8_t m2[4][24];
    uint8_t m3[4][24];
} dmr_ms_voice_frames;

static void
dmr_ms_reset_ks_counter(dsd_state* state) {
    state->static_ks_counter[0] = 0;
    state->vertex_ks_counter[0] = 0;
    state->vertex_ks_active_idx[0] = -1;
    state->vertex_ks_warned[0] = 0;
}

static int
dmr_ms_apply_inversion(const dsd_opts* opts, int dibit, int mask_after_xor) {
    if (opts->inverted_dmr == 1) {
        dibit ^= 2;
        if (mask_after_xor != 0) {
            dibit &= 3;
        }
    }
    return dibit;
}

/* Whether the dibits the reader gets are already corrected for polarity: on live input digitize() inverts those of
   the sync types it reads at inverted polarity (a BS sync received inverted, which this reader takes with trunking off
   and mono on or stereo off), and returns the others (MS and direct mode) as received. A symbol-capture replay hands
   the reader the recorded dibit instead (get_dibit_and_analog_signal()), and a capture's dibits may be at either
   polarity: a soft-format record made live holds the corrected one, one re-recorded from a legacy replay the received
   one (state->symbolc), and nothing in the capture says which. So every replay keeps the reader's historical
   inversion: a capture of an inverted BS call this reader made live replays as it did before. */
static int
dmr_ms_digitizer_inverts(const dsd_opts* opts, const dsd_state* state) {
    return DSD_SYNC_IS_INVERTED(state->synctype) && opts->audio_in_type != AUDIO_IN_SYMBOL_BIN;
}

/* A dibit read live, at the polarity decoded: inverted here only where the digitizer did not invert it already; a
   second inversion put an inverted BS call's live dibits back at the received polarity. With @p soft, the dibit is
   read with its soft metric (getDibitSoft()); an inversion changes the high bit's value, not its confidence. */
static int
dmr_ms_read_dibit(dsd_opts* opts, dsd_state* state, int mask_after_xor, dsd_dibit_soft_t* soft) {
    int dibit = soft != NULL ? getDibitSoft(opts, state, soft) : get_dibit_and_analog_signal(opts, state, NULL);
    if (dmr_ms_digitizer_inverts(opts, state)) {
        return dibit;
    }
    return dmr_ms_apply_inversion(opts, dibit, mask_after_xor);
}

static void
dmr_ms_init_voice_frames(dmr_ms_voice_frames* frames) {
    DSD_MEMSET(frames->ambe_fr, 0, sizeof(frames->ambe_fr));
    DSD_MEMSET(frames->ambe_fr2, 0, sizeof(frames->ambe_fr2));
    DSD_MEMSET(frames->ambe_fr3, 0, sizeof(frames->ambe_fr3));
    DSD_MEMSET(frames->conf, 0, sizeof(frames->conf));
}

/* What a superframe's bursts are read under: the carrier (dsd_state::carrier_seq) and the stream's timeline
   (dsd_state::symbol_clock_epoch). */
typedef struct {
    uint32_t carrier_seq;
    uint32_t epoch;
} dmr_ms_reception;

static dmr_ms_reception
dmr_ms_reception_now(const dsd_state* state) {
    const dmr_ms_reception now = {state->carrier_seq, state->symbol_clock_epoch};
    return now;
}

/* Whether the bursts read since @p at are not one reception's: the carrier boundary moved the carrier count, an input
   interruption cut them (dsd_state_frame_read_lost()), or the stream's timeline broke. */
static int
dmr_ms_reception_lost(const dsd_state* state, const dmr_ms_reception* at) {
    return dsd_state_frame_read_lost(state, at->carrier_seq) || state->symbol_clock_epoch != at->epoch;
}

/* Whether the stream's timeline broke since @p at (an RTL landing's flush, a rigctl peer's move, a replay starting over)
   where the engine does not settle the reception itself (dmr_reception_is_the_engines()). */
static int
dmr_ms_timeline_broke(const dsd_state* state, const dmr_ms_reception* at) {
    return state->symbol_clock_epoch != at->epoch && !dmr_reception_is_the_engines(state, at->carrier_seq);
}

/* The live reads of a burst's parts stop where the timeline breaks: what follows is the next stream's, whose sync the hunt must
   find, and the burst is dropped. */
static void
dmr_ms_read_cach(dsd_opts* opts, dsd_state* state, const dmr_ms_reception* at, char cachdata[25]) {
    for (int i = 0; i < 12 && !dmr_ms_timeline_broke(state, at); i++) {
        int dibit = dmr_ms_read_dibit(opts, state, 1, NULL);
        cachdata[i] = (char)dibit;
        state->dmr_stereo_payload[i] = dibit;
    }
}

/* The burst's CACH TACT, deinterleaved from its CACH dibits @p cach, for the slot this single-slot decoder follows
   (issue #637). */
static void
dmr_ms_note_rx_slot(dsd_state* state, const char cach[25]) {
    uint8_t bits[DMR_CACH_INTERLEAVE_BITS];
    for (int i = 0; i < 12; i++) {
        const int dibit = (unsigned char)cach[i];
        bits[dmr_cach_interleave[(size_t)i * 2]] = (uint8_t)(1 & (dibit >> 1));
        bits[dmr_cach_interleave[((size_t)i * 2) + 1]] = (uint8_t)(1 & dibit);
    }
    uint8_t tact[7];
    for (int i = 0; i < 7; i++) {
        tact[i] = bits[i];
    }
    const int ok = Hamming_7_4_decode(tact) ? 1 : 0;
    dmr_mono_slot_note(state, ok, tact[1]);
}

static void
dmr_ms_fill_ambe_from_stream(dsd_opts* opts, dsd_state* state, const dmr_ms_reception* at, char ambe_fr[4][24],
                             uint8_t conf[4][24], int payload_offset, int dibit_count, int interleave_offset) {
    for (int i = 0; i < dibit_count && !dmr_ms_timeline_broke(state, at); i++) {
        dsd_dibit_soft_t soft;
        uint8_t bit_conf[2];
        int dibit = dmr_ms_read_dibit(opts, state, 1, &soft);
        dsd_dibit_bit_confidences(&soft, bit_conf);
        state->dmr_stereo_payload[payload_offset + i] = dibit;
        dsd_ambe_2450_put_dibit(ambe_fr, conf, interleave_offset + i, dibit, bit_conf[0], bit_conf[1]);
    }
}

/* Dibits @p payload_offset.. of the read-back (dmr_ms_prepare_bootstrap_payload()), with the confidences
   @p readback_conf holds for them, each written back at the polarity decoded. */
static void
dmr_ms_fill_ambe_from_payload(const dsd_opts* opts, dsd_state* state, char ambe_fr[4][24], uint8_t conf[4][24],
                              uint8_t readback_conf[90][2], int payload_offset, int dibit_count,
                              int interleave_offset) {
    for (int i = 0; i < dibit_count; i++) {
        int dibit = dmr_ms_apply_inversion(opts, state->dmr_stereo_payload[payload_offset + i], 1);
        state->dmr_stereo_payload[payload_offset + i] = dibit;
        const uint8_t* bit_conf = readback_conf[payload_offset + i];
        dsd_ambe_2450_put_dibit(ambe_fr, conf, interleave_offset + i, dibit, bit_conf[0], bit_conf[1]);
    }
}

static void
dmr_ms_collect_sync_bits(dsd_opts* opts, dsd_state* state, const dmr_ms_reception* at, uint8_t syncdata[48], uint8_t vc,
                         uint8_t internalslot) {
    for (int i = 0; i < 24 && !dmr_ms_timeline_broke(state, at); i++) {
        int dibit = dmr_ms_read_dibit(opts, state, 0, NULL);
        state->dmr_stereo_payload[i + 66] = dibit;
        syncdata[((size_t)2 * i)] = (1 & (dibit >> 1)); // bit 1
        syncdata[((size_t)2 * i) + 1] = (1 & dibit);    // bit 0
        if (vc > 1) {
            state->dmr_embedded_signalling[internalslot][vc - 1][((size_t)i * 2)] = (1 & (dibit >> 1)); // bit 1
            state->dmr_embedded_signalling[internalslot][vc - 1][((size_t)i * 2) + 1] = (1 & dibit);    // bit 0
        }
    }
}

/* As in dmr_bs.c: an MS voice sync is the complement of an MS data sync, so a data burst at the other polarity reads
   as voice sync. A voice superframe never repeats its sync in the bursts after A: two in a row mean the polarity is the
   other one, which the decoder takes for the session before the hunt starts again (issue #729). */
static int
dmr_ms_sync_is_voice(const uint8_t syncdata[48]) {
    char sync[25];
    for (int i = 0; i < 24; i++) {
        sync[i] = (syncdata[(size_t)2 * i] != 0U) ? '3' : '1';
    }
    sync[24] = 0;
    return strcmp(sync, DMR_MS_VOICE_SYNC) == 0;
}

/* The burst's EMB (ETSI TS 102 361-1 clause 9.1.2) through the colour-code gate, as a BS voice burst's is
   (dmr_confidence.c): its power and pre-emption indicator in @p power (9 when the EMB did not decode). The EMB has no
   checksum, only QR(16,7,6) (Table B.1), whose decoder corrects two bit errors: about one random 16-bit word in four
   decodes, to any colour code. So one decode is not the carrier's colour code: only the gate's lock publishes it
   (dmr_color_code, the received access code), and a locked gate rejects another code unless it repeats. Taken from
   every decode, the noise after a carrier drop named the call's last bursts with a random colour code, which split the
   call and published their audio as a recording of no one (issue #834). REJECT for an EMB that did not decode. */
static dmr_confidence_result
dmr_ms_decode_embedded_color_code(const dsd_opts* opts, dsd_state* state, const uint8_t syncdata[48],
                                  uint8_t emb_pdu[16], uint8_t* power) {
    *power = 9;
    for (int i = 0; i < 8; i++) {
        emb_pdu[i] = syncdata[i];
        emb_pdu[i + 8] = syncdata[i + 40];
    }
    if (!QR_16_7_6_decode(emb_pdu)) {
        return DMR_CONFIDENCE_REJECT;
    }
    const uint8_t cc = (uint8_t)((emb_pdu[0] << 3) + (emb_pdu[1] << 2) + (emb_pdu[2] << 1) + emb_pdu[3]);
    state->color_code = cc;
    const dmr_confidence_result result = dmr_confidence_note_voice_burst(opts, state, 0U, cc);
    /* An EMB the colour-code check rejects is a miss, likelier a QR(16,7,6) miscorrection than the call's: its power
       bit gives burst F's SB/RC nothing (9), as BS treats it. */
    *power = result == DMR_CONFIDENCE_REJECT ? 9U : emb_pdu[4];
    return result;
}

static void
dmr_ms_dump_dsp_output(const dsd_opts* opts, const dsd_state* state) {
    if (opts->use_dsp_output != 1) {
        return;
    }

    FILE* pFile = dsd_fopen_private(opts->dsp_out_file, "a");
    if (pFile == NULL) {
        return;
    }

    DSD_FPRINTF(pFile, "\n%d 10 ", state->currentslot + 1); // 0x10 for "voice burst", forced to slot 1
    for (int i = 6; i < 72; i++)                            // 33 bytes, no CACH
    {
        int dsp_byte =
            (state->dmr_stereo_payload[((size_t)i * 2)] << 2) | state->dmr_stereo_payload[((size_t)i * 2) + 1];
        DSD_FPRINTF(pFile, "%X", dsp_byte);
    }
    fclose(pFile);
}

static void
dmr_ms_copy_frames_for_late_entry(dmr_ms_voice_frames* frames) {
    DSD_MEMCPY(frames->ambe_fr4, frames->ambe_fr2, sizeof(frames->ambe_fr2));
    DSD_MEMCPY(frames->m1, frames->ambe_fr, sizeof(frames->m1));
    DSD_MEMCPY(frames->m2, frames->ambe_fr2, sizeof(frames->m2));
    DSD_MEMCPY(frames->m3, frames->ambe_fr3, sizeof(frames->m3));
}

static void
dmr_ms_apply_keystream(dsd_state* state, dmr_ms_voice_frames* frames) {
    if (state->tyt_bp == 1) {
        tyt16_ambe2_codeword_keystream(state, frames->ambe_fr, 0);
        tyt16_ambe2_codeword_keystream(state, frames->ambe_fr2, 1);
        tyt16_ambe2_codeword_keystream(state, frames->ambe_fr3, 0);
    }
    if (state->csi_ee == 1) {
        csi72_ambe2_codeword_keystream(state, frames->ambe_fr);
        csi72_ambe2_codeword_keystream(state, frames->ambe_fr2);
        csi72_ambe2_codeword_keystream(state, frames->ambe_fr3);
    }
}

/* A burst's frames before they decode: copied for the late-entry MI as received, then keystreamed. The callers run
   this on their own frames, before the decode helpers, so that the NULL tests of the safe copies only ever see the
   address of a local. */
static void
dmr_ms_prepare_frames(dsd_state* state, dmr_ms_voice_frames* frames) {
    dmr_ms_copy_frames_for_late_entry(frames);
    dmr_ms_apply_keystream(state, frames);
}

/* A frame to the vocoder: its bits, after any keystream changed them, each at the confidence it was received with. */
static void
dmr_ms_process_single_mbe(dsd_opts* opts, dsd_state* state, char ambe_fr[4][24], uint8_t conf[4][24],
                          size_t frame_idx) {
    dsd_vocoder_soft_bit soft[4][24];
    dsd_ambe_2450_join_soft(ambe_fr, conf, soft);
    processMbeFrameSoft(opts, state, DSD_VOICE_PROTOCOL_DMR, NULL, soft, NULL);
    dsd_dmr_mix_store_frame(state, 0, (int)frame_idx);
}

/* Each frame decodes at its position in the superframe (burst @p vc), where its keystream lies (issue #729). */
static void
dmr_ms_process_audio_frames(dsd_opts* opts, dsd_state* state, dmr_ms_voice_frames* frames, uint8_t vc) {
    dmr_vcrypt_set_frame(state, 0U, vc, 0);
    dmr_ms_process_single_mbe(opts, state, frames->ambe_fr, frames->conf[0], 0);
    dmr_vcrypt_set_frame(state, 0U, vc, 1);
    dmr_ms_process_single_mbe(opts, state, frames->ambe_fr2, frames->conf[1], 1);
    dmr_vcrypt_set_frame(state, 0U, vc, 2);
    dmr_ms_process_single_mbe(opts, state, frames->ambe_fr3, frames->conf[2], 2);
    dmr_vcrypt_clear_frame(state, 0U);
}

/* The read-back dibits up to the end of each of burst A's frames' part in it: the CACH's 12, then the first frame's 36,
   then the second's first 18. A frame with a dibit among the invalid oldest of the 90 read back is not the stream's. */
static const unsigned int k_dmr_ms_read_back_frame_end[3] = {12U, 48U, 90U};

/* The first of burst A's three frames the read-back held (0-2), or 3 for none. */
static unsigned int
dmr_ms_first_read_back_frame(unsigned int invalid) {
    for (unsigned int i = 0; i < 3U; i++) {
        if (invalid <= k_dmr_ms_read_back_frame_end[i]) {
            return i;
        }
    }
    return 3U;
}

/* The bootstrap burst's frames when its read-back is not all the stream's (dsd_state_sync_readback_invalid(): a cold
   start or an acquisition reset left no soft history to re-read what noCarrier() cleared): a frame with a dibit of the
   @p invalid oldest of the 90 read back (the CACH's 12, then the first frame's 36, then the second's first 18) is not
   decoded and plays silence; the rest decode at their positions as dmr_ms_process_audio_frames() decodes them. */
static void
dmr_ms_process_audio_frames_after(dsd_opts* opts, dsd_state* state, dmr_ms_voice_frames* frames, unsigned int invalid) {
    char (*const frame[3])[24] = {frames->ambe_fr, frames->ambe_fr2, frames->ambe_fr3};
    for (uint8_t i = 0; i < 3U; i++) {
        if (invalid > k_dmr_ms_read_back_frame_end[i]) {
            DSD_MEMSET(state->s_l4[i], 0, sizeof(state->s_l4[i]));
            DSD_MEMSET(state->s_l4u[i], 0, sizeof(state->s_l4u[i]));
            state->s4_fresh[0][i] = 0U;
            continue;
        }
        dmr_vcrypt_set_frame(state, 0U, 1U, i);
        dmr_ms_process_single_mbe(opts, state, frame[i], frames->conf[i], i);
    }
    dmr_vcrypt_clear_frame(state, 0U);
}

static void
dmr_ms_play_voice(dsd_opts* opts, dsd_state* state) {
    if (opts->pulse_digi_out_channels != 1 && opts->pulse_digi_out_channels != 2) {
        return;
    }
    playSynthesizedVoiceSS3(opts, state);
}

/* Burst F's embedded LC, then its SB/RC. Under -Z the embedded LC's "DMR PDU Payload" print leaves its line open and
   every SB/RC print ends its own (a burst F whose EMB gave no power prints none), so the line is ended between the
   two; without -Z this ends the burst's line after both, as before. */
static void
dmr_ms_handle_vc6_ops(dsd_opts* opts, dsd_state* state, uint8_t power, uint8_t dummy_bits[196]) {
    if (state->payload_algid == 0x02) {
        hytera_enhanced_alg_refresh(state);
    }
    dmr_data_burst_handler(opts, state, dummy_bits, 0xEB, NULL);
    if (opts->payload == 1) {
        DSD_FPRINTF(stderr, "\n");
    }
    dmr_sbrc(opts, state, power);
    if (opts->payload != 1) {
        DSD_FPRINTF(stderr, "\n");
    }
    dmr_alg_refresh(opts, state);
}

/* The start of an MS/DM sync line: the time, the polarity, the colour code ("XX" until one is known), then the slot when
   the sync word was one of direct mode's, which name it (dsd_state::dmr_dm_sync_slot). */
static void
dmr_ms_print_sync_head(const dsd_opts* opts, const dsd_state* state, const char* timestr) {
    DSD_FPRINTF(stderr, "%s Sync: %sDMR MS/DM MODE/MONO ", timestr, opts->inverted_dmr == 0 ? "+" : "-");
    if (state->dmr_color_code != 16) {
        DSD_FPRINTF(stderr, "| Color Code=%02d ", state->dmr_color_code);
    } else {
        DSD_FPRINTF(stderr, "| Color Code=XX ");
    }
    if (state->dmr_dm_sync_slot == 1U || state->dmr_dm_sync_slot == 2U) {
        DSD_FPRINTF(stderr, "| DM TS%u ", (unsigned)state->dmr_dm_sync_slot);
    }
}

/* Under -Z, a burst B to F the voice gate holds (dmr_ms_gate_burst(): DMR_MS_BURST_HOLD): its line, marked "(held)",
   and its three AMBE frames as received. Nothing of it is decoded, decrypted or played, and no decoder state changes;
   the burst is handled the same with -Z off (discussion #958). */
static void
dmr_ms_log_held_burst(const dsd_opts* opts, const dsd_state* state, dmr_ms_voice_frames* frames, uint8_t vc) {
    if (opts->payload != 1) {
        return;
    }
    char timestr[9];
    (void)dsd_format_local_datetime(dsd_decode_time(), DSD_LOCAL_DATETIME_TIME_COLON, timestr, sizeof timestr);
    dmr_ms_print_sync_head(opts, state, timestr);
    DSD_FPRINTF(stderr, "| VC%d (held)\n", vc);
    dsd_mbe_log_held_ambe_frame(opts, frames->ambe_fr);
    dsd_mbe_log_held_ambe_frame(opts, frames->ambe_fr2);
    dsd_mbe_log_held_ambe_frame(opts, frames->ambe_fr3);
}

/* What the voice cycle does with a burst read whole, by the voice gate (dmr_confidence.c) and its EMB's verdict @p emb
   (dmr_ms_decode_embedded_color_code()). */
typedef enum {
    DMR_MS_BURST_DECODE = 0, /* the gate is open: the burst is the call's */
    DMR_MS_BURST_HOLD,       /* the gate is closed and the EMB may still open it: nothing of the burst decodes */
    DMR_MS_BURST_END,        /* the gate is closed and the EMB gave it nothing: the cycle ends */
} dmr_ms_burst_verdict;

/* MS voice is held until the voice gate opens, as BS voice is: its colour code locked and then repeated (two EMBs that
   agree, or one after a data burst with the same code), so a sync that noise passed plays, records and publishes
   nothing (AGENTS.md "CRC/FEC provenance"; issue #834). Before it opens, a burst without a usable EMB ends the cycle,
   as a BS burst's does on a closed gate, and the hunt looks for the next sync. Once it is open, an EMB that does not
   decode or names another colour code is an EMB miss, as on BS (issue #729): one is far likelier a noisy burst or a
   miscorrection than another system, and its burst still decodes; a second in a row ends the cycle and closes the
   gate, so the noise after a carrier drop plays at most one burst into the call, and a sync noise passes after it
   finds the gate closed (TS 102 361-1 Annex G.1.1: an MS leaves My_System once the colour code can no longer be
   decoded). Only an EMB the gate accepted ends a miss streak; burst A, the superframe's sync, starts a new one. */
static dmr_ms_burst_verdict
dmr_ms_gate_burst(dsd_state* state, dmr_confidence_result emb) {
    uint8_t* miss = &state->dmr_emb_err[0];
    if (emb != DMR_CONFIDENCE_REJECT) {
        *miss = 0U;
    } else if (*miss < 0xFFU) {
        (*miss)++;
    }
    if (dmr_confidence_voice_slot_open(state, 0U) && *miss < 2U) {
        return DMR_MS_BURST_DECODE;
    }
    if (emb == DMR_CONFIDENCE_REJECT) {
        dmr_confidence_reset_slot(state, 0U);
        return DMR_MS_BURST_END;
    }
    return DMR_MS_BURST_HOLD;
}

/* A burst B to F of the call (the voice gate open): its frames (dmr_ms_prepare_frames() run), and at F the embedded
   LC and the reverse channel. */
static void
dmr_ms_decode_voice_burst(dsd_opts* opts, dsd_state* state, dmr_ms_voice_frames* frames, uint8_t vc, uint8_t power,
                          uint8_t dummy_bits[196]) {
    dmr_ms_process_audio_frames(opts, state, frames, vc);
    dmr_ms_play_voice(opts, state);

    if (vc == 6) {
        dmr_ms_handle_vc6_ops(opts, state, power, dummy_bits);
    }
    dmr_late_entry_mi_fragment(opts, state, vc, frames->m1, frames->m2, frames->m3);
}

/* The other slot's 144 symbols, up to a break in the timeline: past one they are the next stream's, whose burst A the hunt
   must find. */
static void
dmr_ms_skip_other_slot(dsd_opts* opts, dsd_state* state, const dmr_ms_reception* at) {
    for (int i = 0; i < 144 && !dmr_ms_timeline_broke(state, at); i++) {
        skipDibit(opts, state, 1);
    }
}

static int
dmr_ms_advance_voice_cycle(dsd_opts* opts, dsd_state* state, const dmr_ms_reception* at, uint8_t* vc) {
    dsd_mark_vc_sync(state);
    (*vc)++;
    if (*vc > 6) {
        return 0;
    }

    dmr_ms_skip_other_slot(opts, state, at); // skip to next TDMA channel
    if (dsd_telemetry_is_active()) {
        dsd_telemetry_publish_both_and_redraw(opts, state);
    }

    dsd_event_sync_slot(opts, state, 0);
    dmr_sm_tick_ctx(dmr_sm_get_ctx(), opts, state); // handle hangtime/release logic
    return 1;
}

/* The other slot's time, then the next burst's CACH and first half, up to the sync the hunt reads next: the recording
   for it is armed a dibit ahead of it (dmr_ms_note_hunt_sync_anchor()). Past a break in the stream's timeline since @p at
   nothing is where this expects it, and the rest is left to the hunt. */
static void
dmr_ms_prime_next_payload(dsd_opts* opts, dsd_state* state, const dmr_ms_reception* at) {
    dmr_ms_skip_other_slot(opts, state, at); // should we have two of these?
    for (int i = 0; i < 66 && !dmr_ms_timeline_broke(state, at); i++) {
        if (i == 65) {
            /* Every exit from dmrMS() but a broken timeline's lands here, a polarity flip or a cut burst's break too. Arming is harmless on
               all of them: the recording is named only by a burst the hunt accepts next as MS, and one that sees no
               such sync lapses after 64 symbols, taking any hold with it. */
            dsd_symbol_arm_hunt_sync_anchor(state);
        }
        state->dmr_stereo_payload[i] = dmr_ms_read_dibit(opts, state, 1, NULL);
    }
}

/* The sync the hunt just accepted places the symbol grid for the burst it opens and those behind it. The hunt
   re-acquires every voice superframe on its burst A (and every data burst), and its crossing loop left the grid a
   sample or two late on that sync, which bursts B to F, read on without a sync of their own, then kept: an inner
   symbol read as outer now and then on a clean signal (issue #834). The 24 dibits below dmr_payload_p are the sync,
   by sign at the polarity received, which is all the anchor reads of them. A recording armed ahead of the sync (the
   burst before it, dmr_ms_prime_next_payload() or dmr_ms_data_read_to_next_sync()) measures it; without one this
   names nothing. */
static void
dmr_ms_note_hunt_sync_anchor(const dsd_state* state) {
    if (state->dmr_payload_buf == NULL || state->dmr_payload_p == NULL
        || state->dmr_payload_p - state->dmr_payload_buf < 24) {
        return;
    }
    char sync[24];
    const int* dibit_p = state->dmr_payload_p - 24;
    for (int i = 0; i < 24; i++) {
        sync[i] = (char)((dibit_p[i] | 1) + '0');
    }
    dsd_symbol_note_sync_anchor(state, sync, 24);
}

static void
dmr_ms_clear_mode_flags(dsd_state* state) {
    state->dmr_stereo = 0;
    state->dmr_ms_mode = 0;
    state->directmode = 0;
}

/* The burst's first 90 dibits, read back from dmr_payload_p, and the confidences of their bits in @p readback_conf
   from the soft history beside them, before any live dibit moves either pointer: full weight (a hard decision's)
   without a soft history that reaches that far back. The two buffers are written together, a dibit and its metric, so
   the entries the same distance back are the same symbols'. */
static void
dmr_ms_prepare_bootstrap_payload(dsd_state* state, uint8_t readback_conf[90][2]) {
    const int* dibit_p = state->dmr_payload_p - 90;
    const dsd_dibit_soft_t* soft_p = NULL;
    if (state->dmr_soft_buf != NULL && state->dmr_soft_p != NULL && state->dmr_soft_p - state->dmr_soft_buf >= 90) {
        soft_p = state->dmr_soft_p - 90;
    }
    for (int i = 0; i < 90; i++) {
        state->dmr_stereo_payload[i] = *dibit_p;
        dibit_p++;
        dsd_dibit_bit_confidences(soft_p != NULL ? &soft_p[i] : NULL, readback_conf[i]);
    }
}

static void
dmr_ms_collect_bootstrap_cach(const dsd_opts* opts, const dsd_state* state, char cachdata[25]) {
    for (int i = 0; i < 12; i++) {
        int dibit = dmr_ms_apply_inversion(opts, state->dmr_stereo_payload[i], 1);
        cachdata[i] = (char)dibit;
    }
}

/* Burst A's three frames: the read-back's, then the live dibits'. Afterwards the payload holds positions 12-143 at the
   polarity decoded, the read-back sync (66-89) too, so that the DSP output file and the debug burst line print one
   consistent burst; the CACH (0-11) stays at the polarity it was read back at (dmr_ms_collect_bootstrap_cach() reads
   it), and neither prints it. */
static void
dmr_ms_decode_bootstrap_voice(dsd_opts* opts, dsd_state* state, const dmr_ms_reception* at, dmr_ms_voice_frames* frames,
                              uint8_t readback_conf[90][2]) {
    dmr_ms_fill_ambe_from_payload(opts, state, frames->ambe_fr, frames->conf[0], readback_conf, 12, 36, 0);
    dmr_ms_fill_ambe_from_payload(opts, state, frames->ambe_fr2, frames->conf[1], readback_conf, 48, 18, 0);
    for (int i = 66; i < 90; i++) {
        state->dmr_stereo_payload[i] = dmr_ms_apply_inversion(opts, state->dmr_stereo_payload[i], 1);
    }
    dmr_ms_fill_ambe_from_stream(opts, state, at, frames->ambe_fr2, frames->conf[1], 90, 18, 18);
    dmr_ms_fill_ambe_from_stream(opts, state, at, frames->ambe_fr3, frames->conf[2], 108, 36, 0);
}

static void
dmr_ms_dump_bootstrap_debug_burst(const dsd_opts* opts, const dsd_state* state) {
    if (opts == NULL || state == NULL || opts->dmr_debug_burst == 0) {
        return;
    }

    char line[192];
    if (dmr_debug_format_burst_payload(line, sizeof(line), state->dmr_stereo_payload, (uint8_t)state->currentslot, 0x10)
        == 0U) {
        return;
    }
    DSD_FPRINTF(stderr, "%s\n", line);
}

/* The mark burst A's line carries under -Z on a gate that holds it, naming the frames that follow it when the
   read-back held only some (@p first_frame, dmr_ms_first_read_back_frame()). */
static const char*
dmr_ms_held_bootstrap_mark(unsigned int first_frame) {
    if (first_frame == 0U) {
        return "(held) ";
    }
    return first_frame == 1U ? "(held, frames 2-3) " : "(held, frame 3) ";
}

/* Burst A's line, with @p mark ("" unless -Z logs the burst held) after its "VC*". */
static void
dmr_ms_print_bootstrap_sync(const dsd_opts* opts, const dsd_state* state, const char* timestr, const char* mark) {
    dmr_ms_print_sync_head(opts, state, timestr);
    DSD_FPRINTF(stderr, "| VC* %s\n", mark);
}

/* Under -Z, burst A's frames on a gate that holds it, from the first the read-back held. */
static void
dmr_ms_log_held_bootstrap_frames(const dsd_opts* opts, dmr_ms_voice_frames* frames, unsigned int first_frame) {
    char (*const frame[3])[24] = {frames->ambe_fr, frames->ambe_fr2, frames->ambe_fr3};
    for (unsigned int i = first_frame; i < 3U; i++) {
        dsd_mbe_log_held_ambe_frame(opts, frame[i]);
    }
}

/* Burst A's frames (dmr_ms_prepare_frames() run), read back with @p invalid dibits not the stream's
   (dmr_ms_process_audio_frames_after()). */
static void
dmr_ms_decode_bootstrap_frames(dsd_opts* opts, dsd_state* state, dmr_ms_voice_frames* frames, unsigned int invalid) {
    if (invalid == 0U) {
        dmr_ms_process_audio_frames(opts, state, frames, 1U);
    } else {
        dmr_ms_process_audio_frames_after(opts, state, frames, invalid);
    }
    dmr_ms_play_voice(opts, state);

    /* The late-entry fragments are the three frames': none when one was not read back. */
    if (invalid <= 12U) {
        dmr_late_entry_mi_fragment(opts, state, 1, frames->m1, frames->m2, frames->m3);
    }
}

/* After a break in the stream's timeline what comes next is another reception's (issue #1176): 1 once the data blocks and CACH
   fragments gathered, the colour-code gate and the lane's voice hint (17: none yet, initState()) are cleared and the lane's
   slot is to be proven again (checking, not none, which reads as slot 1's). The published
   colour code stays until the gate locks again: the RAS evidence is told by it that the next code is another
   (dmr_ras_note_color_code()), and a header of another code waits for that lock (dmr_data.c). */
static int
dmr_ms_leave_broken_timeline(dsd_opts* opts, dsd_state* state, const dmr_ms_reception* at) {
    if (!dmr_ms_timeline_broke(state, at)) {
        return 0;
    }
    dmr_sm_note_reception_end(opts, state, NULL); /* first: its final row keeps what the call sent */
    dmr_reset_blocks(opts, state);
    dmr_confidence_reset(state);
    state->dmr_mono_rx_slot = DSD_DMR_MONO_RX_PENDING;
    state->dmr_mono_rx_candidate = DSD_DMR_MONO_RX_NONE;
    state->dmrburstL = 17;
    return 1;
}

/* Burst B to F at @p vc up to its sync field, read into @p frames and @p syncdata: 0 when it is not one reception's. */
static int
dmr_ms_read_burst_to_sync(dsd_opts* opts, dsd_state* state, const dmr_ms_reception* at, dmr_ms_voice_frames* frames,
                          uint8_t syncdata[48], uint8_t vc) {
    char cachdata[25] = {0};
    dmr_ms_init_voice_frames(frames);
    dmr_ms_read_cach(opts, state, at, cachdata);
    /* A CACH an interruption cut or a boundary moved is erasures, never slot evidence, nor is one a break cut. */
    if (!dmr_ms_reception_lost(state, at)) {
        dmr_ms_note_rx_slot(state, cachdata);
    }

    dmr_ms_fill_ambe_from_stream(opts, state, at, frames->ambe_fr, frames->conf[0], 12, 36, 0);
    dmr_ms_fill_ambe_from_stream(opts, state, at, frames->ambe_fr2, frames->conf[1], 48, 18, 0);
    dmr_ms_collect_sync_bits(opts, state, at, syncdata, vc, 0U);
    return !dmr_ms_reception_lost(state, at);
}

/* Every end of a superframe's bursts: up to the next burst's sync, unless the stream broke, before it or on the way. */
static void
dmr_ms_end_voice_cycle(dsd_opts* opts, dsd_state* state, const dmr_ms_reception* at) {
    if (!dmr_ms_leave_broken_timeline(opts, state, at)) {
        dmr_ms_prime_next_payload(opts, state, at);
        (void)dmr_ms_leave_broken_timeline(opts, state, at);
    }
    dmr_ms_clear_mode_flags(state);
    dmr_ms_reset_ks_counter(state);
}

/* A superframe's bursts B to F, after a burst A read under @p at. */
static void
dmr_ms_voice_cycle(dsd_opts* opts, dsd_state* state, const dmr_ms_reception* at) {
    char timestr[9];
    (void)dsd_format_local_datetime(dsd_decode_time(), DSD_LOCAL_DATETIME_TIME_COLON, timestr, sizeof timestr);

    dmr_ms_voice_frames frames;
    uint8_t syncdata[48];
    uint8_t emb_pdu[16];
    uint8_t dummy_bits[196];
    uint8_t vc = 2;
    int voice_syncs_after_a = 0;

    DSD_MEMSET(syncdata, 0, sizeof(syncdata));
    DSD_MEMSET(emb_pdu, 0, sizeof(emb_pdu));
    DSD_MEMSET(dummy_bits, 0, sizeof(dummy_bits));

    state->currentslot = 0;

    /* The superframe's bursts belong to one carrier (issue #575): the sixth assembles the embedded LC from the four
       before it. When the carrier boundary moves the carrier count while the superframe is collected (a replay read
       adopting a recorded retune), or the stream's timeline breaks, inside a burst or in the other slot's burst skipped
       before one, the burst read across or after the move is dropped with the rest of the superframe, as on a sync loss;
       so is the burst an input interruption cut, and every burst after it, which read only erasures. */
    for (int j = 0; j < 6; j++) {
        if (dmr_ms_reception_lost(state, at)) {
            break;
        }
        state->dmrburstL = 16;
        dmr_sm_emit_voice_sync(opts, state, 0);

        if (!dmr_ms_read_burst_to_sync(opts, state, at, &frames, syncdata, vc)) {
            break;
        }
        voice_syncs_after_a = dmr_ms_sync_is_voice(syncdata) ? voice_syncs_after_a + 1 : 0;
        if (voice_syncs_after_a >= 2) {
            opts->inverted_dmr = opts->inverted_dmr ? 0 : 1;
            DSD_FPRINTF(
                stderr,
                "%s %s DMR MS: voice sync after burst A is data at the other polarity; decoding %s polarity%s\n",
                timestr, KYEL, opts->inverted_dmr ? "inverted" : "normal", KNRM);
            break;
        }
        dmr_ms_fill_ambe_from_stream(opts, state, at, frames.ambe_fr2, frames.conf[1], 90, 18, 18);
        dmr_ms_fill_ambe_from_stream(opts, state, at, frames.ambe_fr3, frames.conf[2], 108, 36, 0);
        /* The EMB decodes only once the burst is read whole: one an input interruption cut is erasures, and all-zero
           bits are a valid QR(16,7,6) codeword, so it would publish colour code 0; one the carrier boundary split is
           half another carrier's, and its colour code would be noted as the new carrier's. */
        if (dmr_ms_reception_lost(state, at)) {
            break;
        }
        uint8_t power = 9;
        const dmr_confidence_result emb = dmr_ms_decode_embedded_color_code(opts, state, syncdata, emb_pdu, &power);
        dmr_debug_dump_burst(opts, state, state->currentslot, 0x10);
        dmr_ms_dump_dsp_output(opts, state);

        state->dmr_ms_mode = 1;
        const dmr_ms_burst_verdict verdict = dmr_ms_gate_burst(state, emb);
        if (verdict == DMR_MS_BURST_END) {
            break;
        }
        if (verdict == DMR_MS_BURST_DECODE) {
            dmr_ms_prepare_frames(state, &frames);
            dmr_ms_decode_voice_burst(opts, state, &frames, vc, power, dummy_bits);
        } else if (opts->payload == 1) {
            dmr_ms_log_held_burst(opts, state, &frames, vc);
        }
        if (vc == 6) {
            dmr_vcrypt_superframe_end(state, 0U);
        }
        if (!dmr_ms_advance_voice_cycle(opts, state, at, &vc)) {
            break;
        }
    }

    dmr_ms_end_voice_cycle(opts, state, at);
}

void
dmrMS(dsd_opts* opts, dsd_state* state) {
    const dmr_ms_reception at = dmr_ms_reception_now(state);
    dmr_ms_voice_cycle(opts, state, &at);
}

//collect buffered 1st half and get 2nd half voice payload and then jump to full MS Voice decoding.
void
dmrMSBootstrap(dsd_opts* opts, dsd_state* state) {
    char timestr[9];
    (void)dsd_format_local_datetime(dsd_decode_time(), DSD_LOCAL_DATETIME_TIME_COLON, timestr, sizeof timestr);

    dmr_ms_voice_frames frames;
    char cachdata[25];
    uint8_t readback_conf[90][2];

    dmr_ms_note_hunt_sync_anchor(state);
    dmr_ms_reset_ks_counter(state);
    dmr_ms_init_voice_frames(&frames);

    state->dmrburstL = 16;
    state->currentslot = 0;
    /* A voice burst on the slot ends any MBC being assembled there (dsd_state::dmr_mbc_armed). */
    state->dmr_mbc_armed[0] = 0;
    dmr_sm_emit_voice_sync(opts, state, 0);
    /* Each superframe starts here, at its burst A sync: the lane's sender kind (issue #800, fail closed). */
    dmr_note_burst_lane(opts, state);

    /* Read before any symbol is: how much of the read-back is not the stream's. */
    const unsigned int invalid = dsd_state_sync_readback_invalid(state);
    dmr_ms_prepare_bootstrap_payload(state, readback_conf);
    /* The voice sync the hunt accepted is burst A: the superframe starts here, and the MI catches up over any the
       hunt spent between this one and the last (issue #729). */
    dmr_vcrypt_superframe_start(state, 0U);
    dmr_ms_collect_bootstrap_cach(opts, state, cachdata);
    /* The bootstrap runs again at every superframe, and its buffered CACH is not the one that names the burst's slot:
       the slot is proven from the voice cycle's own bursts (dmrMS()), and forgotten at a carrier boundary. */
    dmr_mono_slot_begin(state);
    const dmr_ms_reception at = dmr_ms_reception_now(state);
    dmr_ms_decode_bootstrap_voice(opts, state, &at, &frames, readback_conf);
    if (dmr_ms_reception_lost(state, &at)) {
        /* The burst's live half came after the carrier boundary (issue #575) or a break in the stream's timeline, or an
           input interruption cut it: it is dropped, as on a sync loss, and the voice cycle does not start on it. */
        (void)dmr_ms_leave_broken_timeline(opts, state, &at);
        dmr_ms_clear_mode_flags(state);
        return;
    }
    if (invalid == 0U) {
        dmr_ms_dump_bootstrap_debug_burst(opts, state);
        dmr_ms_dump_dsp_output(opts, state);
    }
    /* Burst A carries the sync, no EMB: it decodes only on a gate a call already opened (dmr_ms_gate_burst()). */
    const int open = dmr_confidence_voice_slot_open(state, 0U);
    const int log_held = !open && opts->payload == 1;
    const unsigned int first_frame = log_held ? dmr_ms_first_read_back_frame(invalid) : 0U;
    dmr_ms_print_bootstrap_sync(opts, state, timestr, log_held ? dmr_ms_held_bootstrap_mark(first_frame) : "");

    dmr_confidence_note_voice_sync(state, 0U);
    state->dmr_emb_err[0] = 0U;
    if (open) {
        dmr_ms_prepare_frames(state, &frames);
        dmr_ms_decode_bootstrap_frames(opts, state, &frames, invalid);
    } else if (log_held) {
        dmr_ms_log_held_bootstrap_frames(opts, &frames, first_frame);
    }

    dmr_ms_skip_other_slot(opts, state, &at); //skip to next TDMA slot
    dmr_ms_voice_cycle(opts, state, &at);     //bootstrap into full TDMA frame
}

/* After a data burst: the other slot's time and the next burst's CACH and first half, up to its sync, with the
   recording for that sync armed a dibit ahead of it (dmr_ms_note_hunt_sync_anchor()). */
static void
dmr_ms_data_read_to_next_sync(dsd_opts* opts, dsd_state* state) {
    //should just be loaded in the dmr_payload_buffer instead now
    //but we want to read dibits so the buffer has actual good values in it
    for (int i = 0; i < 144; i++) { // 66
        (void)get_dibit_and_analog_signal(opts, state, NULL);
        state->dmr_stereo_payload[i] = 1; // set to one so first frame will fail intentionally instead of zero fill
    }
    //CACH + First Half Payload = 12 + 54
    for (int i = 0; i < 66; i++) { // 66
        if (i == 65) {
            dsd_symbol_arm_hunt_sync_anchor(state);
        }
        (void)get_dibit_and_analog_signal(opts, state, NULL);
        state->dmr_stereo_payload[i + 66] =
            1; ////set to one so first frame will fail intentionally instead of zero fill
    }
}

//simplied to a simple data collector, and then passed on to dmr_data_sync for the usual processing
void
dmrMSData(dsd_opts* opts, dsd_state* state) {
    /* Read before any symbol is: a read-back not all the stream's (dsd_state_sync_readback_invalid()) holds the burst's
       CACH and the first half of its payload and slot type, so nothing of the burst decodes. */
    const unsigned int invalid = dsd_state_sync_readback_invalid(state);
    dmr_ms_note_hunt_sync_anchor(state);

    char timestr[9];
    (void)dsd_format_local_datetime(dsd_decode_time(), DSD_LOCAL_DATETIME_TIME_COLON, timestr, sizeof timestr);

    int i;
    int dibit;
    const int* dibit_p;
    const dsd_dibit_soft_t* soft_p = NULL;
    const uint32_t carrier_seq = state->carrier_seq;

    if (state->dmr_soft_buf != NULL && state->dmr_soft_p != NULL && state->dmr_soft_p >= state->dmr_soft_buf + 90) {
        soft_p = state->dmr_soft_p - 90;
    }

    //CACH + First Half Payload + Sync = 12 + 54 + 24
    dibit_p = state->dmr_payload_p - 90;
    for (i = 0; i < 90; i++) //90
    {
        dibit = *dibit_p;
        dibit_p++;
        if (opts->inverted_dmr == 1) {
            dibit = (dibit ^ 2) & 3;
        }
        state->dmr_stereo_payload[i] = dibit;
        state->dmr_stereo_reliab[i] = soft_p != NULL ? soft_p[i].reliability : 200U;
    }

    for (i = 0; i < 54; i++) {
        dsd_dibit_soft_t soft;
        dibit = getDibitSoft(opts, state, &soft);
        if (opts->inverted_dmr == 1) {
            dibit = (dibit ^ 2) & 3;
        }
        state->dmr_stereo_payload[i + 90] = dibit;
        state->dmr_stereo_reliab[i + 90] = soft.reliability;
    }

    dmr_ms_print_sync_head(opts, state, timestr);

    DSD_SNPRINTF(state->slot1light, sizeof(state->slot1light), "%s", "");
    DSD_SNPRINTF(state->slot2light, sizeof(state->slot2light), "%s", "");

    /* Process the data, unless the carrier boundary moved the carrier count while the live half was read (issue #575):
       everything decodes only after that read, so a slot type read whole before the move would publish the colour code
       of the carrier left after the boundary forgot it. Nor when an input interruption cut the live half, which is
       erasures the reader stood in. The burst is dropped, as on a sync loss. */
    if (!dsd_state_frame_read_lost(state, carrier_seq) && invalid == 0U) {
        state->dmr_stereo = 1;
        state->dmr_ms_mode = 1;
        dmr_data_sync(opts, state);
    } else {
        DSD_FPRINTF(stderr, "\n");
    }

    state->dmr_stereo = 0;
    state->dmr_ms_mode = 0;
    state->directmode = 0; //flag off

    dmr_ms_data_read_to_next_sync(opts, state);

    /* stack buffer; no free */
}
