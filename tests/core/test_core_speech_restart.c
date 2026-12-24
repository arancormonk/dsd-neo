// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * Each transmission's voice is that of a fresh speech decoder, whatever the slot decoded before it
 * (dsd_mbe_end_voice(), dsd_mbe_begin_voice()), for each protocol that decodes through processMbeFrame().
 * Within a transmission frames follow on each other, also over a fade and where the call learns whose it is.
 */

#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/core/vocoder.h>
#include <dsd-neo/core/voice_chain.h>
#include <mbelib-neo/mbelib.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/audio/voice_chain_internal.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"

enum { FIRST_FRAMES = 12, NEXT_FRAMES = 8, NOISE_SEED = 0x51 };

typedef struct {
    const char* name;
    int synctype;
    int slot;
    dsd_voice_protocol owner;
    dsd_mbe_codec codec;
} protocol_row;

static const protocol_row k_protocols[] = {
    {"DMR slot 1", DSD_SYNC_DMR_BS_VOICE_POS, 0, DSD_VOICE_PROTOCOL_DMR, DSD_MBE_CODEC_AMBE_2450},
    {"DMR slot 2", DSD_SYNC_DMR_BS_VOICE_POS, 1, DSD_VOICE_PROTOCOL_DMR, DSD_MBE_CODEC_AMBE_2450},
    {"DMR direct", DSD_SYNC_DMR_MS_VOICE, 0, DSD_VOICE_PROTOCOL_DMR, DSD_MBE_CODEC_AMBE_2450},
    {"P25 Phase 1", DSD_SYNC_P25P1_POS, 0, DSD_VOICE_PROTOCOL_P25P1, DSD_MBE_CODEC_IMBE_4400},
    {"P25 Phase 2 slot 1", DSD_SYNC_P25P2_POS, 0, DSD_VOICE_PROTOCOL_P25P2, DSD_MBE_CODEC_AMBE_2450},
    {"P25 Phase 2 slot 2", DSD_SYNC_P25P2_POS, 1, DSD_VOICE_PROTOCOL_P25P2, DSD_MBE_CODEC_AMBE_2450},
    {"NXDN", DSD_SYNC_NXDN_POS, 0, DSD_VOICE_PROTOCOL_NXDN, DSD_MBE_CODEC_AMBE_2450},
    {"dPMR", DSD_SYNC_DPMR_FS2_POS, 0, DSD_VOICE_PROTOCOL_DPMR, DSD_MBE_CODEC_AMBE_2450},
    {"D-STAR", DSD_SYNC_DSTAR_VOICE_POS, 0, DSD_VOICE_PROTOCOL_DSTAR, DSD_MBE_CODEC_AMBE_2400},
    {"X2-TDMA slot 1", DSD_SYNC_X2TDMA_VOICE_POS, 0, DSD_VOICE_PROTOCOL_X2TDMA, DSD_MBE_CODEC_AMBE_2450},
    {"X2-TDMA slot 2", DSD_SYNC_X2TDMA_VOICE_POS, 1, DSD_VOICE_PROTOCOL_X2TDMA, DSD_MBE_CODEC_AMBE_2450},
    {"ProVoice", DSD_SYNC_PROVOICE_POS, 0, DSD_VOICE_PROTOCOL_PROVOICE, DSD_MBE_CODEC_IMBE_4400},
};

/* What lies between the two runs of voice, and whether the second then starts a fresh decoder. */
typedef enum {
    BETWEEN_NOTHING,  /* one transmission */
    BETWEEN_FADE,     /* the call lost and reacquired: one transmission */
    BETWEEN_IDENTITY, /* the call state opens another call, no boundary received: a caller learned or corrected late */
    BETWEEN_BOUNDARY, /* what the protocol's decoder reports at a checked header, terminator or data burst */
    BETWEEN_COUNT
} between_kind;

static const char* const k_between_names[BETWEEN_COUNT] = {"nothing", "a fade", "another caller named", "a boundary"};

typedef struct {
    int armed;
    int frames;
    float samples[NEXT_FRAMES][DSD_VOICE_FRAME_SAMPLES];
    int media[NEXT_FRAMES];
} voice_trace;

typedef struct {
    dsd_opts* opts;
    dsd_state* state;
    mbe_parms parms[6];
    short out[2][100 + (DSD_VOICE_FRAME_SAMPLES * 6)];
} speech_rig;

static int
expect_int(const char* protocol, const char* what, int got, int want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "%s, %s: got %d want %d\n", protocol, what, got, want);
        return 1;
    }
    return 0;
}

