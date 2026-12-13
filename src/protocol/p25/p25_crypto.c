// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/events.h>
#include <dsd-neo/core/file_io.h>
#include <dsd-neo/core/key_presence.h>
#include <dsd-neo/core/keyring.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/core/vocoder.h>
#include <dsd-neo/protocol/p25/p25_crypto.h>
#include <dsd-neo/protocol/p25/p25_trunk_sm.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/signal_search_hooks.h>
#include <stddef.h>
#include <stdint.h>

#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state_fwd.h>

#define P25_P1_LOCKOUT_ESS_REPEAT_WINDOW_S 1.0

static int
p25_crypto_slot_valid(int slot) {
    return slot == 0 || slot == 1;
}

const char*
p25_algid_name(uint8_t algid) {
    switch (algid) {
        case 0x80: return "UNENCRYPTED";
        case 0x81: return "DES-OFB";
        case 0x82: return "2-KEY 3DES";
        case 0x83: return "3-KEY 3DES";
        case 0x84: return "AES-256";
        case 0x85: return "AES-128";
        case 0x88: return "AES-CBC";
        case 0x89: return "AES-128-OFB";
        case 0x9F: return "DES-XL";
        case 0xAA: return "ADP/RC4";
        case 0xAF: return "AES-256-GCM";
        default: return NULL;
    }
}

static int
p25_crypto_slot_algid(const dsd_state* state, int slot) {
    return slot == 0 ? state->payload_algid : state->payload_algidR;
}

static int
p25_crypto_slot_keyid(const dsd_state* state, int slot) {
    return slot == 0 ? state->payload_keyid : state->payload_keyidR;
}

static uint64_t
p25_crypto_slot_mi(const dsd_state* state, int slot) {
    return slot == 0 ? state->payload_miP : state->payload_miN;
}

static void
p25_crypto_store_metadata(dsd_state* state, int slot, int algid, int keyid, uint64_t mi) {
    if (slot == 0) {
        state->payload_algid = algid;
        state->payload_keyid = keyid;
        state->payload_miP = mi;
        return;
    }
    state->payload_algidR = algid;
    state->payload_keyidR = keyid;
    state->payload_miN = mi;
}

static void
p25_crypto_set_state(dsd_state* state, int slot, dsd_p25_crypto_state crypto_state) {
    if (!state || !p25_crypto_slot_valid(slot)) {
        return;
    }
    state->p25_crypto_state[slot] = crypto_state;
    if (!p25_crypto_audio_ready(state, slot)) {
        state->p25_p2_audio_allowed[slot] = 0;
    }
}

static dsd_call_crypto_state
p25_crypto_canonical_classification(dsd_p25_crypto_state crypto_state) {
    switch (crypto_state) {
        case DSD_P25_CRYPTO_CLEAR: return DSD_CALL_CRYPTO_CLEAR;
        case DSD_P25_CRYPTO_ENCRYPTED_PENDING: return DSD_CALL_CRYPTO_ENCRYPTED_PENDING;
        case DSD_P25_CRYPTO_DECRYPTABLE: return DSD_CALL_CRYPTO_DECRYPTABLE;
        case DSD_P25_CRYPTO_BLOCKED: return DSD_CALL_CRYPTO_ENCRYPTED;
        default: return DSD_CALL_CRYPTO_UNKNOWN;
    }
}

static int
p25_crypto_phase1_protocol(const dsd_state* state) {
    if (DSD_SYNC_IS_P25P1(state->synctype)) {
        return state->synctype;
    }
    return DSD_SYNC_IS_P25P1(state->lastsynctype) ? state->lastsynctype : DSD_SYNC_P25P1_POS;
}

static int64_t
p25_crypto_phase1_carrier_frequency(const dsd_state* state) {
    const p25_sm_ctx_t* sm = p25_sm_get_ctx();
    if (sm && sm->initialized && !sm->vc_is_tdma && sm->vc_freq_hz != 0) {
        return sm->vc_freq_hz;
    }
    if (state->p25_vc_freq[0] != 0) {
        return state->p25_vc_freq[0];
    }
    return state->trunk_vc_freq[0];
}

void
p25_crypto_note_phase1_lockout_epoch(dsd_state* state, uint64_t call_epoch) {
    if (!state) {
        return;
    }
    DSD_MEMSET(&state->p25_p1_lockout_epoch, 0, sizeof(state->p25_p1_lockout_epoch));
    if (call_epoch == 0U) {
        return;
    }
    const p25_sm_ctx_t* sm = p25_sm_get_ctx();
    state->p25_p1_lockout_epoch.call_epoch = call_epoch;
    state->p25_p1_lockout_epoch.frequency_hz = p25_crypto_phase1_carrier_frequency(state);
    state->p25_p1_lockout_epoch.recorded_m = dsd_decode_now_mono_s();
    state->p25_p1_lockout_epoch.grant_generation = sm ? sm->grant_count : 0U;
    state->p25_p1_lockout_epoch.valid = 1U;
}

