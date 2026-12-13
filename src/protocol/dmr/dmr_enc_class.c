// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * Per-slot hysteresis for the DMR service-option privacy bit.
 *
 * The privacy bit reaches the decoder over channels of very different
 * reliability: a voice LC header behind a 16-bit masked CRC, an embedded LC
 * behind a 5-bit checksum (a miscorrected BPTC payload passes it roughly one
 * time in 32), and on RAS systems no verifiable CRC at all. Acting on each
 * observation directly lets a single corrupt LC mute a clear call, flap the
 * published classification at the embedded-LC cadence, and -- under
 * --enc-lockout -- permanently block the talkgroup and force the channel
 * released. This module makes the applied classification sticky: strong
 * evidence applies at once, weak evidence applies tentatively and must repeat
 * before it can flip an established classification, and the lockout only acts
 * on an established encrypted classification.
 *
 * It also keeps each slot's vendor late-entry mode (dmr_le_vendor_set/_reset), which lives and resets with the
 * slot's call crypto.
 */

#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/keyring.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/protocol/dmr/dmr.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <stdint.h>

#include "dsd-neo/core/state_fwd.h"

static uint8_t
dmr_enc_class_slot_index(uint8_t slot) {
    return (uint8_t)(slot != 0U ? 1U : 0U);
}

/* Feed one service-option observation for the slot and return the SO byte
 * with the privacy bit replaced by the retained classification. `strong`
 * marks evidence trustworthy on its own (a CRC-verified voice LC header or a
 * checksum-verified PI); weak evidence establishes only by repetition. */
unsigned int
dmr_enc_class_observe(dsd_state* state, uint8_t slot, unsigned int so, int strong) {
    const uint8_t idx = dmr_enc_class_slot_index(slot);
    const uint8_t obs = (so & 0x40U) != 0U ? DMR_ENC_CLASS_ENC : DMR_ENC_CLASS_CLEAR;

    if (strong) {
        state->dmr_enc_class[idx] = obs;
        state->dmr_enc_class_est[idx] = 1U;
        state->dmr_enc_class_pending[idx] = DMR_ENC_CLASS_NONE;
    } else if (state->dmr_enc_class[idx] == DMR_ENC_CLASS_NONE) {
        // First observation of the transmission: apply tentatively so late
        // entry still classifies immediately, but leave it uncorroborated so
        // a lone corrupt LC cannot arm the lockout.
        state->dmr_enc_class[idx] = obs;
        state->dmr_enc_class_est[idx] = 0U;
        state->dmr_enc_class_pending[idx] = DMR_ENC_CLASS_NONE;
    } else if (obs == state->dmr_enc_class[idx]) {
        // A matching repeat corroborates; embedded LC repeats every 360 ms,
        // so a real classification establishes within one repeat.
        state->dmr_enc_class_est[idx] = 1U;
        state->dmr_enc_class_pending[idx] = DMR_ENC_CLASS_NONE;
    } else if (state->dmr_enc_class_est[idx] == 0U || state->dmr_enc_class_pending[idx] == obs) {
        // Contradicting a value that never corroborated, or the second
        // consecutive contradiction of an established classification: the
        // newer observation wins (a tentative replacement stays tentative; a
        // corroborated flip keeps the slot established).
        state->dmr_enc_class[idx] = obs;
        state->dmr_enc_class_pending[idx] = DMR_ENC_CLASS_NONE;
    } else {
        // Lone contradiction of an established classification: quarantine it
        // until it repeats, keeping the established bit applied.
        state->dmr_enc_class_pending[idx] = obs;
    }

    if (state->dmr_enc_class[idx] == DMR_ENC_CLASS_ENC) {
        return so | 0x40U;
    }
    return so & ~0x40U;
}

/* Strong out-of-band evidence (a checksum-verified PI header or Hytera
 * Enhanced LC, the heal of an unverified terminator restoring live crypto):
 * apply and corroborate. The classification only: a hold on the slot's voice
 * stands, for the caller to end (dmr_enc_class_release_hold()) when its
 * evidence is the call's own checked word. */
