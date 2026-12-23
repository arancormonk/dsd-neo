// SPDX-License-Identifier: ISC
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief DMR talkgroup -> key ID override map (--dmr-tg-key-csv).
 *
 * Policy only: which key ID a DMR call should decrypt with, and the once-per-call operator
 * notices. Key material itself is read through the keyring.c predicates, so this file never
 * touches rkey_array directly and classification and activation cannot disagree.
 */

#include <dsd-neo/core/bit_packing.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/dmr_key_map.h>
#include <dsd-neo/core/key_material.h>
#include <dsd-neo/core/key_presence.h>
#include <dsd-neo/core/keyring.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/core/synctype_ids.h>
#include <stdint.h>
#include <stdio.h>

void
keyring_dmr_tg_map_reset(dsd_state* state) {
    if (!state) {
        return;
    }
    DSD_MEMSET(state->dmr_tg_key_map_tg, 0, sizeof(state->dmr_tg_key_map_tg));
    DSD_MEMSET(state->dmr_tg_key_map_kid, 0, sizeof(state->dmr_tg_key_map_kid));
    state->dmr_tg_key_map_count = 0;
    state->dmr_tg_key_note_epoch[0] = state->dmr_tg_key_note_epoch[1] = 0U;
    state->dmr_tg_key_skip_epoch[0] = state->dmr_tg_key_skip_epoch[1] = 0U;
}

int
keyring_dmr_tg_map_kid(const dsd_state* state, uint32_t tg, uint8_t* out_kid) {
    if (!state || !out_kid || tg == 0U) {
        return 0;
    }
    int count = state->dmr_tg_key_map_count;
    if (count > DSD_DMR_TG_KEY_MAP_MAX) {
        count = DSD_DMR_TG_KEY_MAP_MAX;
    }
    for (int i = 0; i < count; i++) {
        if (state->dmr_tg_key_map_tg[i] == tg) {
            *out_kid = state->dmr_tg_key_map_kid[i];
            return 1;
        }
    }
    return 0;
}

int
keyring_dmr_effective_kid(const dsd_state* state, uint32_t target, int target_is_group, dsd_key_material_need need,
                          int signaled_kid, int* out_mapped) {
    if (out_mapped != NULL) {
        *out_mapped = 0;
    }
    // Width guard, owned here so every caller gets it: the map replaces DMR's byte-wide key id
    // and nothing else. payload_keyid is shared across protocols and P25 writes a full 16-bit KID
    // into it (p25_crypto.c activates that directly), so a wider signaled id is handed back
    // untouched rather than compared -- or, worse, narrowed and activated -- as its low byte.
    if (signaled_kid < 0 || signaled_kid > 0xFF) {
        return signaled_kid;
    }
    if (state == NULL || !target_is_group || state->keyloader != 1 || state->dmr_tg_key_map_count <= 0) {
        return signaled_kid;
    }

    uint8_t kid = 0U;
    if (!keyring_dmr_tg_map_kid(state, target, &kid)) {
        return signaled_kid;
    }
    if (!keyring_kid_satisfies_need(state, (int)kid, need)) {
        // Explicit intent still loses to reality here: see the header comment.
        return signaled_kid;
    }

    if (out_mapped != NULL) {
        *out_mapped = 1;
    }
    return (int)kid;
}