static void
observe_voice(void* ctx, int slot, const float* frame, const dsd_voice_frame_info* info) {
    voice_trace* trace = (voice_trace*)ctx;
    (void)slot;
    if (!trace->armed || trace->frames >= NEXT_FRAMES) {
        return;
    }
    DSD_MEMCPY(trace->samples[trace->frames], frame, sizeof(trace->samples[0]));
    trace->media[trace->frames] = info != NULL ? (int)info->media : -1;
    trace->frames++;
}

static speech_rig*
rig_open(const protocol_row* p) {
    speech_rig* rig = (speech_rig*)calloc(1, sizeof(*rig));
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    if (rig == NULL || opts == NULL || state == NULL) {
        free(rig);
        free(opts);
        free(state);
        return NULL;
    }
    rig->opts = opts;
    rig->state = state;
    mbe_initMbeParms(&rig->parms[0], &rig->parms[1], &rig->parms[2]);
    mbe_initMbeParms(&rig->parms[3], &rig->parms[4], &rig->parms[5]);
    state->cur_mp = &rig->parms[0];
    state->prev_mp = &rig->parms[1];
    state->prev_mp_enhanced = &rig->parms[2];
    state->cur_mp2 = &rig->parms[3];
    state->prev_mp2 = &rig->parms[4];
    state->prev_mp_enhanced2 = &rig->parms[5];
    state->synctype = p->synctype;
    state->currentslot = p->slot;
    state->p25_crypto_state[0] = DSD_P25_CRYPTO_CLEAR;
    state->p25_crypto_state[1] = DSD_P25_CRYPTO_CLEAR;
    opts->floating_point = 1;
    opts->audio_gain = 1.0F;
    opts->audio_gainR = 1.0F;
    return rig;
}

static void
rig_close(speech_rig* rig) {
    dsd_state_ext_free_all(rig->state);
    free(rig->state);
    free(rig->opts);
    free(rig);
}

static void
open_call(speech_rig* rig, const protocol_row* p, uint32_t source, dsd_call_boundary boundary) {
    const dsd_call_observation call = {
        .protocol = p->synctype,
        .slot = (uint8_t)p->slot,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = 100U,
        .policy_target_id = 100U,
        .ota_source_id = source,
    };
    (void)dsd_call_state_observe(rig->state, &call, boundary);
}

/* Parameter bytes of real voice frames, as in test_ysf_dch_decode.c: 49 AMBE bits or 88 IMBE bits, MSB first. */
static const uint8_t k_ambe[2][7] = {{0xB0, 0x99, 0x2D, 0x7F, 0xA0, 0x78, 0x00},
                                     {0x90, 0x8B, 0x5D, 0x7D, 0xA4, 0x50, 0x80}};
static const uint8_t k_imbe[2][11] = {{0x18, 0x60, 0x3F, 0x5F, 0x7D, 0xCC, 0x04, 0x1F, 0xB2, 0xFE, 0x6A},
                                      {0x18, 0x51, 0xDC, 0x8C, 0xFF, 0x1C, 0x05, 0x55, 0x98, 0x2E, 0x02}};

static void
unpack_bits(const uint8_t* bytes, size_t bits, char* out) {
    for (size_t i = 0; i < bits; i++) {
        out[i] = (char)((bytes[i / 8U] >> (7U - (i % 8U))) & 1U);
    }
}

/* @p count frames of voice @p voice (0 or 1). ProVoice, which mbelib-neo has no encoder for, takes a fixed bit pattern:
   what it decodes to is no speech, but shapes the decoder's state as any frame does. */
static void
decode_frames(speech_rig* rig, const protocol_row* p, int voice, int count) {
    for (int n = 0; n < count; n++) {
        char imbe_fr[8][23] = {{0}};
        char ambe_fr[4][24] = {{0}};
        char imbe7100_fr[7][24] = {{0}};
        char bits[88];
        if (p->owner == DSD_VOICE_PROTOCOL_PROVOICE) {
            for (int i = 0; i < 7 * 24; i++) {
                imbe7100_fr[i / 24][i % 24] = (char)(i >= 24 && ((i * 7) + voice) % 5 == 0);
            }
        } else if (p->codec == DSD_MBE_CODEC_IMBE_4400) {
            unpack_bits(k_imbe[voice], 88U, bits);
            (void)mbe_encodeImbe7200x4400Frame(bits, imbe_fr);
        } else if (p->codec == DSD_MBE_CODEC_AMBE_2400) {
            unpack_bits(k_ambe[voice], 49U, bits);
            (void)mbe_encodeAmbe3600x2400Frame(bits, ambe_fr);
        } else {
            unpack_bits(k_ambe[voice], 49U, bits);
            (void)mbe_encodeAmbe3600x2450Frame(bits, ambe_fr);
        }
        /* The output played, as between frames of a live decode. */
        rig->state->audio_out_buf = rig->out[0];
        rig->state->audio_out_buf_p = rig->out[0] + 100;
        rig->state->audio_out_bufR = rig->out[1];
        rig->state->audio_out_buf_pR = rig->out[1] + 100;
        processMbeFrame(rig->opts, rig->state, p->owner, imbe_fr, ambe_fr, imbe7100_fr);
    }
}

