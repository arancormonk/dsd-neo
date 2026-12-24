// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2025 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Voice/vocoder decode entrypoints.
 *
 * Declares the MBE decode functions implemented in `src/core/vocoder/`.
 */

#ifndef DSD_NEO_INCLUDE_DSD_NEO_CORE_VOCODER_H_H
#define DSD_NEO_INCLUDE_DSD_NEO_CORE_VOCODER_H_H

#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/state_fwd.h>

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint8_t bit;
    uint8_t reliability;
} dsd_vocoder_soft_bit;

static inline dsd_vocoder_soft_bit
dsd_vocoder_soft_bit_from_hard_llr(int bit, int16_t llr) {
    int reliability = llr < 0 ? -(int)llr : (int)llr;
    if (reliability > 255) {
        reliability = 255;
    }
    dsd_vocoder_soft_bit out = {(uint8_t)(bit ? 1 : 0), (uint8_t)reliability};
    return out;
}

/**
 * The protocol that owns a voice frame, as distinct from the codec path that decodes it.
 *
 * The codec path still follows `state->synctype`, which YSF and scrambled dPMR set to another protocol's value to
 * borrow its decoder (YSF V/D Type 1 and scrambled dPMR halves decode as NXDN, YSF full rate as P25 Phase 1). The
 * owner decides which crypto transforms and key selection may touch the frame (issue #656):
 * - DMR: privacy, Hytera, vendor scramblers, DMR ALG IDs and the P25 ALG IDs DMR carries.
 * - P25P1: P25 multicrypt (DES, TDEA, DES-XL, AES) and RC4.
 * - P25P2: P25 DES, AES and RC4.
 * - NXDN, DPMR: the NXDN scrambler and NXDN cipher 2/3 (dPMR reaches them only on its scrambled halves).
 * - YSF, D-STAR, X2-TDMA, ProVoice, NONE: no crypto transform.
 * The manual `-S` keystream applies on the shared DMR / P25 Phase 2 / clear dPMR slot path whatever the owner.
 */
typedef enum {
    DSD_VOICE_PROTOCOL_NONE = 0,
    DSD_VOICE_PROTOCOL_DMR,
    DSD_VOICE_PROTOCOL_P25P1,
    DSD_VOICE_PROTOCOL_P25P2,
    DSD_VOICE_PROTOCOL_NXDN,
    DSD_VOICE_PROTOCOL_DPMR,
    DSD_VOICE_PROTOCOL_YSF,
    DSD_VOICE_PROTOCOL_DSTAR,
    DSD_VOICE_PROTOCOL_X2TDMA,
    DSD_VOICE_PROTOCOL_PROVOICE,
} dsd_voice_protocol;

void processMbeFrame(dsd_opts* opts, dsd_state* state, dsd_voice_protocol protocol, char imbe_fr[8][23],
                     char ambe_fr[4][24], char imbe7100_fr[7][24]);
void processMbeFrameSoft(dsd_opts* opts, dsd_state* state, dsd_voice_protocol protocol,
                         dsd_vocoder_soft_bit imbe_fr[8][23], dsd_vocoder_soft_bit ambe_fr[4][24],
                         dsd_vocoder_soft_bit imbe7100_fr[7][24]);

/**
 * Account for a P25 Phase 1 IMBE frame the decoder drops before the vocoder (non-standard C0 or the crypto gate):
 * the frame consumes its keystream position (11 octets of multicrypt keystream, generated first if this frame would have
 * generated it, or 11 RC4 drop octets) exactly as a decoded frame does, so the frames after it in the superframe
 * decrypt with their own keystream. Nothing is synthesized or output.
 */
void dsd_mbe_p25p1_skip_voice_frame(dsd_state* state);

/**
 * Step past an AMBE frame the NXDN decoder would have decoded (NXDN, or a scrambled dPMR half) that is not decoded:
 * under the rule a decoded frame follows (the Scramble, cipher 0x01, or a forced key, with a key loaded) the Scramble
 * LFSR in nxdn_payload_mi steps past the frame's 49 bits exactly as decoding it would, loading the key first when the
 * register is empty, so the frames after it descramble in phase (dPMR places its scrambler at a half's frame in the
 * superframe with it). Nothing is synthesized or output. The DES and AES keystreams (cipher 0x02, 0x03) are not
 * stepped.
 */
void dsd_mbe_nxdn_scramble_skip_voice_frame(dsd_state* state);

/** Decode and log one soft IMBE frame without synthesizing or emitting media. */
void dsd_mbe_log_imbe_soft_frame(dsd_opts* opts, dsd_state* state, dsd_vocoder_soft_bit imbe_fr[8][23]);

/** Decode and log one soft AMBE frame without synthesizing or emitting media. */
void dsd_mbe_log_ambe_soft_frame(dsd_opts* opts, dsd_state* state, dsd_vocoder_soft_bit ambe_fr[4][24]);

/**
 * Under -Z only: print one AMBE 3600x2450 frame of a voice burst the decoder holds (a DMR burst whose slot has not
 * yet qualified), as AMBE FEC recovers it: no key, scrambler or synthesis, and never to the frame log. It reads and
 * writes no decoder state, error counts included. A frame the FEC decoder rejects prints nothing.
 */