void
p25_crypto_clear_phase1_lockout_epoch(dsd_state* state) {
    if (state) {
        DSD_MEMSET(&state->p25_p1_lockout_epoch, 0, sizeof(state->p25_p1_lockout_epoch));
    }
}

// Whether the recorded lockout still describes the carrier we are on: same
// assignment generation, same frequency, and a repeat seen recently enough.
static int
p25_crypto_phase1_lockout_context_current(const dsd_state* state, double now_m) {
    const dsd_p25_p1_lockout_epoch_state* locked = &state->p25_p1_lockout_epoch;
    const p25_sm_ctx_t* sm = p25_sm_get_ctx();
    return locked->valid && locked->recorded_m > 0.0 && now_m >= locked->recorded_m
           && (now_m - locked->recorded_m) <= P25_P1_LOCKOUT_ESS_REPEAT_WINDOW_S
           && locked->grant_generation == (sm ? sm->grant_count : 0U)
           && locked->frequency_hz == p25_crypto_phase1_carrier_frequency(state);
}

// Whether the canonical slot still holds the ended call the lockout recorded,
// carrying the same key this ESS resolved.
static int
p25_crypto_phase1_lockout_call_matches(const dsd_state* state) {
    dsd_call_snapshot call;
    if (dsd_call_state_get(state, 0U, &call) <= 0 || call.phase != DSD_CALL_PHASE_ENDED
        || !DSD_SYNC_IS_P25P1(call.protocol) || call.epoch != state->p25_p1_lockout_epoch.call_epoch) {
        return 0;
    }
    return call.algid != 0U && (int)call.algid == state->payload_algid && (int)call.kid == state->payload_keyid;
}

static int
p25_crypto_phase1_ess_continues_ended_call(dsd_state* state) {
    // The encryption lockout ends the canonical call directly, without the
    // TDU path that arms p25_p1_identity_pending. ESS repeats that follow on
    // the same carrier (LDU2 every superframe until the release retunes)
    // re-describe the transmission already recorded; beginning an
    // identity-less epoch for them surfaces a phantom TGT 0 / SRC 0 event
    // carrying the resolved ALG/KID when the channel releases.
    if (state->p25_p1_identity_pending) {
        return 0;
    }
    const double now_m = dsd_decode_now_mono_s();
    if (!p25_crypto_phase1_lockout_context_current(state, now_m) || !p25_crypto_phase1_lockout_call_matches(state)) {
        return 0;
    }
    // Slide the window forward on every accepted repeat. Measuring from the
    // lockout instant alone would expire mid-hangtime and let the next LDU2
    // mint the phantom epoch anyway; measuring from the last accepted repeat
    // keeps the suppression alive exactly as long as the carrier keeps
    // re-describing the same ended call, and still lets a later transmission
    // through once the ESS stops repeating for longer than the window.
    state->p25_p1_lockout_epoch.recorded_m = now_m;
    return 1;
}

/* The ESS carries no frequency, so the call it opens takes this carrier's (issue #575). With trunking on that is the
 * voice channel the receiver followed (p25_vc_freq[], else trunk_vc_freq[] while followed). With trunking off a grant's
 * frequency belongs to the call whose target it named, so the call takes only one a grant update naming its own
 * @p target left (p25_conventional_grant_frequency()); a call opened without one takes none, and its row falls back to
 * the tuned frequency. Never trunk_vc_freq[] then: a DMR grant writes it for display, naming another channel. */
static int64_t
p25_crypto_phase1_epoch_frequency(const dsd_opts* opts, const dsd_state* state, uint32_t target) {
    if (opts == NULL || opts->trunk_enable == 0) {
        return p25_conventional_grant_frequency(state, 0, target);
    }
    if (state->p25_vc_freq[0] != 0) {
        return state->p25_vc_freq[0];
    }
    return dsd_opts_trunk_vc_followed(opts) ? state->trunk_vc_freq[0] : 0;
}