/* The second run of voice as it reaches the voice chain, behind @p first frames of the first (0: a fresh decoder). */
static int
trace_second_voice(voice_trace* trace, const protocol_row* p, between_kind between, int first) {
    DSD_MEMSET(trace, 0, sizeof(*trace));
    speech_rig* rig = rig_open(p);
    if (rig == NULL) {
        return 1;
    }
    const uint8_t slot = (uint8_t)p->slot;
    dsd_voice_chain_set_observer_for_test(observe_voice, trace);
    if (first > 0) {
        open_call(rig, p, 7U, DSD_CALL_BOUNDARY_BEGIN);
        decode_frames(rig, p, 0, first);
        if (between == BETWEEN_FADE) {
            (void)dsd_call_state_end_ex(rig->state, slot, 0.0, DSD_CALL_END_SYNC_LOSS);
            open_call(rig, p, 7U, DSD_CALL_BOUNDARY_CONTINUE);
        }
        if (between == BETWEEN_BOUNDARY) {
            dsd_mbe_end_voice(rig->state, p->slot, p->owner);
        }
    }
    if (first == 0 || between == BETWEEN_IDENTITY) {
        open_call(rig, p, 9U, DSD_CALL_BOUNDARY_BEGIN);
    }
    trace->armed = 1;
    mbe_setThreadRngSeed((uint32_t)NOISE_SEED);
    decode_frames(rig, p, 1, NEXT_FRAMES);
    dsd_voice_chain_set_observer_for_test(NULL, NULL);
    rig_close(rig);
    return expect_int(p->name, "frames heard", trace->frames, NEXT_FRAMES);
}

/* Bit for bit: the same synthesis from the same inputs. */
static int
same_voice(const voice_trace* a, const voice_trace* b) {
    return memcmp(a->media, b->media, sizeof(a->media)) == 0
           && memcmp((const void*)a->samples, (const void*)b->samples, sizeof(a->samples)) == 0;
}

static int
test_each_transmission_starts_a_fresh_decoder(void) {
    static voice_trace alone;
    static voice_trace behind;
    int rc = 0;
    for (size_t i = 0; i < sizeof k_protocols / sizeof k_protocols[0]; i++) {
        const protocol_row* p = &k_protocols[i];
        rc |= trace_second_voice(&alone, p, BETWEEN_NOTHING, 0);
        for (int b = 0; b < BETWEEN_COUNT; b++) {
            rc |= trace_second_voice(&behind, p, (between_kind)b, FIRST_FRAMES);
            rc |= expect_int(p->name, k_between_names[b], same_voice(&behind, &alone), b == BETWEEN_BOUNDARY);
        }
    }
    return rc;
}

/* The error rate stands for the decoder's state: kept by a decoder that goes on, 0 in one that started over. */
#define PLANTED_RATE 0.5F

static int
holds_nothing(const dsd_state* state, int slot) {
    return state->mbe_voice_held[slot].codec == (uint8_t)DSD_MBE_CODEC_NONE;
}

static int
kept_after(speech_rig* rig, int slot, dsd_voice_protocol owner, dsd_mbe_codec codec) {
    mbe_parms* prev = slot == 0 ? rig->state->prev_mp : rig->state->prev_mp2;
    prev->errorRate = PLANTED_RATE;
    dsd_mbe_begin_voice(rig->state, slot, owner, codec);
    return prev->errorRate > PLANTED_RATE / 2.0F;
}