// True when the slot's snapshot describes a live DMR group call whose talkgroup may be looked up.
// Three of these are load-bearing, not defensive: dsd_call_state_get() reports success for any
// non-zero epoch and dsd_call_state_end_ex() clears only the phase, so an ENDED epoch still carries
// the previous transmission's talkgroup; a private call puts the destination RADIO ID in
// ota_target_id, and DMR radio ids share the talkgroup's 24-bit space, so an unchecked match would
// key a unit call off a colliding row; and the protocol check keeps a resident non-DMR call from
// steering this DMR-only map when lastsynctype is the only thing still reading DMR.
//
// DSD_SYNC_NONE is admitted rather than rejected because it reads "protocol not observed yet",
// not "some other protocol". The voice path cannot arrive here with it: dsd_mbe.c's
// mark_vocoder_call_media_protocol_compatible() rejects DSD_SYNC_NONE before the snapshot is
// taken. The PI path is DMR-only by construction. So on both callers an unobserved protocol is
// a DMR call, and rejecting it would only drop the map on the first burst of one.
//
// The ACTIVE test bounds staleness rather than eliminating it. A transmission that ends without a
// decodable terminator leaves its epoch ACTIVE, so the next transmission's first voice frames
// resolve against the previous talkgroup. Nothing can signal that until the new voice LC opens an
// epoch -- there is no freshness signal to read, and every consumer of the canonical snapshot has
// the same exposure. It self-heals: keyring_activate_slot_with_kid() runs every frame, so the
// first frame after the new LC installs the right key. Pinned by
// test_stale_active_epoch_self_heals_on_the_next_lc().
static int
keyring_dmr_tg_map_call_is_mappable(const dsd_call_snapshot* call) {
    return call->phase == DSD_CALL_PHASE_ACTIVE && call->kind == DSD_CALL_KIND_GROUP_VOICE
           && (call->protocol == DSD_SYNC_NONE || DSD_SYNC_IS_DMR(call->protocol)) && call->ota_target_id != 0U
           && call->ota_target_id <= UINT32_MAX;
}

int
keyring_dmr_kid_for_call(const dsd_state* state, const dsd_call_snapshot* call, dsd_key_material_need need,
                         int signaled_kid, int* out_mapped) {
    if (out_mapped != NULL) {
        *out_mapped = 0;
    }
    if (call == NULL || !keyring_dmr_tg_map_call_is_mappable(call)) {
        return signaled_kid;
    }
    return keyring_dmr_effective_kid(state, (uint32_t)call->ota_target_id, 1, need, signaled_kid, out_mapped);
}

// One notice per call epoch, not one per voice frame. dsd_call_state_get() only reports a hit for
// a non-zero epoch, so epoch 0 is the "never announced" sentinel and needs no valid flag. The
// caller passes which latch to stamp: the applied and skipped notices report opposite outcomes,
// so sharing one let whichever fired first silence the other for the rest of the epoch.
static int
keyring_dmr_tg_map_note_should_print(uint64_t* latch, uint64_t epoch) {
    if (*latch == epoch) {
        return 0;
    }
    *latch = epoch;
    return 1;
}

static void
keyring_dmr_tg_map_note(dsd_state* state, int slot, uint64_t epoch, uint32_t tg, int kid) {
    if (!keyring_dmr_tg_map_note_should_print(&state->dmr_tg_key_note_epoch[slot], epoch)) {
        return;
    }
    DSD_FPRINTF(stderr, "\n Slot %d DMR TG Key Map: TG %u -> Key ID: %02X;", slot + 1, tg, kid);
}

static const char*
keyring_need_label(dsd_key_material_need need) {
    switch (need) {
        case DSD_KEY_NEED_SCALAR: return "scalar";
        case DSD_KEY_NEED_AES_2: return "16-byte AES";
        case DSD_KEY_NEED_AES_3: return "24-byte TDEA";
        case DSD_KEY_NEED_AES_4: return "32-byte AES";
        case DSD_KEY_NEED_QUARTET: return "Kirisun quartet";
        case DSD_KEY_NEED_NONE: break;
    }
    return NULL;
}

// Announced when a row matched but resolved to nothing, so a CSV typo is visible rather than
// looking like the map simply did not cover the talkgroup. Silent for DSD_KEY_NEED_NONE: there the
// row was never eligible because the ALG selects no keyring material at all, so reporting a
// missing key would point the operator at the wrong thing.
static void
keyring_dmr_tg_map_note_skipped(dsd_state* state, int slot, uint64_t epoch, uint32_t tg, uint8_t mapped_kid,
                                dsd_key_material_need need, int signaled_kid) {
    const char* label = keyring_need_label(need);
    if (label == NULL) {
        return;
    }
    if (!keyring_dmr_tg_map_note_should_print(&state->dmr_tg_key_skip_epoch[slot], epoch)) {
        return;
    }
    DSD_FPRINTF(stderr, "\n Slot %d DMR TG Key Map: TG %u -> Key ID: %02X has no %s key; using signaled Key ID: %02X;",
                slot + 1, tg, mapped_kid, label, signaled_kid);
}