static int
p25_crypto_ensure_phase1_call(const dsd_opts* opts, dsd_state* state) {
    dsd_call_snapshot call;
    const int active = dsd_call_state_get(state, 0U, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE;
    if (active && DSD_SYNC_IS_P25P1(call.protocol)
        && (!state->p25_p1_identity_pending || state->p25_p1_identity_epoch_started)) {
        return 0;
    }
    if (!p25_sm_phase1_crypto_epoch_allowed(opts)) {
        return 0;
    }
    if (p25_crypto_phase1_ess_continues_ended_call(state)) {
        return 0;
    }

    dsd_call_observation observation = {
        .protocol = p25_crypto_phase1_protocol(state),
        .slot = 0U,
        .kind = DSD_CALL_KIND_VOICE,
    };
    // On a tuned assignment whose ESS resolves before any LCW/voice evidence,
    // the grant already names this call. Beginning identity-less here splits
    // the call across two rows when the encryption lockout releases the
    // channel before an LCW ever decodes: a TGT 0 row carrying the resolved
    // ALG/KID plus the staged assignment row with pending crypto. The
    // conventional identity-pending flow keeps the identity-less epoch -- the
    // LCW that follows names that call, not the retained assignment.
    int assignment_is_group = 0;
    uint32_t assignment_target = 0U;
    uint32_t assignment_policy_target = 0U;
    if (!state->p25_p1_identity_pending
        && p25_sm_phase1_assignment_identity(&assignment_is_group, &assignment_target, &assignment_policy_target)) {
        observation.kind = assignment_is_group ? DSD_CALL_KIND_GROUP_VOICE : DSD_CALL_KIND_PRIVATE_VOICE;
        observation.ota_target_id = assignment_target;
        observation.policy_target_id = assignment_policy_target;
    }
    observation.frequency_hz = p25_crypto_phase1_epoch_frequency(opts, state, assignment_target);
    const int began = dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN) > 0;
    if (began && state->p25_p1_identity_pending) {
        state->p25_p1_identity_epoch_started = 1;
    }
    return began;
}

// What a received ALG ID says about encryption (dsd_call_crypto_update::enc_observed): 0x80 is clear, any other
// non-zero value encrypted. An ALG ID not received says nothing.
static uint8_t
p25_crypto_enc_observed(uint8_t algid, uint8_t received) {
    if ((received & DSD_CALL_CRYPTO_RX_ALG) == 0U || algid == 0U) {
        return DSD_CALL_ENC_OBSERVED_NONE;
    }
    return algid == 0x80U ? DSD_CALL_ENC_OBSERVED_CLEAR : DSD_CALL_ENC_OBSERVED_ENCRYPTED;
}

// @p received: the DSD_CALL_CRYPTO_RX_* fields of the slot's stored ALG ID and key id that this publication received
// over the air -- only a resolution of an FEC/CRC-accepted HDU, LDU2, ESS or MAC_PTT tuple that no quarantine deferred.
//
// @p own: the slot's stored tuple is now this call's (a resolution, or a new classification that cleared it). A
// republish that is not keeps marking live values a replaced conventional call left behind as carried.
//
// @p evidence: the dsd_call_kid_evidence a resolution names for the call's key ID (issue #995) beyond what @p received
// says: WITHDRAWN for a clear tuple (ALG ID 0x80: its KID $0000 names no key), UNCHECKED for an accepted tuple its own
// check did not verify (a soft-erasure RS decode); NONE otherwise (a republish names none and keeps the call's).
static void
p25_crypto_publish_canonical(const dsd_opts* opts, dsd_state* state, int slot, uint8_t received, int own,
                             uint8_t evidence) {
    if (!state || !p25_crypto_slot_valid(slot)) {
        return;
    }
    if (own) {
        state->p25_crypto_inherited[slot] = 0U;
    }
    const int carried = p25_crypto_live_is_inherited(state, slot);
    dsd_call_crypto_update update = {
        .classification = carried ? p25_crypto_carried_classification(state, slot)
                                  : p25_crypto_canonical_classification(state->p25_crypto_state[slot]),
        .algid = (uint8_t)p25_crypto_slot_algid(state, slot),
        .kid = (uint16_t)p25_crypto_slot_keyid(state, slot),
        .mi = p25_crypto_slot_mi(state, slot),
        .audio_permitted = (uint8_t)(p25_crypto_audio_permitted(opts, state, slot) ? 1 : 0),
        .received = carried ? 0U : received,
        .carried = (uint8_t)carried,
        .kid_evidence = evidence,
    };
    update.evidence_alg = update.algid;
    update.evidence_kid = update.kid;
    update.enc_observed = p25_crypto_enc_observed(update.algid, update.received);
    // Only the open P25 call is described: a resolution that opened none (an ESS on the control channel) leaves the
    // slot holding an ended call, or another protocol's, and neither its crypto nor its key choice is this frame's. The
    // store refuses another protocol's call, and an ended one for the update; the key choice record takes an ended
    // call, so the open phase is checked here.
    dsd_call_snapshot call;
    if (dsd_call_state_get(state, (uint8_t)slot, &call) <= 0 || call.phase != DSD_CALL_PHASE_ACTIVE) {
        return;
    }
    (void)dsd_call_state_update_crypto(state, (uint8_t)slot, DSD_SYNC_P25P1_POS, &update);
    const int available = update.classification == DSD_CALL_CRYPTO_DECRYPTABLE ? 1
                          : update.classification == DSD_CALL_CRYPTO_ENCRYPTED ? 0
                                                                               : -1;
    (void)dsd_call_state_note_key_selection(state, (uint8_t)slot, DSD_SYNC_P25P1_POS, call.epoch,
                                            state->keyloader ? DSD_CALL_KEY_SIGNALED : DSD_CALL_KEY_DIRECT, update.kid,
                                            state->keyloader ? update.kid : -1, available, DSD_CALL_KEY_FALLBACK_NONE);
}