void
dmr_enc_class_force(dsd_state* state, uint8_t slot, int encrypted) {
    const uint8_t idx = dmr_enc_class_slot_index(slot);
    state->dmr_enc_class[idx] = encrypted ? DMR_ENC_CLASS_ENC : DMR_ENC_CLASS_CLEAR;
    state->dmr_enc_class_est[idx] = 1U;
    state->dmr_enc_class_pending[idx] = DMR_ENC_CLASS_NONE;
}

void
dmr_enc_class_hold(dsd_state* state) {
    if (!state) {
        return;
    }
    dmr_enc_class_hold_slot(state, 0U);
    dmr_enc_class_hold_slot(state, 1U);
}

void
dmr_enc_class_hold_slot(dsd_state* state, uint8_t slot) {
    if (!state) {
        return;
    }
    state->dmr_enc_class_held[dmr_enc_class_slot_index(slot)] = 1U;
}

void
dmr_enc_class_release_hold(dsd_state* state, uint8_t slot) {
    state->dmr_enc_class_held[dmr_enc_class_slot_index(slot)] = 0U;
}

/* The slot's classification only: a hold stays until the slot's call says (a terminator or a no-carrier pass on the
   carrier the receiver moved to says nothing of the next call there). */
void
dmr_enc_class_reset(dsd_state* state, uint8_t slot) {
    const uint8_t idx = dmr_enc_class_slot_index(slot);
    state->dmr_enc_class[idx] = DMR_ENC_CLASS_NONE;
    state->dmr_enc_class_est[idx] = 0U;
    state->dmr_enc_class_pending[idx] = DMR_ENC_CLASS_NONE;
}

void
dmr_le_vendor_set(dsd_state* state, uint8_t slot, uint8_t mode) {
    state->dmr_le_vendor[dmr_enc_class_slot_index(slot)] = mode;
}

void
dmr_le_vendor_reset(dsd_state* state, uint8_t slot) {
    state->dmr_le_vendor[dmr_enc_class_slot_index(slot)] = DMR_LE_VENDOR_NONE;
}

void
dmr_pi_precall_drop_hold(dsd_state* state, uint8_t slot) {
    const uint8_t idx = dmr_enc_class_slot_index(slot);
    state->dmr_pi_precall_rx[idx] = 0U;
    state->dmr_pi_precall_algid[idx] = 0U;
    state->dmr_pi_precall_kid[idx] = 0U;
    state->dmr_pi_precall_m[idx] = 0.0;
    state->dmr_pi_precall_ev[idx] = (uint8_t)DSD_CALL_KID_EVIDENCE_NONE;
    state->dmr_pi_precall_ev_alg[idx] = 0U;
    state->dmr_pi_precall_ev_kid[idx] = 0U;
    state->dmr_pi_precall_ev_m[idx] = 0.0;
}

int
dmr_pi_precall_ev_fresh(const dsd_state* state, uint8_t slot, double now_m) {
    const uint8_t idx = dmr_enc_class_slot_index(slot);
    const double held_m = state->dmr_pi_precall_ev_m[idx];
    return state->dmr_pi_precall_ev[idx] != (uint8_t)DSD_CALL_KID_EVIDENCE_NONE && held_m > 0.0 && now_m >= held_m
           && (now_m - held_m) <= DMR_PI_PRECALL_HOLD_S;
}

void
dmr_pi_precall_reset(dsd_state* state, uint8_t slot) {
    const uint8_t idx = dmr_enc_class_slot_index(slot);
    dmr_pi_precall_drop_hold(state, slot);
    state->dmr_crypto_inherited[idx] = 0U;
    state->dmr_crypto_inherited_algid[idx] = 0;
    state->dmr_crypto_inherited_keyid[idx] = 0;
}

void
dmr_forget_call_privacy(dsd_state* state) {
    if (!state) {
        return;
    }
    dmr_forget_call_decryption(state);
    state->dmr_fid = 0;
    state->dmr_fidR = 0;
}