// Why a matched row was not applied: the mapped ID holds a key of another kind than the ALG needs (incompatible), or
// holds none (missing). Every key stored at an ID -- scalar, AES, the Kirisun quartet -- occupies the ID's own cell, so
// the ID holds a key exactly when that cell is present (keyring_kid_scalar_present()). Its AES cells at +0x101/+0x201/
// +0x301 alone are other IDs' keys aliased onto them, never this ID's.
static int
keyring_unapplied_row_fallback(const dsd_state* state, uint8_t mapped_kid) {
    return keyring_kid_scalar_present(state, mapped_kid) ? DSD_CALL_KEY_FALLBACK_MAPPED_INCOMPATIBLE
                                                         : DSD_CALL_KEY_FALLBACK_MAPPED_MISSING;
}

static void
keyring_note_selection(dsd_state* state, int slot, const dsd_call_snapshot* call, dsd_key_material_need need,
                       int signaled_kid, int kid, int mapped) {
    uint8_t mapped_kid = 0;
    int fallback = need == DSD_KEY_NEED_NONE ? DSD_CALL_KEY_FALLBACK_UNKNOWN_ALGORITHM : DSD_CALL_KEY_FALLBACK_NONE;
    if (!mapped && keyring_dmr_tg_map_call_is_mappable(call)
        && keyring_dmr_tg_map_kid(state, (uint32_t)call->ota_target_id, &mapped_kid) && need != DSD_KEY_NEED_NONE) {
        fallback = keyring_unapplied_row_fallback(state, mapped_kid);
    }
    // The resolution is for the slot's working ALG ID; the store records the call's (dsd_call_snapshot::algid) beside it.
    // Where they differ (a packet's identifiers between voice superframes, issue #995) the choice is not one for the
    // call's algorithm, and recording it would join one cipher's availability to the other's identifier.
    const int working_algid = slot == 0 ? state->payload_algid : state->payload_algidR;
    if (state->keyloader == 1 && call->phase == DSD_CALL_PHASE_ACTIVE && working_algid == (int)call->algid) {
        (void)dsd_call_state_note_key_selection(
            state, (uint8_t)slot, DSD_SYNC_DMR_BS_VOICE_POS, call->epoch,
            mapped ? DSD_CALL_KEY_TALKGROUP : DSD_CALL_KEY_SIGNALED, signaled_kid, kid,
            need == DSD_KEY_NEED_NONE ? -1 : keyring_kid_satisfies_need(state, kid, need), fallback);
    }
}

int
keyring_dmr_slot_kid_for_call(dsd_state* state, int slot, const dsd_call_snapshot* call, dsd_key_material_need need,
                              int signaled_kid) {
    // call == NULL is a live input, not a defensive one: mbe_prepare_frame_state() passes NULL
    // whenever dsd_call_state_get() reports no snapshot for the slot. Rejecting it here rather
    // than mid-function is what lets both call-> dereferences below stand unguarded -- the mapped
    // branch could rely on mapped == 1 implying non-NULL, but the unmapped branch cannot.
    if (state == NULL || call == NULL || slot < 0 || slot > 1) {
        return signaled_kid;
    }

    int mapped = 0;
    const int kid = keyring_dmr_kid_for_call(state, call, need, signaled_kid, &mapped);
    keyring_note_selection(state, slot, call, need, signaled_kid, kid, mapped);

    if (mapped) {
        keyring_dmr_tg_map_note(state, slot, call->epoch, (uint32_t)call->ota_target_id, kid);
        return kid;
    }

    // Distinguish "no row for this talkgroup" from "row present, nothing imported behind it". A
    // signaled id the width guard refused is neither: the map was never in play for it.
    uint8_t row_kid = 0U;
    if (signaled_kid >= 0 && signaled_kid <= 0xFF && keyring_dmr_tg_map_call_is_mappable(call) && state->keyloader == 1
        && keyring_dmr_tg_map_kid(state, (uint32_t)call->ota_target_id, &row_kid)) {
        keyring_dmr_tg_map_note_skipped(state, slot, call->epoch, (uint32_t)call->ota_target_id, row_kid, need,
                                        signaled_kid);
    }
    return signaled_kid;
}