static void
p25_crypto_reset_stream_state(dsd_state* state, dsd_p25_crypto_phase phase, int slot) {
    if (slot == 0) {
        state->DMRvcL = 0;
        state->bit_counterL = 0;
        state->dropL = (phase == DSD_P25_CRYPTO_PHASE1) ? 267 : 256;
        DSD_MEMSET(state->ks_octetL, 0, sizeof(state->ks_octetL));
        DSD_MEMSET(state->ks_bitstreamL, 0, sizeof(state->ks_bitstreamL));
        if (phase == DSD_P25_CRYPTO_PHASE1) {
            state->p25vc = 0;
            state->octet_counter = 0;
        }
        return;
    }

    state->DMRvcR = 0;
    state->bit_counterR = 0;
    state->dropR = 256;
    DSD_MEMSET(state->ks_octetR, 0, sizeof(state->ks_octetR));
    DSD_MEMSET(state->ks_bitstreamR, 0, sizeof(state->ks_bitstreamR));
}

static int
p25_crypto_algorithm_supported(dsd_p25_crypto_phase phase, int algid) {
    if (algid == 0xAA || algid == 0x81 || algid == 0x84 || algid == 0x89) {
        return 1;
    }
    if (phase == DSD_P25_CRYPTO_PHASE1 && (algid == 0x83 || algid == 0x9F)) {
        return 1;
    }
    return 0;
}

static int
p25_crypto_has_complete_key(const dsd_state* state, dsd_p25_crypto_phase phase, int slot, int algid) {
    if (!p25_crypto_algorithm_supported(phase, algid)) {
        return 0;
    }

    if (algid == 0xAA || algid == 0x81 || algid == 0x9F) {
        return dsd_key_scalar_present(state, slot);
    }

    if (state->aes_key_loaded[slot] != 1) {
        return 0;
    }
    const unsigned int required_segments = algid == 0x89 ? 2U : (algid == 0x83 ? 3U : 4U);
    if (state->aes_key_segments[slot] < required_segments) {
        return 0;
    }
    return state->keyloader != 1
           || keyring_aes_segments_complete(state, p25_crypto_slot_keyid(state, slot), required_segments);
}

typedef struct {
    int algid;
    int keyid;
    uint64_t mi;
    dsd_p25_crypto_state state;
} p25_crypto_snapshot;

/* One crypto observation being resolved: the ALG/KID/MI the air carried for the slot's call and its talkgroup. */
typedef struct {
    dsd_p25_crypto_phase phase;
    int slot;
    int algid;
    int keyid;
    uint64_t mi;
    int talkgroup;
} p25_crypto_observation;

static int
p25_crypto_resolve_inputs_valid(const dsd_state* state, dsd_p25_crypto_phase phase, int slot) {
    return state && p25_crypto_slot_valid(slot) && (phase == DSD_P25_CRYPTO_PHASE1 || phase == DSD_P25_CRYPTO_PHASE2);
}

static p25_crypto_snapshot
p25_crypto_capture_snapshot(const dsd_state* state, int slot) {
    p25_crypto_snapshot snapshot = {
        .algid = p25_crypto_slot_algid(state, slot),
        .keyid = p25_crypto_slot_keyid(state, slot),
        .mi = p25_crypto_slot_mi(state, slot),
        .state = state->p25_crypto_state[slot],
    };
    return snapshot;
}

static void
p25_crypto_p1_clear_conflict(dsd_state* state) {
    if (state) {
        DSD_MEMSET(&state->p25_p1_crypto_conflict, 0, sizeof(state->p25_p1_crypto_conflict));
    }
}