static int
test_what_restarts_a_slot(void) {
    speech_rig* rig = rig_open(&k_protocols[0]);
    if (rig == NULL) {
        return 1;
    }
    dsd_state* const state = rig->state;
    int rc = expect_int("DMR", "fresh before a frame", holds_nothing(state, 0), 1);
    rc |= expect_int("DMR", "first frame", kept_after(rig, 0, DSD_VOICE_PROTOCOL_DMR, DSD_MBE_CODEC_AMBE_2450), 1);
    rc |= expect_int("DMR", "slot 2's first", kept_after(rig, 1, DSD_VOICE_PROTOCOL_DMR, DSD_MBE_CODEC_AMBE_2450), 1);
    rc |= expect_int("DMR", "second frame", kept_after(rig, 0, DSD_VOICE_PROTOCOL_DMR, DSD_MBE_CODEC_AMBE_2450), 1);
    rc |= expect_int("DMR", "fresh behind frames", holds_nothing(state, 0), 0);

    /* A boundary on slot 1 is nothing to slot 2. */
    state->prev_mp->errorRate = PLANTED_RATE;
    state->prev_mp2->errorRate = PLANTED_RATE;
    dsd_mbe_end_voice(state, 0, DSD_VOICE_PROTOCOL_X2TDMA); /* another protocol's bound, a false sync at worst */
    rc |= expect_int("DMR", "kept over another's bound", state->prev_mp->errorRate > PLANTED_RATE / 2.0F, 1);
    dsd_mbe_end_voice(state, 0, DSD_VOICE_PROTOCOL_DMR);
    rc |= expect_int("DMR", "slot 1 kept", state->prev_mp->errorRate > PLANTED_RATE / 2.0F, 0);
    rc |= expect_int("DMR", "slot 2 kept", state->prev_mp2->errorRate > PLANTED_RATE / 2.0F, 1);
    rc |= expect_int("DMR", "slot 1 fresh", holds_nothing(state, 0), 1);
    rc |= expect_int("DMR", "slot 2 fresh", holds_nothing(state, 1), 0);

    /* The bounds lost, another codec or protocol still restarts it, once. */
    rc |= expect_int("YSF", "half rate", kept_after(rig, 0, DSD_VOICE_PROTOCOL_YSF, DSD_MBE_CODEC_AMBE_2450), 1);
    rc |= expect_int("YSF", "to full rate", kept_after(rig, 0, DSD_VOICE_PROTOCOL_YSF, DSD_MBE_CODEC_IMBE_4400), 0);
    rc |= expect_int("YSF", "full rate on", kept_after(rig, 0, DSD_VOICE_PROTOCOL_YSF, DSD_MBE_CODEC_IMBE_4400), 1);
    rc |= expect_int("P25", "behind YSF", kept_after(rig, 0, DSD_VOICE_PROTOCOL_P25P1, DSD_MBE_CODEC_IMBE_4400), 0);
    rc |= expect_int("P25", "goes on", kept_after(rig, 0, DSD_VOICE_PROTOCOL_P25P1, DSD_MBE_CODEC_IMBE_4400), 1);

    /* No such slot, no state. */
    dsd_mbe_begin_voice(NULL, 0, DSD_VOICE_PROTOCOL_DMR, DSD_MBE_CODEC_AMBE_2450);
    dsd_mbe_begin_voice(state, 2, DSD_VOICE_PROTOCOL_DMR, DSD_MBE_CODEC_AMBE_2450);
    dsd_mbe_restart_slot_speech(NULL, 0);
    dsd_mbe_restart_slot_speech(state, -1);
    dsd_mbe_end_voice(NULL, 0, DSD_VOICE_PROTOCOL_P25P1);
    dsd_mbe_end_voice(state, 2, DSD_VOICE_PROTOCOL_P25P1);
    rc |= expect_int("P25", "still held", holds_nothing(state, 0), 0);
    rig_close(rig);
    return rc;
}

/* A frame through the vocoder tells the decoder whose it is, on the slot that decodes it. */
static int
test_each_protocol_names_its_voice(void) {
    int rc = 0;
    for (size_t i = 0; i < sizeof k_protocols / sizeof k_protocols[0]; i++) {
        const protocol_row* p = &k_protocols[i];
        speech_rig* rig = rig_open(p);
        if (rig == NULL) {
            return 1;
        }
        open_call(rig, p, 7U, DSD_CALL_BOUNDARY_BEGIN);
        decode_frames(rig, p, 0, 1);
        rc |= expect_int(p->name, "owner", rig->state->mbe_voice_held[p->slot].owner, (int)p->owner);
        rc |= expect_int(p->name, "codec", rig->state->mbe_voice_held[p->slot].codec, (int)p->codec);
        rc |= expect_int(p->name, "other slot", holds_nothing(rig->state, 1 - p->slot), 1);
        rig_close(rig);
    }
    return rc;
}

int
main(void) {
    int rc = test_what_restarts_a_slot();
    rc |= test_each_protocol_names_its_voice();
    rc |= test_each_transmission_starts_a_fresh_decoder();
    return rc;
}