uint32_t
keyring_dmr_tg_key_cell(uint32_t tg) {
    uint32_t hash = tg & 0xFFFFFF;
    if (hash <= 0xFFFF) {
        return hash;
    }

    uint8_t hash_bits[24];
    DSD_MEMSET(hash_bits, 0, sizeof(hash_bits));
    for (int i = 0; i < 24; i++) {
        hash_bits[i] = ((hash << i) & 0x800000) >> 23;
    }
    hash = dsd_crc_ccitt16_bits(hash_bits, 24U);
    return hash & 0xFFFF;
}

/* The Basic Privacy and Hytera working key: K, K1..K4 and H, then basic_key_present and hytera_key_segments. */
static void
keyring_dmr_working_key_get(const dsd_state* state, unsigned long long int words[6], uint8_t flags[2]) {
    words[0] = state->K;
    words[1] = state->K1;
    words[2] = state->K2;
    words[3] = state->K3;
    words[4] = state->K4;
    words[5] = state->H;
    flags[0] = state->basic_key_present;
    flags[1] = state->hytera_key_segments;
}

static void
keyring_dmr_working_key_set(dsd_state* state, const unsigned long long int words[6], const uint8_t flags[2]) {
    state->K = words[0];
    state->K1 = words[1];
    state->K2 = words[2];
    state->K3 = words[3];
    state->K4 = words[4];
    state->H = words[5];
    state->basic_key_present = flags[0];
    state->hytera_key_segments = flags[1];
}

/* The talkgroup a frame of slot @p slot's call on @p tg keys from, into @p source: its own, or for a call no LC has
   named yet the one the slot's call last keyed from (talkgroup 0's own cell when it keyed from none, as an unnamed
   call always has). Returns 0 when that talkgroup has no key. */
static int
keyring_dmr_tg_autoload_source(const dsd_state* state, uint8_t slot, uint32_t tg, uint32_t* source) {
    *source = tg != 0U ? tg : state->dmr_tg_autoload.slot_tg[slot & 1U];
    return keyring_kid_scalar_present(state, (int)keyring_dmr_tg_key_cell(*source)); // an imported zero is a key too
}

/* The working key the keyring's key for talkgroup @p source makes. */
static void
keyring_dmr_tg_autoload_key_of(const dsd_state* state, uint32_t source, unsigned long long int words[6],
                               uint8_t flags[2]) {
    const unsigned long long int value = state->rkey_array[keyring_dmr_tg_key_cell(source)];
    words[0] = value & 0xFF;         // doesn't exceed 255
    words[1] = value & 0xFFFFFFFFFF; // doesn't exceed the 40-bit limit
    words[2] = words[3] = words[4] = 0ULL;
    words[5] = words[1];
    flags[0] = 1U;
    flags[1] = 1U;
}

int
keyring_dmr_tg_autoload_apply(dsd_state* state, uint8_t slot, uint32_t tg, uint32_t* keyed_from) {
    if (state == NULL || keyed_from == NULL) {
        return 0;
    }
    const uint8_t idx = slot & 1U;
    uint32_t source = 0U;
    const int found = keyring_dmr_tg_autoload_source(state, idx, tg, &source);
    const int holds = dsd_dmr_tg_autoload_holds(state);
    *keyed_from = source;
    if (!found) {
        keyring_dmr_tg_autoload_forget_slot(state, idx);
        // The key it replaced comes back while its key is the working key, and its copies of both are wiped: its
        // ownership ends here, and nothing later (a cleared keyring disarms the no-carrier unload) would wipe them.
        if (state->dmr_tg_autoload.active) {
            dsd_dmr_tg_autoload_hand_back(state);
        }
        return 0;
    }
    state->dmr_tg_autoload.slot_tg[idx] = source;
    if (!holds) {
        keyring_dmr_working_key_get(state, state->dmr_tg_autoload.baseline, state->dmr_tg_autoload.baseline_flags);
    }
    keyring_dmr_tg_autoload_key_of(state, source, state->dmr_tg_autoload.installed,
                                   state->dmr_tg_autoload.installed_flags);
    keyring_dmr_working_key_set(state, state->dmr_tg_autoload.installed, state->dmr_tg_autoload.installed_flags);
    DSD_MEMCPY(state->dmr_tg_autoload.slot_key[idx], state->dmr_tg_autoload.installed,
               sizeof(state->dmr_tg_autoload.slot_key[idx]));
    DSD_MEMCPY(state->dmr_tg_autoload.slot_key_flags[idx], state->dmr_tg_autoload.installed_flags,
               sizeof(state->dmr_tg_autoload.slot_key_flags[idx]));
    state->dmr_tg_autoload.active = 1U;
    return 1;
}