static int
p25_crypto_p1_has_explicit_clear_service(const dsd_state* state) {
    dsd_call_snapshot call;
    return state && dsd_call_state_get(state, 0U, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE
           && DSD_SYNC_IS_P25P1(call.protocol) && call.has_service_metadata != 0U
           && (call.service_options & 0x40U) == 0;
}

static int
p25_crypto_p1_conflict_matches(const dsd_state* state, int algid, int keyid) {
    return state && state->p25_p1_crypto_conflict.active && state->p25_p1_crypto_conflict.algid == (uint8_t)algid
           && state->p25_p1_crypto_conflict.keyid == (uint16_t)keyid;
}

static void
p25_crypto_p1_arm_conflict(dsd_state* state, int algid, int keyid) {
    if (!state) {
        return;
    }
    state->p25_p1_crypto_conflict.active = 1U;
    state->p25_p1_crypto_conflict.algid = (uint8_t)algid;
    state->p25_p1_crypto_conflict.keyid = (uint16_t)keyid;
}

static int
p25_crypto_p1_reconcile_clear_conflict(dsd_state* state, int algid, int keyid) {
    if (algid == 0x80 || state->p25_p1_identity_pending || !p25_crypto_p1_has_explicit_clear_service(state)
        || p25_crypto_p1_conflict_matches(state, algid, keyid)) {
        // A matching resolver observation corroborates the tuple. Clear
        // metadata and non-conflicting service contexts also retire it.
        p25_crypto_p1_clear_conflict(state);
        return 0;
    }

    p25_crypto_p1_arm_conflict(state, algid, keyid);
    return 1;
}

static void
p25_crypto_p2_clear_conflict(dsd_state* state, int slot) {
    if (state && p25_crypto_slot_valid(slot)) {
        DSD_MEMSET(&state->p25_p2_crypto_conflict[slot], 0, sizeof(state->p25_p2_crypto_conflict[slot]));
    }
}

static int
p25_crypto_p2_has_explicit_clear_service(const dsd_state* state, int slot) {
    dsd_call_snapshot call;
    return state && dsd_call_state_get(state, (uint8_t)slot, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE
           && DSD_SYNC_IS_P25P2(call.protocol) && call.has_service_metadata != 0U
           && (call.service_options & 0x40U) == 0;
}

static int
p25_crypto_p2_conflict_matches(const dsd_state* state, int slot, int algid, int keyid) {
    return state && state->p25_p2_crypto_conflict[slot].active
           && state->p25_p2_crypto_conflict[slot].algid == (uint8_t)algid
           && state->p25_p2_crypto_conflict[slot].keyid == (uint16_t)keyid;
}

// Whether a Phase 2 tuple that would classify BLOCKED must wait for a repeat.
// A single FEC-accepted ESS can still carry an undetected corruption, and a
// blocked classification ends the call and releases the channel under
// encryption lockout. When the call's own service context says clear, one
// contradicting tuple is quarantined until another FEC-accepted ESS repeats
// the same ALGID and KID (mirroring the Phase 1 clear-conflict rule).
static int
p25_crypto_p2_reconcile_clear_conflict(dsd_state* state, int slot, int algid, int keyid) {
    if (p25_crypto_p2_conflict_matches(state, slot, algid, keyid)) {
        // A matching second observation corroborates the tuple.
        p25_crypto_p2_clear_conflict(state, slot);
        return 0;
    }
    if (!p25_crypto_p2_has_explicit_clear_service(state, slot)) {
        p25_crypto_p2_clear_conflict(state, slot);
        return 0;
    }
    state->p25_p2_crypto_conflict[slot].active = 1U;
    state->p25_p2_crypto_conflict[slot].algid = (uint8_t)algid;
    state->p25_p2_crypto_conflict[slot].keyid = (uint16_t)keyid;
    return 1;
}

static dsd_p25_crypto_state
p25_crypto_resolve_algid_zero(dsd_state* state, int slot) {
    const dsd_p25_crypto_state current = state->p25_crypto_state[slot];
    if (current == DSD_P25_CRYPTO_UNKNOWN || current == DSD_P25_CRYPTO_ENCRYPTED_PENDING
        || current == DSD_P25_CRYPTO_BLOCKED) {
        p25_crypto_mark_encrypted_pending(state, slot);
    }
    return state->p25_crypto_state[slot];
}

static dsd_p25_crypto_state
p25_crypto_classify_metadata(const dsd_state* state, dsd_p25_crypto_phase phase, int slot, int algid) {
    if (algid == 0x80) {
        return DSD_P25_CRYPTO_CLEAR;
    }
    return p25_crypto_has_complete_key(state, phase, slot, algid) ? DSD_P25_CRYPTO_DECRYPTABLE : DSD_P25_CRYPTO_BLOCKED;
}

// The ENC event is edge-triggered on the classification transition. A Phase 2
// ESS repeats every superframe, and each FEC-accepted repeat of a BLOCKED slot
// used to re-run the full lockout action (~3 Hz for the life of the
// transmission): re-ending the canonical call, clearing the slot's burst hint,
// and revisiting stay-or-release inside the companion conversation's talker
// gaps. Under lockout the repeat carries no new information — MAC_END/MAC_IDLE
// reset the slot's classification, so every transmission's first BLOCKED
// resolve is a transition — but it is the liveness proof that the locked-out
// call still occupies the slot, which the release-hold heuristics consume as a
// suppression stamp. Hand repeats to that lightweight note instead; the
// hangtime tick owns releasing an emptied channel once the stamps age out.
// Phase 1 keeps per-repeat emission: its identity-pending lockout defers
// inside the handler and relies on a later repeat to fire once the identity
// resolves. Follow mode (and non-trunked runs) also keep it, because the
// repeat re-publishes crypto metadata and refreshes the audio gate for calls
// that stay tuned.
//
// The repeat identity is deliberately ALG/KID only, not the talkgroup: a
// target change with no observed MAC boundary is swallowed as a repeat, but
// the audio stays gated either way, and the next MAC_END/MAC_IDLE resets the
// classification so the new target's transition fires then. This layer also
// cannot see whether the trunk SM is actually tuned; when trunking is enabled
// but the SM is not on a voice channel, repeats used to take the handler's
// precheck path and re-publish crypto metadata each superframe. Swallowing
// them there too is accepted: the transition still publishes once per
// transmission and dsd_event_sync_slot() runs per timeslot regardless.
static int
p25_crypto_p2_lockout_repeat(const dsd_opts* opts, dsd_p25_crypto_phase phase, const p25_crypto_snapshot* previous,
                             dsd_p25_crypto_state resolved, int key_identity_changed) {
    if (phase != DSD_P25_CRYPTO_PHASE2 || resolved != DSD_P25_CRYPTO_BLOCKED
        || previous->state != DSD_P25_CRYPTO_BLOCKED || key_identity_changed) {
        return 0;
    }
    return opts->trunk_tune_enc_calls == 0 && opts->trunk_enable == 1;
}

static void
p25_crypto_emit_enc_or_note(dsd_opts* opts, dsd_state* state, dsd_p25_crypto_phase phase, int slot, int algid,
                            int keyid, int talkgroup, const p25_crypto_snapshot* previous,
                            dsd_p25_crypto_state resolved, int key_identity_changed) {
    if (p25_crypto_p2_lockout_repeat(opts, phase, previous, resolved, key_identity_changed)) {
        p25_sm_note_enc_suppressed(opts, state, slot);
        return;
    }
    p25_sm_emit_enc(opts, state, slot, algid, keyid, talkgroup);
}

static void
p25_crypto_apply_resolution(dsd_opts* opts, dsd_state* state, const p25_crypto_observation* obs,
                            const p25_crypto_snapshot* previous, dsd_p25_crypto_state resolved, uint8_t received,
                            uint8_t evidence) {
    const dsd_p25_crypto_phase phase = obs->phase;
    const int slot = obs->slot;
    const int algid = obs->algid;
    const int keyid = obs->keyid;
    const int key_identity_changed = previous->algid != algid || previous->keyid != keyid;
    const int state_changed = previous->state != resolved;
    const int purge_audio = state_changed || (previous->state == DSD_P25_CRYPTO_DECRYPTABLE && key_identity_changed);
    // Phase 2 MI-only ESS updates resolve before the final two 2V frames and
    // are reset by the frame decoder afterward. Identity changes are staged
    // by that decoder until the boundary audio has drained.
    const int reset_stream =
        state_changed || key_identity_changed || (phase == DSD_P25_CRYPTO_PHASE1 && previous->mi != obs->mi);

    if (purge_audio) {
        dsd_mbe_purge_slot_audio(state, slot);
    }
    if (reset_stream) {
        p25_crypto_reset_stream_state(state, phase, slot);
    }
    const int began_phase1_call = phase == DSD_P25_CRYPTO_PHASE1 ? p25_crypto_ensure_phase1_call(opts, state) : 0;
    p25_crypto_set_state(state, slot, resolved);
    p25_crypto_publish_canonical(opts, state, slot, received, 1, evidence);
    // A crypto-only update of the slot's call (an LDU2 or ESS, or the MAC_PTT that published its identity first).
    dsd_signal_search_note_call(state, (uint8_t)slot);
    if (began_phase1_call && opts) {
        dsd_p25_sm_logf(opts, "event=canonical_epoch_begin path=p1-crypto slot=%d algid=0x%02X keyid=0x%04X", slot,
                        algid, keyid);
        dsd_event_sync_slot(opts, state, (uint8_t)slot);
    }

    if ((resolved == DSD_P25_CRYPTO_DECRYPTABLE || resolved == DSD_P25_CRYPTO_BLOCKED) && opts) {
        p25_crypto_emit_enc_or_note(opts, state, phase, slot, algid, keyid, obs->talkgroup, previous, resolved,
                                    key_identity_changed);
    }
}

void
p25_crypto_begin_voice_call(dsd_state* state, dsd_p25_crypto_phase phase, int slot, int svc_bits, int force_clear) {
    if (!state || !p25_crypto_slot_valid(slot) || (phase != DSD_P25_CRYPTO_PHASE1 && phase != DSD_P25_CRYPTO_PHASE2)) {
        return;
    }
    // The conflict record is Phase 1-only. A new call in either phase must not
    // inherit it from a retained carrier or a missed terminator.
    p25_crypto_p1_clear_conflict(state);
    if (phase == DSD_P25_CRYPTO_PHASE1) {
        slot = 0;
        p25_crypto_clear_phase1_lockout_epoch(state);
        state->p25_p1_hdu_crypto_fresh = 0;
        state->dmr_so = svc_bits >= 0 ? (unsigned int)svc_bits : 0U;
    }

    DSD_MEMSET(&state->p25_p2_rekey[slot], 0, sizeof(state->p25_p2_rekey[slot]));
    p25_crypto_p2_clear_conflict(state, slot);
    dsd_mbe_purge_slot_audio(state, slot);
    p25_crypto_store_metadata(state, slot, 0, 0, 0ULL);
    p25_crypto_reset_stream_state(state, phase, slot);

    const int service_options_clear = svc_bits >= 0 && (svc_bits & 0x40) == 0;
    p25_crypto_set_state(
        state, slot, (force_clear || service_options_clear) ? DSD_P25_CRYPTO_CLEAR : DSD_P25_CRYPTO_ENCRYPTED_PENDING);
    p25_crypto_publish_canonical(NULL, state, slot, 0U, 1, (uint8_t)DSD_CALL_KID_EVIDENCE_NONE);
    state->p25_p2_audio_allowed[slot] = 0;
}

void
p25_crypto_mark_encrypted_pending(dsd_state* state, int slot) {
    if (!state || !p25_crypto_slot_valid(slot)) {
        return;
    }

    dsd_p25_crypto_state current = state->p25_crypto_state[slot];
    if (current == DSD_P25_CRYPTO_ENCRYPTED_PENDING || current == DSD_P25_CRYPTO_BLOCKED) {
        p25_crypto_set_state(state, slot, current);
        return;
    }
    if (current == DSD_P25_CRYPTO_DECRYPTABLE) {
        return;
    }

    p25_crypto_set_state(state, slot, DSD_P25_CRYPTO_ENCRYPTED_PENDING);
    p25_crypto_publish_canonical(NULL, state, slot, 0U, 0, (uint8_t)DSD_CALL_KID_EVIDENCE_NONE);
    dsd_mbe_purge_slot_audio(state, slot);
}

int
p25_crypto_p1_defer_clear_conflict(dsd_state* state, int svc_bits) {
    if (!state || svc_bits < 0 || (svc_bits & 0x40) != 0 || state->payload_algid == 0 || state->payload_algid == 0x80) {
        return 0;
    }

    p25_crypto_p1_arm_conflict(state, state->payload_algid, state->payload_keyid);
    p25_crypto_set_state(state, 0, DSD_P25_CRYPTO_ENCRYPTED_PENDING);
    p25_crypto_publish_canonical(NULL, state, 0, 0U, 0, (uint8_t)DSD_CALL_KID_EVIDENCE_NONE);
    dsd_mbe_purge_slot_audio(state, 0);
    return 1;
}

static dsd_p25_crypto_state
p25_crypto_p2_apply_blocked_quarantine(dsd_state* state, int slot, int algid, int keyid, dsd_p25_crypto_state resolved,
                                       int* deferred) {
    if (resolved == DSD_P25_CRYPTO_BLOCKED) {
        if (p25_crypto_p2_reconcile_clear_conflict(state, slot, algid, keyid)) {
            *deferred = 1;
            return DSD_P25_CRYPTO_ENCRYPTED_PENDING;
        }
        return resolved;
    }
    p25_crypto_p2_clear_conflict(state, slot);
    return resolved;
}

static void
p25_crypto_emit_deferred_pending(dsd_opts* opts, dsd_state* state, int slot, const p25_crypto_snapshot* previous) {
    if (!opts) {
        return;
    }
    if (previous->state == DSD_P25_CRYPTO_ENCRYPTED_PENDING) {
        p25_sm_emit_crypto_pending(opts, state, slot);
    } else {
        p25_sm_emit_crypto_pending_epoch(opts, state, slot);
    }
}

/* Classify @p obs, whose metadata is already stored: *deferred is set when a clear-conflict quarantine holds it
   pending. */
static dsd_p25_crypto_state
p25_crypto_classify_observation(dsd_opts* opts, dsd_state* state, const p25_crypto_observation* obs, int* deferred) {
    *deferred = 0;
    if (obs->phase == DSD_P25_CRYPTO_PHASE1) {
        *deferred = p25_crypto_p1_reconcile_clear_conflict(state, obs->algid, obs->keyid);
    }

    if (!*deferred && obs->algid != 0x80 && state->keyloader == 1) {
        keyring_activate_slot(opts, state, obs->slot);
    }

    dsd_p25_crypto_state resolved = *deferred ? DSD_P25_CRYPTO_ENCRYPTED_PENDING
                                              : p25_crypto_classify_metadata(state, obs->phase, obs->slot, obs->algid);
    if (obs->phase == DSD_P25_CRYPTO_PHASE2) {
        resolved = p25_crypto_p2_apply_blocked_quarantine(state, obs->slot, obs->algid, obs->keyid, resolved, deferred);
    }
    return resolved;
}

dsd_p25_crypto_state
p25_crypto_resolve(dsd_opts* opts, dsd_state* state, dsd_p25_crypto_phase phase, int slot, int algid, int keyid,
                   uint64_t mi, int talkgroup) {
    return p25_crypto_resolve_checked(opts, state, phase, slot, algid, keyid, mi, talkgroup, 1);
}

dsd_p25_crypto_state
p25_crypto_resolve_checked(dsd_opts* opts, dsd_state* state, dsd_p25_crypto_phase phase, int slot, int algid, int keyid,
                           uint64_t mi, int talkgroup, int checked) {
    if (!p25_crypto_resolve_inputs_valid(state, phase, slot)) {
        return DSD_P25_CRYPTO_UNKNOWN;
    }
    slot = phase == DSD_P25_CRYPTO_PHASE1 ? 0 : slot;

    if (phase == DSD_P25_CRYPTO_PHASE2 || state->p25_p1_identity_pending) {
        // Phase 2 cannot inherit a Phase 1-only quarantine. Likewise, a new
        // retained-carrier Phase 1 transmission must wait for its own LCW to
        // decide whether this observation is contradictory.
        p25_crypto_p1_clear_conflict(state);
    }

    if (algid == 0) {
        return p25_crypto_resolve_algid_zero(state, slot);
    }
    if (phase == DSD_P25_CRYPTO_PHASE2) {
        DSD_MEMSET(&state->p25_p2_rekey[slot], 0, sizeof(state->p25_p2_rekey[slot]));
    }

    const p25_crypto_snapshot previous = p25_crypto_capture_snapshot(state, slot);
    p25_crypto_store_metadata(state, slot, algid, keyid, mi);

    int deferred = 0;
    const p25_crypto_observation obs = {
        .phase = phase, .slot = slot, .algid = algid, .keyid = keyid, .mi = mi, .talkgroup = talkgroup};
    const dsd_p25_crypto_state resolved = p25_crypto_classify_observation(opts, state, &obs, &deferred);
    // A tuple is received only when its own check verified it (an HDU/LDU2 RS decode, a MAC_PTT CRC, an ESS RS decode
    // that needed no soft erasures) and no clear-conflict quarantine deferred it.
    const uint8_t received = (deferred || !checked) ? 0U : (uint8_t)(DSD_CALL_CRYPTO_RX_ALG | DSD_CALL_CRYPTO_RX_KID);
    // The call's key ID evidence (issue #995): the received rule above names RECEIVED; an accepted tuple its own check
    // did not verify names UNCHECKED; a clear tuple (ALG ID 0x80, TIA-102.AAAD §4.4: KID $0000 is then the clear-traffic
    // default, no key) withdraws any; a quarantine-deferred tuple names none.
    uint8_t evidence = (uint8_t)DSD_CALL_KID_EVIDENCE_NONE;
    if (!deferred && algid == 0x80) {
        evidence = (uint8_t)DSD_CALL_KID_EVIDENCE_WITHDRAWN;
    } else if (!deferred && !checked) {
        evidence = (uint8_t)DSD_CALL_KID_EVIDENCE_UNCHECKED;
    }
    p25_crypto_apply_resolution(opts, state, &obs, &previous, resolved, received, evidence);
    if (deferred) {
        p25_crypto_emit_deferred_pending(opts, state, slot, &previous);
    }
    return resolved;
}

void
p25_crypto_expire_pending(dsd_state* state, int slot) {
    if (!state || !p25_crypto_slot_valid(slot) || state->p25_crypto_state[slot] != DSD_P25_CRYPTO_ENCRYPTED_PENDING) {
        return;
    }
    // No FEC-accepted ESS arrived inside the classification window. That is
    // absence of evidence, not an encryption verdict: publishing BLOCKED here
    // surfaced clear calls in signal fades as "Encrypted" and primed the
    // downstream lockout paths with a classification nothing ever observed.
    p25_crypto_p2_clear_conflict(state, slot);
    p25_crypto_set_state(state, slot, DSD_P25_CRYPTO_UNKNOWN);
    p25_crypto_publish_canonical(NULL, state, slot, 0U, 0, (uint8_t)DSD_CALL_KID_EVIDENCE_NONE);
    dsd_mbe_purge_slot_audio(state, slot);
}