void dsd_mbe_log_held_ambe_frame(const dsd_opts* opts, char ambe_fr[4][24]);

void playMbeFiles(dsd_opts* opts, dsd_state* state, int argc, char** argv);
/**
 * Plays argv[state->optind..argc-1] in order (-r, issue #1037 part 2): a file that cannot be opened or read, or holds
 * nothing this reader plays, is logged by name, changes nothing and counts as failed, and the next one plays; a Stop
 * ends the list and fails no file. Returns the number of failed files (0 for an empty list). playMbeFiles() is this,
 * its count dropped.
 */
int dsd_mbe_play_files(dsd_opts* opts, dsd_state* state, int argc, char** argv);

/** A playlist's readiness answer (dsd_mbe_play_files_when_ready()). */
typedef enum {
    DSD_MBE_PLAY_PROCEED = 0, /**< the run is ready: the file commits and plays */
    DSD_MBE_PLAY_STOPPED = 1, /**< the run stops: the file ends stopped, before it commits */
} dsd_mbe_play_readiness;

/** Asked by the playlist at the first file that plays, before it commits; @p context is the caller's. */
typedef dsd_mbe_play_readiness (*dsd_mbe_play_ready_fn)(dsd_opts* opts, dsd_state* state, void* context);

/**
 * dsd_mbe_play_files(), with @p ready (NULL: none) asked once, by the first file a reader accepts, at its commit
 * boundary: after the file is read and checked, before it becomes the run's, is announced or ends the earlier file's
 * call. DSD_MBE_PLAY_STOPPED ends that file stopped (no failure) with nothing of it committed, and the list ends;
 * after DSD_MBE_PLAY_PROCEED it is not asked again. A file refused, unreadable or stopped before its commit boundary
 * does not ask it. The engine opens a playback run's outputs here (issue #1023).
 */
int dsd_mbe_play_files_when_ready(dsd_opts* opts, dsd_state* state, int argc, char** argv, dsd_mbe_play_ready_fn ready,
                                  void* context);

/**
 * mbelib-neo's float PCM is int16 / 7: mbe_floattoshort() multiplies by 7. The synthesized-voice buffers hold
 * int16-scale samples, which the output gain, auto-gain and WAV stages expect, so each frame mbelib-neo
 * synthesizes is scaled by this once, as it arrives.
 */
#define DSD_MBE_PCM16_PER_FLOAT 7.0f

/** Scale one 160-sample frame of mbelib-neo float PCM to the int16 scale of the voice buffers. */
static inline void
dsd_mbe_float_to_pcm16_scale(float* samples) {
    if (!samples) {
        return;
    }
    for (int i = 0; i < 160; i++) {
        samples[i] *= DSD_MBE_PCM16_PER_FLOAT;
    }
}

/** The codecs that share a slot's speech decoder, whose model of one codec's voice says nothing of another's. */
typedef enum {
    DSD_MBE_CODEC_NONE = 0,
    DSD_MBE_CODEC_AMBE_2400, /**< D-STAR */
    DSD_MBE_CODEC_AMBE_2450, /**< DMR, P25 Phase 2, NXDN, dPMR, X2-TDMA, YSF half rate */
    DSD_MBE_CODEC_IMBE_4400, /**< P25 Phase 1, YSF full rate, ProVoice */
} dsd_mbe_codec;

/** Restart the speech decoder of one logical voice slot (0 or 1): the next frame follows on none before it, neither
 * predicted from their speech nor muted for their errors. The audio already decoded stays. */
void dsd_mbe_restart_slot_speech(dsd_state* state, int slot);

/**
 * @brief A transmission of @p owner on logical voice slot @p slot (0 or 1) starts or ended: restart the slot's speech
 * decoder if it holds @p owner's voice.
 *
 * The decoder predicts a frame from those before it, repeats them in place of a damaged one and mutes while their error
 * rate is high, which holds within one transmission alone. Each protocol calls this where a header, a terminator or a
 * data burst bounds a transmission; not where a signal fades, whose error rate still speaks for what follows, nor where
 * a call merely learns whose it is, nor on a slot in doubt, where it would cut a running call.
 */
void dsd_mbe_end_voice(dsd_state* state, int slot, dsd_voice_protocol owner);

/**
 * @brief Slot @p slot's speech decoder is about to decode a frame of @p owner in @p codec.
 *
 * Restarts it when it holds another protocol's voice or another codec's: what bounded the transmissions was lost then.
 * processMbeFrame() and processMbeFrameSoft() call it; a producer that hands parameters to mbelib-neo itself does so
 * before each frame. Decoder thread only.
 */
void dsd_mbe_begin_voice(dsd_state* state, int slot, dsd_voice_protocol owner, dsd_mbe_codec codec);

/** Purge queued/working audio and vocoder history for one logical voice slot. */
void dsd_mbe_purge_slot_audio(dsd_state* state, int slot);

#ifdef __cplusplus
}
#endif
#endif /* DSD_NEO_INCLUDE_DSD_NEO_CORE_VOCODER_H_H */