void
keyring_dmr_tg_autoload_preview(const dsd_state* state, uint8_t slot, uint32_t tg, unsigned long long int words[6],
                                uint8_t flags[2]) {
    if (state == NULL) {
        dsd_dmr_key_copy_none(words, flags);
        return;
    }
    uint32_t source = 0U;
    if (keyring_dmr_tg_autoload_source(state, slot & 1U, tg, &source)) {
        keyring_dmr_tg_autoload_key_of(state, source, words, flags);
    } else if (dsd_dmr_tg_autoload_holds(state)) {
        DSD_MEMCPY(words, state->dmr_tg_autoload.baseline, sizeof(state->dmr_tg_autoload.baseline));
        DSD_MEMCPY(flags, state->dmr_tg_autoload.baseline_flags, sizeof(state->dmr_tg_autoload.baseline_flags));
    } else {
        keyring_dmr_working_key_get(state, words, flags);
    }
}

unsigned long long int
keyring_dmr_tg_autoload_basic_key(const dsd_state* state, uint8_t slot, uint32_t tg) {
    if (state == NULL) {
        return 0ULL;
    }
    uint32_t source = 0U;
    if (keyring_dmr_tg_autoload_source(state, slot & 1U, tg, &source)) {
        return state->rkey_array[keyring_dmr_tg_key_cell(source)] & 0xFF; // as keyring_dmr_tg_autoload_key_of()
    }
    return dsd_dmr_tg_autoload_holds(state) ? state->dmr_tg_autoload.baseline[0] : state->K;
}

int
keyring_dmr_tg_autoload_key_present(const dsd_state* state, uint8_t slot, uint32_t tg) {
    if (state == NULL) {
        return 0;
    }
    unsigned long long int words[6];
    uint8_t flags[2];
    keyring_dmr_tg_autoload_preview(state, slot, tg, words, flags);
    // dsd_key_basic_present() and dsd_key_hytera_present() of that working key.
    const int present = flags[0] != 0U || words[0] != 0ULL || dsd_key_hytera_words_present(words[1], flags[1]);
    DSD_SECURE_ZERO(words, sizeof(words));
    DSD_SECURE_ZERO(flags, sizeof(flags));
    return present;
}

void
keyring_dmr_tg_autoload_forget_slot(dsd_state* state, uint8_t slot) {
    if (state == NULL) {
        return;
    }
    const uint8_t idx = slot & 1U;
    state->dmr_tg_autoload.slot_tg[idx] = 0U;
    /* A copy is written only with its flags set (keyring_dmr_tg_autoload_key_of(): an imported zero key too), and wiped
       with them, so flags all 0 mean the copy holds zeros already: a call whose talkgroup has no key misses on every
       frame and is not wiped again each time, only on the change from a key to none. */
    const uint8_t* flags = state->dmr_tg_autoload.slot_key_flags[idx];
    if (flags[0] == 0U && flags[1] == 0U) {
        return;
    }
    DSD_SECURE_ZERO(state->dmr_tg_autoload.slot_key[idx], sizeof(state->dmr_tg_autoload.slot_key[idx]));
    DSD_SECURE_ZERO(state->dmr_tg_autoload.slot_key_flags[idx], sizeof(state->dmr_tg_autoload.slot_key_flags[idx]));
}