void
dmr_forget_call_decryption(dsd_state* state) {
    if (!state) {
        return;
    }
    state->dmr_so = 0;
    state->dmr_soR = 0;
    state->dmr_heal_valid[0] = 0;
    state->dmr_heal_valid[1] = 0;
    for (uint8_t slot = 0U; slot < 2U; slot++) {
        dmr_enc_class_reset(state, slot);
        dmr_le_vendor_reset(state, slot);
        dmr_pi_precall_reset(state, slot);
        keyring_dmr_tg_autoload_forget_slot(state, slot);
    }
}

int
dmr_pi_precall_fresh(const dsd_state* state, uint8_t slot, double now_m) {
    const uint8_t idx = dmr_enc_class_slot_index(slot);
    const double held_m = state->dmr_pi_precall_m[idx];
    return state->dmr_pi_precall_rx[idx] != 0U && held_m > 0.0 && now_m >= held_m
           && (now_m - held_m) <= DMR_PI_PRECALL_HOLD_S;
}

int
dmr_enc_class_established_enc(const dsd_state* state, uint8_t slot) {
    const uint8_t idx = dmr_enc_class_slot_index(slot);
    return state->dmr_enc_class[idx] == DMR_ENC_CLASS_ENC && state->dmr_enc_class_est[idx] != 0U;
}

int
dmr_enc_class_established_clear(const dsd_state* state, uint8_t slot) {
    const uint8_t idx = dmr_enc_class_slot_index(slot);
    return state->dmr_enc_class[idx] == DMR_ENC_CLASS_CLEAR && state->dmr_enc_class_est[idx] != 0U;
}

int
dmr_note_kid_evidence(dsd_state* state, uint8_t slot, uint8_t kind, uint8_t alg, uint16_t kid) {
    const uint8_t idx = dmr_enc_class_slot_index(slot);
    dsd_call_snapshot call;
    if (dsd_call_state_get(state, idx, &call) <= 0 || call.phase != DSD_CALL_PHASE_ACTIVE
        || !DSD_SYNC_IS_DMR(call.protocol)) {
        // No DMR call yet (its voice LC header lost): held with the pre-call PI hold for the call the next checked LC
        // opens, replacing what an older message held (issue #995).
        state->dmr_pi_precall_ev[idx] = kind;
        state->dmr_pi_precall_ev_alg[idx] = alg;
        state->dmr_pi_precall_ev_kid[idx] = kid;
        state->dmr_pi_precall_ev_m[idx] = dsd_decode_now_mono_s();
        return 0;
    }
    // The call's own newer message supersedes evidence an older one left held. A hold still pending (its received bits
    // wait for the call's next checked LC) takes the newer evidence, so that LC does not bring the older back.
    if (state->dmr_pi_precall_rx[idx] != 0U || state->dmr_pi_precall_ev[idx] != (uint8_t)DSD_CALL_KID_EVIDENCE_NONE) {
        state->dmr_pi_precall_ev[idx] = kind;
        state->dmr_pi_precall_ev_alg[idx] = alg;
        state->dmr_pi_precall_ev_kid[idx] = kid;
        state->dmr_pi_precall_ev_m[idx] = dsd_decode_now_mono_s();
    }
    return dsd_call_state_note_kid_evidence(state, idx, DSD_SYNC_DMR_BS_VOICE_POS, call.epoch,
                                            (dsd_call_kid_evidence)kind, alg, kid)
           > 0;
}

void
dmr_note_published_live_crypto(dsd_state* state, uint8_t slot, int algid, int keyid) {
    const uint8_t idx = dmr_enc_class_slot_index(slot);
    dsd_call_snapshot call;
    if (dsd_call_state_get(state, idx, &call) <= 0) {
        return;
    }
    state->dmr_live_pub_epoch[idx] = call.epoch;
    state->dmr_live_pub_algid[idx] = algid;
    state->dmr_live_pub_keyid[idx] = keyid;
}
