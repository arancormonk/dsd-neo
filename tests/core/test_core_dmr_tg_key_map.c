// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * DMR talkgroup -> key ID override map (--dmr-tg-key-csv), issue #351 follow-up.
 *
 * A mapped talkgroup selects its key id in place of the OTA-signaled one at key
 * activation time; unmapped talkgroups keep the signaled key id, and the OTA
 * payload_keyid is never rewritten (it stays the truth for logs and history).
 */

#include <dsd-neo/core/audio.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/key_material.h>
#include <dsd-neo/core/keyring.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/posix_compat.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "dsd-neo/core/state_fwd.h"

static int
expect_eq(const char* tag, long long got, long long want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "%s: got %lld want %lld\n", tag, got, want);
        return 1;
    }
    return 0;
}

static void
observe_call(dsd_state* state, uint8_t slot, uint32_t target, dsd_call_kind kind, int protocol) {
    dsd_call_observation obs;
    DSD_MEMSET(&obs, 0, sizeof obs);
    obs.protocol = protocol;
    obs.slot = slot;
    obs.kind = kind;
    obs.ota_target_id = target;
    (void)dsd_call_state_observe(state, &obs, DSD_CALL_BOUNDARY_BEGIN);
}

static void
observe_group_call(dsd_state* state, uint8_t slot, uint32_t tg) {
    observe_call(state, slot, tg, DSD_CALL_KIND_GROUP_VOICE, DSD_SYNC_DMR_BS_VOICE_POS);
}

static void
map_one(dsd_state* state, uint32_t tg, uint8_t kid) {
    state->dmr_tg_key_map_tg[state->dmr_tg_key_map_count] = tg;
    state->dmr_tg_key_map_kid[state->dmr_tg_key_map_count] = kid;
    state->dmr_tg_key_map_count++;
}

// Stands in for what mbe_prepare_frame_state() now does once its ALG ID gate has passed: fetch
// the slot's call snapshot, resolve one key id, activate it. Returns 0xFF -- not a valid key id
// range operators would configure, but not out of band for a uint8_t either -- when the slot has
// no call state at all, mirroring processMbeFrameInternal() passing a NULL snapshot.
static uint8_t
activate_via_map(dsd_state* state, int slot) {
    // The call's checked LC published the slot's working ALG ID and key id before its voice (dmr_flco_publish_crypto()):
    // the key choice is recorded only for the algorithm the call carries (issue #995).
    const dsd_call_crypto_update published = {
        .classification = DSD_CALL_CRYPTO_ENCRYPTED,
        .algid = (uint8_t)((slot == 0) ? state->payload_algid : state->payload_algidR),
        .kid = (uint16_t)((slot == 0) ? state->payload_keyid : state->payload_keyidR),
    };
    (void)dsd_call_state_update_crypto(state, (uint8_t)slot, DSD_SYNC_DMR_BS_VOICE_POS, &published);
    dsd_call_snapshot call;
    if (dsd_call_state_get(state, (uint8_t)slot, &call) <= 0) {
        return 0xFFU;
    }
    const int signaled = (slot == 0) ? state->payload_keyid : state->payload_keyidR;
    const int algid = (slot == 0) ? state->payload_algid : state->payload_algidR;
    const int kid = keyring_dmr_slot_kid_for_call(state, slot, &call, dsd_dmr_alg_key_need(algid), signaled);
    keyring_activate_slot_with_kid(state, slot, kid);
    return (uint8_t)kid;
}

static int
test_lookup_hit_and_miss(void) {
    static dsd_state state;
    DSD_MEMSET(&state, 0, sizeof(state));
    int rc = 0;
    uint8_t kid = 0;

    map_one(&state, 123U, 0x7B);
    map_one(&state, 4567U, 0x03);

    rc |= expect_eq("lookup-hit", keyring_dmr_tg_map_kid(&state, 123U, &kid), 1);
    rc |= expect_eq("lookup-hit-kid", kid, 0x7B);
    rc |= expect_eq("lookup-hit2", keyring_dmr_tg_map_kid(&state, 4567U, &kid), 1);
    rc |= expect_eq("lookup-hit2-kid", kid, 0x03);
    rc |= expect_eq("lookup-miss", keyring_dmr_tg_map_kid(&state, 999U, &kid), 0);
    return rc;
}

static int
test_mapped_tg_overrides_signaled_kid(void) {
    static dsd_state state;
    DSD_MEMSET(&state, 0, sizeof(state));
    int rc = 0;

    state.synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    state.keyloader = 1;
    state.payload_algid = 0x21;
    state.payload_keyid = 0x03;
    state.rkey_array[0x03] = 0xAAAAAULL;
    state.rkey_array_loaded[0x03] = 1U;
    state.rkey_array[0x7B] = 0xBBBBBULL;
    state.rkey_array_loaded[0x7B] = 1U;
    map_one(&state, 123U, 0x7B);
    observe_group_call(&state, 0U, 123U);

    rc |= expect_eq("override-resolves-mapped-kid", activate_via_map(&state, 0), 0x7B);
    rc |= expect_eq("override-key", (long long)state.R, 0xBBBBBLL);
    rc |= expect_eq("override-ota-kid-untouched", state.payload_keyid, 0x03);

    // The applied notice latches on the call epoch: repeated voice frames of the same
    // call keep applying the key without re-announcing it.
    const unsigned long long first_epoch = state.dmr_tg_key_note_epoch[0];
    rc |= expect_eq("override-note-latched", first_epoch != 0ULL, 1);
    rc |= expect_eq("override-reapplies", activate_via_map(&state, 0), 0x7B);
    rc |= expect_eq("override-note-epoch-stable", (long long)state.dmr_tg_key_note_epoch[0], (long long)first_epoch);

    dsd_state_ext_free_all(&state);
    return rc;
}

// "Leaves the slot alone" now means the map does not steer the key id -- the slot still
// activates, same as any other voice frame, but with the OTA-signaled kid and its own material
// rather than the mapped row for a different talkgroup (123, not the call's 999).
static int
test_unmapped_tg_leaves_slot_alone(void) {
    static dsd_state state;
    DSD_MEMSET(&state, 0, sizeof(state));
    int rc = 0;

    state.synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    state.keyloader = 1;
    state.payload_algid = 0x21;
    state.payload_keyid = 0x03;
    state.rkey_array[0x03] = 0xAAAAAULL;
    state.rkey_array_loaded[0x03] = 1U;
    // 0x7B has real material too: without it, a broken lookup that matched TG 999 to the 123 row
    // by accident would still fall back to 0x03 for lack of material, and this test would not
    // notice the lookup was wrong -- the exact gap the review flagged.
    state.rkey_array[0x7B] = 0xBBBBBULL;
    state.rkey_array_loaded[0x7B] = 1U;
    map_one(&state, 123U, 0x7B);
    observe_group_call(&state, 0U, 999U);

    rc |= expect_eq("unmapped-returns-signaled-kid", activate_via_map(&state, 0), 0x03);
    rc |= expect_eq("unmapped-loads-signaled-key", (long long)state.R, 0xAAAAALL);

    dsd_state_ext_free_all(&state);
    return rc;
}

static int
test_aes_segments_via_mapped_kid_slot1(void) {
    static dsd_state state;
    DSD_MEMSET(&state, 0, sizeof(state));
    int rc = 0;

    state.synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    state.keyloader = 1;
    state.payload_algidR = 0x25;
    state.payload_keyidR = 0x01;
    state.rkey_array[0x05 + 0x000] = 0x1111111111111111ULL;
    state.rkey_array[0x05 + 0x101] = 0x2222222222222222ULL;
    state.rkey_array[0x05 + 0x201] = 0x3333333333333333ULL;
    state.rkey_array[0x05 + 0x301] = 0x4444444444444444ULL;
    state.rkey_array_loaded[0x05 + 0x000] = 1U;
    state.rkey_array_loaded[0x05 + 0x101] = 1U;
    state.rkey_array_loaded[0x05 + 0x201] = 1U;
    state.rkey_array_loaded[0x05 + 0x301] = 1U;
    map_one(&state, 200U, 0x05);
    observe_group_call(&state, 1U, 200U);

    rc |= expect_eq("aes-resolves-mapped-kid", activate_via_map(&state, 1), 0x05);
    rc |= expect_eq("aes-a1", (long long)(state.A1[1] >> 32), 0x11111111LL);
    rc |= expect_eq("aes-a4", (long long)(state.A4[1] >> 32), 0x44444444LL);
    rc |= expect_eq("aes-loaded", state.aes_key_loaded[1], 1);
    rc |= expect_eq("aes-segments", state.aes_key_segments[1], 4);
    rc |= expect_eq("aes-ota-kid-untouched", state.payload_keyidR, 0x01);

    dsd_state_ext_free_all(&state);
    return rc;
}

// keyring_dmr_tg_map_slot_eligible() is gone, and with it two of this function's former cases:
// the non-DMR-sync case tested state->synctype/lastsynctype directly, a check issue #351 review
// finding 4 called out as wrong (it ignored the call's own protocol) and which
// test_non_dmr_call_snapshot_is_rejected now covers correctly via the snapshot's protocol field;
// and the ALG ID gate (algid == 0, algid == 0x80) moved to mbe_prepare_frame_state, which decides
// whether to call the resolver at all -- keyring_dmr_slot_kid_for_call() itself never reads
// payload_algid, so there is no gate left here to exercise. That gate's coverage lives in
// tests/core/test_core_mbe_transform_context.c's test_process_mbe_frame_activation_gate_and_wide_kid(),
// which drives processMbeFrame() directly with keyloader armed -- no test in that file set
// keyloader before that case was added, so until then the gate had no coverage anywhere.
static int
test_gates_hold_activation_back(void) {
    static dsd_state state;
    int rc = 0;

    // Keyloader off: no CSV keyring to index into, so the map is never consulted -- the slot
    // still activates, but with the signaled kid and its own material, not the mapped kid's.
    DSD_MEMSET(&state, 0, sizeof(state));
    state.synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    state.payload_algid = 0x21;
    state.payload_keyid = 0x03;
    state.rkey_array[0x03] = 0xAAAAAULL;
    state.rkey_array_loaded[0x03] = 1U;
    state.rkey_array[0x7B] = 0xBBBBBULL;
    state.rkey_array_loaded[0x7B] = 1U;
    map_one(&state, 123U, 0x7B);
    observe_group_call(&state, 0U, 123U);
    rc |= expect_eq("keyloader-off-returns-signaled-kid", activate_via_map(&state, 0), 0x03);
    rc |= expect_eq("keyloader-off-loads-signaled-not-mapped-key", (long long)state.R, 0xAAAAALL);
    dsd_state_ext_free_all(&state);

    // No active call on the slot: production hits this exact call when mark_vocoder_call_media()
    // reports no active call and mbe_prepare_frame_state() passes a NULL snapshot
    // (processMbeFrameInternal(): have_call ? &call : NULL) -- exercise
    // keyring_dmr_slot_kid_for_call() with call == NULL directly rather than through
    // activate_via_map()'s own dsd_call_state_get() guard, which is test-only scaffolding: that
    // guard's 0xFF sentinel is invariant under any change to keyring.c or dsd_mbe.c, so asserting
    // only it left the real NULL-call contract untested.
    DSD_MEMSET(&state, 0, sizeof(state));
    state.synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    state.keyloader = 1;
    state.payload_algid = 0x21;
    state.payload_keyid = 0x03;
    map_one(&state, 123U, 0x7B);
    rc |= expect_eq("no-call-returns-signaled-kid",
                    keyring_dmr_slot_kid_for_call(&state, 0, NULL, DSD_KEY_NEED_SCALAR, 0x03), 0x03);
    dsd_state_ext_free_all(&state);

    return rc;
}

static int
count_substring_in_file(const char* path, const char* needle) {
    FILE* fp = fopen(path, "r");
    if (!fp) {
        return -1;
    }
    char line[512];
    int hits = 0;
    while (fgets(line, (int)sizeof line, fp) != NULL) {
        const char* p = line;
        while ((p = strstr(p, needle)) != NULL) {
            hits++;
            p++;
        }
    }
    fclose(fp);
    return hits;
}

// Redirects stderr to a fresh temp file, calls activate_via_map(state, slot) five times, and
// returns how many times `needle` appears in what was written, or -1 if the capture itself could
// not be set up.
//
// Swaps the descriptor underneath stderr rather than freopen()ing a path over it, for two reasons.
// The temp file keeps the private descriptor dsd_mkstemp() returned: closing it and reopening the
// name in "w" mode would re-create the file at 0666 & ~umask if anything unlinked it in the gap,
// which is the world-writable-creation class semgrep/dsd-neo.yml bans in tests. And the saved
// descriptor puts the real stderr back afterwards, so every later test can still report its own
// failures -- several of them call this helper, and expect_eq() writes to stderr.
//
// Both descriptors are closed before remove(): Windows refuses to unlink a file that is still open.
static int
capture_notice_hits(dsd_state* state, int slot, const char* needle) {
    char tmpl[] = "dsd-neo-test-tg-key-note-XXXXXX";
    int fd = dsd_mkstemp(tmpl);
    if (fd < 0) {
        return -1;
    }

    const int err_fd = dsd_fileno(stderr);
    const int saved_err = (err_fd >= 0) ? dsd_dup(err_fd) : -1;
    if (saved_err < 0) {
        (void)dsd_close(fd);
        (void)remove(tmpl);
        return -1;
    }

    fflush(stderr);
    if (dsd_dup2(fd, err_fd) < 0) {
        (void)dsd_close(saved_err);
        (void)dsd_close(fd);
        (void)remove(tmpl);
        return -1;
    }
    for (int i = 0; i < 5; i++) {
        (void)activate_via_map(state, slot);
    }
    fflush(stderr);

    (void)dsd_dup2(saved_err, err_fd);
    (void)dsd_close(saved_err);
    (void)dsd_close(fd);

    const int hits = count_substring_in_file(tmpl, needle);
    (void)remove(tmpl);
    return hits;
}

// The notice is a stderr write, so counting it is the only way to observe the latch: its only state
// write assigns the same epoch it compares against, which no in-memory assertion can distinguish
// from an unlatched notice. Without this, dropping the early return would flood the console with one
// line per voice frame -- and corrupt the ncurses display -- with nothing failing. Both notice
// variants share the same latch helper (keyring_dmr_tg_map_note_should_print()), so both are
// exercised here rather than just the applied one: the skipped notice is the CSV-typo path this
// feature added the notice for in the first place, and losing its latch carries the identical risk.
static int
test_notice_is_emitted_once_per_epoch(void) {
    int rc = 0;

    static dsd_state applied_state;
    DSD_MEMSET(&applied_state, 0, sizeof(applied_state));
    applied_state.synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    applied_state.keyloader = 1;
    applied_state.payload_algid = 0x21;
    applied_state.rkey_array[0x7B] = 0xBBBBBULL;
    applied_state.rkey_array_loaded[0x7B] = 1U;
    map_one(&applied_state, 123U, 0x7B);
    observe_group_call(&applied_state, 0U, 123U);
    const int applied_hits = capture_notice_hits(&applied_state, 0, "DMR TG Key Map");
    dsd_state_ext_free_all(&applied_state);
    if (applied_hits < 0) {
        DSD_FPRINTF(stderr, "note-capture: could not set up applied-notice capture\n");
        rc = 1;
    } else if (applied_hits != 1) {
        DSD_FPRINTF(stderr, "note-once-per-epoch: got %d notices want 1\n", applied_hits);
        rc = 1;
    }

    static dsd_state skipped_state;
    DSD_MEMSET(&skipped_state, 0, sizeof(skipped_state));
    skipped_state.synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    skipped_state.keyloader = 1;
    skipped_state.payload_algid = 0x21;
    skipped_state.payload_keyid = 0x03;
    // 0x7B is mapped but never imported -- the skipped-notice path.
    map_one(&skipped_state, 123U, 0x7B);
    observe_group_call(&skipped_state, 0U, 123U);
    const int skipped_hits = capture_notice_hits(&skipped_state, 0, "has no scalar key");
    dsd_state_ext_free_all(&skipped_state);
    if (skipped_hits < 0) {
        DSD_FPRINTF(stderr, "note-capture: could not set up skipped-notice capture\n");
        rc = 1;
    } else if (skipped_hits != 1) {
        DSD_FPRINTF(stderr, "note-skipped-once-per-epoch: got %d notices want 1\n", skipped_hits);
        rc = 1;
    }

    return rc;
}

// A private call carries the destination RADIO ID in ota_target_id, and DMR radio ids share the
// talkgroup's 24-bit space -- a colliding id must not pull the talkgroup's key onto a unit call.
static int
test_private_call_is_not_a_talkgroup(void) {
    static dsd_state state;
    DSD_MEMSET(&state, 0, sizeof(state));
    int rc = 0;

    state.synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    state.keyloader = 1;
    state.payload_algid = 0x21;
    state.payload_keyid = 0x03;
    state.rkey_array[0x03] = 0xAAAAAULL;
    state.rkey_array_loaded[0x03] = 1U;
    state.rkey_array[0x7B] = 0xBBBBBULL;
    state.rkey_array_loaded[0x7B] = 1U;
    map_one(&state, 123U, 0x7B);
    observe_call(&state, 0U, 123U, DSD_CALL_KIND_PRIVATE_VOICE, DSD_SYNC_DMR_BS_VOICE_POS);

    // The colliding radio ID 123 must not pull in TG 123's mapped key (0x7B / 0xBBBBB): the
    // slot activates with the truly-signaled kid and its own material instead.
    rc |= expect_eq("private-call-returns-signaled-kid", activate_via_map(&state, 0), 0x03);
    rc |= expect_eq("private-call-loads-signaled-not-mapped-key", (long long)state.R, 0xAAAAALL);

    dsd_state_ext_free_all(&state);
    return rc;
}

// dsd_call_state_get() reports a hit for any non-zero epoch, so an ENDED call keeps its talkgroup;
// steering off it would key the next transmission on the slot with the previous call's mapping.
static int
test_ended_call_stops_steering_key_selection(void) {
    static dsd_state state;
    DSD_MEMSET(&state, 0, sizeof(state));
    int rc = 0;

    state.synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    state.keyloader = 1;
    state.payload_algid = 0x21;
    state.rkey_array[0x7B] = 0xBBBBBULL;
    state.rkey_array_loaded[0x7B] = 1U;
    map_one(&state, 123U, 0x7B);
    observe_group_call(&state, 0U, 123U);
    rc |= expect_eq("active-call-resolves-mapped-kid", activate_via_map(&state, 0), 0x7B);

    (void)dsd_call_state_end(&state, 0U, 0.0);
    state.R = 0ULL;
    // payload_keyid was never set (0), and key id 0 has no material, so the ended call falling
    // through to the signaled kid is what keeps R at zero here -- not the map staying applied.
    rc |= expect_eq("ended-call-returns-signaled-kid", activate_via_map(&state, 0), 0);
    rc |= expect_eq("ended-call-key-stays-zero", (long long)state.R, 0);

    dsd_state_ext_free_all(&state);
    return rc;
}

// A resident non-DMR call must not drive the DMR-only map when lastsynctype is the only thing
// still reading DMR (the window between leaving a DMR system and the next protocol's sync).
static int
test_non_dmr_call_snapshot_is_rejected(void) {
    static dsd_state state;
    DSD_MEMSET(&state, 0, sizeof(state));
    int rc = 0;

    state.synctype = DSD_SYNC_P25P1_POS;
    // lastsynctype no longer matters: keyring_dmr_tg_map_slot_eligible() (and the
    // synctype/lastsynctype check it made) is gone. Only the call snapshot's own protocol field
    // gates the map now, so this is left set to prove that a stale lastsynctype cannot resurrect
    // the old behavior.
    state.lastsynctype = DSD_SYNC_DMR_BS_VOICE_POS;
    state.keyloader = 1;
    // A scalar-keyed ALG over a key id that holds a scalar: the row's material is exactly what
    // this ALG needs, so the call snapshot's protocol is the only thing left that can refuse it.
    // An ALG whose material the row cannot supply (0x84, say, over a scalar) would let this pass
    // on the material gate alone and stop testing the protocol gate at all.
    state.payload_algid = 0xAA;
    state.rkey_array[0x7B] = 0xBBBBBULL;
    state.rkey_array_loaded[0x7B] = 1U;
    map_one(&state, 123U, 0x7B);
    observe_call(&state, 0U, 123U, DSD_CALL_KIND_GROUP_VOICE, DSD_SYNC_P25P1_POS);

    rc |= expect_eq("non-dmr-call-returns-signaled-kid", activate_via_map(&state, 0), 0);
    rc |= expect_eq("non-dmr-call-key-stays-zero", (long long)state.R, 0);

    dsd_state_ext_free_all(&state);
    return rc;
}

static int
test_effective_kid_resolution(void) {
    static dsd_state state;
    DSD_MEMSET(&state, 0, sizeof(state));
    int rc = 0;
    int mapped = -1;

    state.keyloader = 1;
    state.rkey_array[0x7B] = 0xBBBBBULL;
    state.rkey_array_loaded[0x7B] = 1U;
    map_one(&state, 123U, 0x7B);
    map_one(&state, 456U, 0x40); // deliberately: nothing imported for key id 0x40

    // A mapped group target whose key id holds what the ALG needs takes the map's key id.
    rc |= expect_eq("eff-mapped", keyring_dmr_effective_kid(&state, 123U, 1, DSD_KEY_NEED_SCALAR, 0x03, &mapped), 0x7B);
    rc |= expect_eq("eff-mapped-flag", mapped, 1);

    // A mapped key id with nothing imported falls back to the signaled id rather than zeroing
    // the slot key and shadowing a signaled id that would have worked.
    rc |= expect_eq("eff-no-material", keyring_dmr_effective_kid(&state, 456U, 1, DSD_KEY_NEED_SCALAR, 0x03, &mapped),
                    0x03);
    rc |= expect_eq("eff-no-material-flag", mapped, 0);

    // Unmapped target, individual target, and a disarmed keyring all keep the signaled id.
    rc |=
        expect_eq("eff-unmapped", keyring_dmr_effective_kid(&state, 999U, 1, DSD_KEY_NEED_SCALAR, 0x03, &mapped), 0x03);
    rc |= expect_eq("eff-individual", keyring_dmr_effective_kid(&state, 123U, 0, DSD_KEY_NEED_SCALAR, 0x03, &mapped),
                    0x03);
    rc |= expect_eq("eff-individual-flag", mapped, 0);
    state.keyloader = 0;
    rc |= expect_eq("eff-keyloader-off", keyring_dmr_effective_kid(&state, 123U, 1, DSD_KEY_NEED_SCALAR, 0x03, &mapped),
                    0x03);
    state.keyloader = 1;

    // AES material serves an AES need: segments live at key_id + 0x000/0x101/0x201/0x301, and
    // segment 0 shares the scalar's cell, so a two-segment import populates both.
    state.rkey_array[0x0C + 0x000] = 0xCCCCULL;
    state.rkey_array_loaded[0x0C + 0x000] = 1U;
    state.rkey_array[0x0C + 0x101] = 0xDDDDULL;
    state.rkey_array_loaded[0x0C + 0x101] = 1U;
    map_one(&state, 789U, 0x0C);
    rc |= expect_eq("eff-aes-two-segments",
                    keyring_dmr_effective_kid(&state, 789U, 1, DSD_KEY_NEED_AES_2, 0x03, &mapped), 0x0C);
    rc |= expect_eq("eff-aes-two-segments-flag", mapped, 1);

    // The gate is the whole point of the seam: TG 123's row names a scalar-only key id, so an AES
    // call on that talkgroup keeps the signaled id. Applying it would zero the slot's AES segments
    // and publish ENCRYPTED for a call the signaled key decrypts.
    rc |= expect_eq("eff-need-not-met", keyring_dmr_effective_kid(&state, 123U, 1, DSD_KEY_NEED_AES_2, 0x03, &mapped),
                    0x03);
    rc |= expect_eq("eff-need-not-met-flag", mapped, 0);

    // An ALG that consumes no keyring material can never be helped by a row.
    rc |=
        expect_eq("eff-need-none", keyring_dmr_effective_kid(&state, 123U, 1, DSD_KEY_NEED_NONE, 0x03, &mapped), 0x03);
    rc |= expect_eq("eff-need-none-flag", mapped, 0);

    // A zero target never matches: it is the "no talkgroup known" sentinel.
    rc |= expect_eq("eff-zero-target", keyring_dmr_effective_kid(&state, 0U, 1, DSD_KEY_NEED_SCALAR, 0x03, &mapped),
                    0x03);

    // The width guard lives in the resolver, not at its call sites: payload_keyid is shared across
    // protocols and P25 stores a full 16-bit KID there. A wide signaled id comes back at full width
    // and unmapped even for a talkgroup whose row would otherwise apply -- narrowing it to its low
    // byte would have matched (and activated) rkey_array[0x34] for a P25 call on KID 0x1234.
    rc |= expect_eq("eff-wide-kid-kept",
                    keyring_dmr_effective_kid(&state, 123U, 1, DSD_KEY_NEED_SCALAR, 0x1234, &mapped), 0x1234);
    rc |= expect_eq("eff-wide-kid-flag", mapped, 0);
    rc |= expect_eq("eff-negative-kid-kept",
                    keyring_dmr_effective_kid(&state, 123U, 1, DSD_KEY_NEED_SCALAR, -1, &mapped), -1);
    rc |= expect_eq("eff-negative-kid-flag", mapped, 0);
    return rc;
}

static int
test_kid_material_reports_without_activating(void) {
    static dsd_state state;
    DSD_MEMSET(&state, 0, sizeof(state));
    int rc = 0;
    unsigned long long rkey = 0xDEADULL;
    int aes_loaded = -1;

    state.rkey_array[0x11] = 0x1234ULL;
    state.rkey_array[0x22 + 0x201] = 0x5678ULL;

    rc |= expect_eq("mat-scalar", keyring_kid_material(&state, 0x11, &rkey, &aes_loaded), 1);
    rc |= expect_eq("mat-scalar-rkey", (long long)rkey, 0x1234LL);
    // Segment 0 shares the scalar's index, so a scalar key also reads as AES-loaded. This
    // mirrors keyring_activate_slot_with_kid() exactly: classification must agree with
    // activation, not with a tidier definition.
    rc |= expect_eq("mat-scalar-aes", aes_loaded, 1);

    // A cell after the key ID's own missing one is another ID's key aliased onto it, never this ID's material.
    rc |= expect_eq("mat-segment-only", keyring_kid_material(&state, 0x22, &rkey, &aes_loaded), 0);
    rc |= expect_eq("mat-segment-only-rkey", (long long)rkey, 0LL);
    rc |= expect_eq("mat-segment-only-aes", aes_loaded, 0);
    rc |= expect_eq("mat-segment-only-width", keyring_kid_aes_segments(&state, 0x22), 0);

    rc |= expect_eq("mat-none", keyring_kid_material(&state, 0x33, &rkey, &aes_loaded), 0);
    rc |= expect_eq("mat-none-rkey", (long long)rkey, 0LL);
    rc |= expect_eq("mat-none-aes", aes_loaded, 0);

    // The state is untouched: this is a query, not an activation.
    rc |= expect_eq("mat-no-activation-r", (long long)state.R, 0LL);
    rc |= expect_eq("mat-no-activation-a1", (long long)state.A1[0], 0LL);
    return rc;
}

// A mapped row naming a key id with nothing imported behind it (a CSV typo, or a key the
// operator has not loaded yet) must not zero the slot: it falls back to the signaled id, which
// would have decrypted the call had the row not existed at all.
static int
test_mapped_kid_without_material_falls_back(void) {
    static dsd_state state;
    DSD_MEMSET(&state, 0, sizeof(state));
    int rc = 0;

    state.synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    state.keyloader = 1;
    state.payload_algid = 0x21;
    state.payload_keyid = 0x03;
    state.rkey_array[0x03] = 0xAAAAAULL;
    state.rkey_array_loaded[0x03] = 1U;
    // 0x7B is mapped but never imported -- the shape of a CSV typo.
    map_one(&state, 123U, 0x7B);
    observe_group_call(&state, 0U, 123U);

    rc |= expect_eq("fallback-kid", activate_via_map(&state, 0), 0x03);
    // The signaled key is loaded, not zeroed: the slot decrypts exactly as it would have
    // without the map, rather than going silent because of a bad row.
    rc |= expect_eq("fallback-key", (long long)state.R, 0xAAAAALL);

    dsd_state_ext_free_all(&state);
    return rc;
}

// keyring_kid_kirisun_complete() exists to predict what dsd_dmr_kirisun_slot_key_complete() will
// report once keyring_activate_slot_with_kid() has installed the key id -- classification runs at
// LC/PI time, before that activation. If the two ever disagree, --enc-lockout either drops a
// channel whose mapped key would have decrypted the call, or promises audio the voice path cannot
// deliver.
//
// Exhaustive over the four AES segments x {rkey_array_loaded, value non-zero} -- 4^4 = 256
// combinations, both slots -- because the asymmetric cases are where a plausible-looking predicate
// breaks: keyring_aes_segment_count() counts the leading cells present by flag or value, so "loaded
// but zero" and "unloaded but non-zero" pull the segment count and the A1..A4 non-zero test in
// opposite directions. keyring_aes_segments_complete(.., 4)
// accepts the loaded-but-zero case and is NOT this predicate.
static int
test_kirisun_kid_predicate_matches_activation(void) {
    static dsd_state state;
    static const int offsets[4] = {0x000, 0x101, 0x201, 0x301};
    const int kid = 0x42;
    int complete_seen = 0;
    int incomplete_seen = 0;
    int rc = 0;

    for (unsigned int combo = 0; combo < 256U; combo++) {
        for (int slot = 0; slot < 2; slot++) {
            DSD_MEMSET(&state, 0, sizeof(state));
            for (int seg = 0; seg < 4; seg++) {
                const unsigned int bits = (combo >> (unsigned int)(seg * 2)) & 0x3U;
                state.rkey_array_loaded[kid + offsets[seg]] = (unsigned char)((bits & 0x1U) != 0U ? 1U : 0U);
                state.rkey_array[kid + offsets[seg]] =
                    (bits & 0x2U) != 0U ? (0x1000ULL + (unsigned long long)seg) : 0ULL;
            }

            // Predict first, then activate, then read the slot back: the order the decoder runs in.
            const int predicted = keyring_kid_kirisun_complete(&state, kid);
            keyring_activate_slot_with_kid(&state, slot, kid);
            const int actual = dsd_dmr_kirisun_slot_key_complete(&state, slot);

            if (predicted != actual) {
                DSD_FPRINTF(stderr, "kirisun-predicate: combo=%u slot=%d predicted %d actual %d\n", combo, slot,
                            predicted, actual);
                rc = 1;
            }
            complete_seen |= actual;
            incomplete_seen |= !actual;
        }
    }

    // The sweep is only proof if activation produced both verdicts; an all-zero fixture would
    // otherwise let an always-0 predicate agree with an always-0 reading.
    rc |= expect_eq("kirisun-predicate-saw-complete", complete_seen, 1);
    rc |= expect_eq("kirisun-predicate-saw-incomplete", incomplete_seen, 1);
    return rc;
}

// The gate that decides whether a --dmr-tg-key-csv row applies must ask what the call's ALG
// actually needs. Two failures ride on this. Aliasing: AES segments live at
// kid + {0x000, 0x101, 0x201, 0x301} in one flat rkey_array, so segment N of key K is the same
// cell as the scalar of key K + offset -- key 0x0C "has AES material" whenever an unrelated key
// sits at 0x10D. Kind: a scalar is not an AES key, and treating one as the other zeroes the slot
// key and arms a session-permanent lockout on a call the signaled key would have decrypted.
static int
test_kid_satisfies_need(void) {
    static dsd_state state;
    DSD_MEMSET(&state, 0, sizeof(state));
    int rc = 0;

    // A scalar-only key id.
    state.rkey_array[0x03] = 0xAAAAAULL;
    state.rkey_array_loaded[0x03] = 1U;
    rc |= expect_eq("need-scalar-hit", keyring_kid_satisfies_need(&state, 0x03, DSD_KEY_NEED_SCALAR), 1);
    rc |= expect_eq("need-aes2-miss", keyring_kid_satisfies_need(&state, 0x03, DSD_KEY_NEED_AES_2), 0);
    rc |= expect_eq("need-quartet-miss", keyring_kid_satisfies_need(&state, 0x03, DSD_KEY_NEED_QUARTET), 0);

    // The alias: nothing imported at 0x0C, an unrelated scalar parked on its segment-1 cell.
    state.rkey_array[0x10D] = 0xDEADULL;
    state.rkey_array_loaded[0x10D] = 1U;
    rc |= expect_eq("need-alias-scalar", keyring_kid_satisfies_need(&state, 0x0C, DSD_KEY_NEED_SCALAR), 0);
    rc |= expect_eq("need-alias-aes2", keyring_kid_satisfies_need(&state, 0x0C, DSD_KEY_NEED_AES_2), 0);

    // A real AES-128 import: two contiguous segments.
    state.rkey_array[0x40] = 0x1111ULL;
    state.rkey_array_loaded[0x40] = 1U;
    state.rkey_array[0x141] = 0x2222ULL;
    state.rkey_array_loaded[0x141] = 1U;
    rc |= expect_eq("need-aes2-hit", keyring_kid_satisfies_need(&state, 0x40, DSD_KEY_NEED_AES_2), 1);
    rc |= expect_eq("need-aes3-miss", keyring_kid_satisfies_need(&state, 0x40, DSD_KEY_NEED_AES_3), 0);
    rc |= expect_eq("need-aes4-miss", keyring_kid_satisfies_need(&state, 0x40, DSD_KEY_NEED_AES_4), 0);

    // Extended to AES-256.
    state.rkey_array[0x241] = 0x3333ULL;
    state.rkey_array_loaded[0x241] = 1U;
    state.rkey_array[0x341] = 0x4444ULL;
    state.rkey_array_loaded[0x341] = 1U;
    rc |= expect_eq("need-aes3-hit", keyring_kid_satisfies_need(&state, 0x40, DSD_KEY_NEED_AES_3), 1);
    rc |= expect_eq("need-aes4-hit", keyring_kid_satisfies_need(&state, 0x40, DSD_KEY_NEED_AES_4), 1);
    rc |= expect_eq("need-quartet-hit", keyring_kid_satisfies_need(&state, 0x40, DSD_KEY_NEED_QUARTET), 1);

    // Every cell is present by its flag or by a non-zero value, so four non-zero cells, flagged or not, are a key four
    // segments wide: AES_4 and the quartet both hit. They diverge on a flagged zero cell, below: present for AES_4,
    // not non-zero for the quartet.
    state.rkey_array_loaded[0x40] = 0U;
    state.rkey_array_loaded[0x241] = 0U;
    rc |= expect_eq("need-aes4-partial-loaded-still-hits", keyring_kid_satisfies_need(&state, 0x40, DSD_KEY_NEED_AES_4),
                    1);
    rc |= expect_eq("need-quartet-partial-loaded-hits-by-value",
                    keyring_kid_satisfies_need(&state, 0x40, DSD_KEY_NEED_QUARTET), 1);

    // A loaded-but-zero cell is an imported key and activates as present (aes_key_loaded), so it
    // satisfies an AES need: classification has to predict activation. The Kirisun quartet keeps
    // its all-non-zero rule. A cell neither imported nor non-zero is absent.
    state.rkey_array[0x141] = 0ULL;
    rc |= expect_eq("need-aes2-loaded-zero", keyring_kid_satisfies_need(&state, 0x40, DSD_KEY_NEED_AES_2), 1);
    rc |= expect_eq("need-quartet-loaded-zero", keyring_kid_satisfies_need(&state, 0x40, DSD_KEY_NEED_QUARTET), 0);
    state.rkey_array_loaded[0x141] = 0U;
    rc |= expect_eq("need-aes2-absent-zero", keyring_kid_satisfies_need(&state, 0x40, DSD_KEY_NEED_AES_2), 0);

    // The same rule for a scalar: an imported zero is a key, an unimported zero is not.
    state.rkey_array[0x05] = 0ULL;
    state.rkey_array_loaded[0x05] = 1U;
    rc |= expect_eq("need-scalar-loaded-zero", keyring_kid_satisfies_need(&state, 0x05, DSD_KEY_NEED_SCALAR), 1);
    rc |= expect_eq("scalar-present-loaded-zero", keyring_kid_scalar_present(&state, 0x05), 1);
    rc |= expect_eq("need-scalar-absent", keyring_kid_satisfies_need(&state, 0x06, DSD_KEY_NEED_SCALAR), 0);
    rc |= expect_eq("scalar-present-absent", keyring_kid_scalar_present(&state, 0x06), 0);

    // The mapped key material a call is classified with agrees with what activation installs.
    const dsd_dmr_key_material mapped = dsd_dmr_slot_key_material(&state, 0, 0x05, 1);
    keyring_activate_slot_with_kid(&state, 0, 0x05);
    rc |= expect_eq("mapped-zero-scalar-present", mapped.scalar_present, 1);
    rc |= expect_eq("activated-zero-scalar-present", state.scalar_key_present[0], 1);
    rc |= expect_eq("mapped-zero-scalar-agrees", dsd_dmr_voice_kid_can_decrypt(&state, 0, 0x21, &mapped),
                    dsd_dmr_voice_slot_can_decrypt(&state, 0, 0x21, state.R));
    const dsd_dmr_key_material mapped_absent = dsd_dmr_slot_key_material(&state, 0, 0x06, 1);
    rc |= expect_eq("mapped-absent-scalar", mapped_absent.scalar_present, 0);

    // NONE never maps, and a NULL state never maps.
    rc |= expect_eq("need-none", keyring_kid_satisfies_need(&state, 0x03, DSD_KEY_NEED_NONE), 0);
    rc |= expect_eq("need-null-state", keyring_kid_satisfies_need(NULL, 0x03, DSD_KEY_NEED_SCALAR), 0);
    return rc;
}

// The two notices report opposite outcomes and used to share one latch, stamped as a side effect
// of the query -- so whichever situation held on an epoch's first mappable frame permanently
// silenced the other for the rest of the call. A call that opens on a mapped TG whose key is not
// imported prints "skipped"; if the operator then imports that key mid-call the decoder starts
// using it, and the "applied" notice has to be able to say so.
static int
test_both_notices_can_print_in_one_epoch(void) {
    static dsd_state state;
    int rc = 0;

    DSD_MEMSET(&state, 0, sizeof(state));
    state.synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    state.keyloader = 1;
    state.payload_algid = 0x21;
    state.payload_keyid = 0x03;
    state.rkey_array[0x03] = 0xAAAAAULL;
    state.rkey_array_loaded[0x03] = 1U;
    map_one(&state, 123U, 0x7B); /* 0x7B has nothing imported yet */
    observe_group_call(&state, 0U, 123U);

    const int skipped_hits = capture_notice_hits(&state, 0, "has no");
    rc |= expect_eq("skip-notice-printed-once", skipped_hits, 1);

    // Operator imports the mapped key mid-call; the epoch does not change.
    state.rkey_array[0x7B] = 0xBBBBBULL;
    state.rkey_array_loaded[0x7B] = 1U;

    const int applied_hits = capture_notice_hits(&state, 0, "-> Key ID: 7B;");
    rc |= expect_eq("applied-notice-printed-once", applied_hits, 1);

    dsd_state_ext_free_all(&state);
    return rc;
}

// A transmission that ends without a decodable terminator leaves its epoch ACTIVE, so the next
// transmission's first voice frames resolve the map against the PREVIOUS talkgroup. Nothing can
// signal that staleness until the new voice LC opens an epoch -- every consumer of the canonical
// snapshot shares the exposure. What is guaranteed is that it self-heals: activation runs every
// frame, so the first frame after the new LC resolves correctly. This pins that guarantee.
static int
test_stale_active_epoch_self_heals_on_the_next_lc(void) {
    static dsd_state state;
    int rc = 0;

    DSD_MEMSET(&state, 0, sizeof(state));
    state.synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    state.keyloader = 1;
    state.payload_algid = 0x21;
    state.payload_keyid = 0x03;
    state.rkey_array[0x03] = 0xAAAAAULL;
    state.rkey_array_loaded[0x03] = 1U;
    state.rkey_array[0x7B] = 0xBBBBBULL;
    state.rkey_array_loaded[0x7B] = 1U;
    map_one(&state, 100U, 0x7B);
    observe_group_call(&state, 0U, 100U);

    // TG 100 is mapped and its epoch is ACTIVE.
    rc |= expect_eq("stale-mapped-tg", activate_via_map(&state, 0), 0x7B);

    // Nothing mutates `state` between this call and stale-mapped-tg above, so this cannot fail
    // independently of it -- it is not a second, sharper check. What it demonstrates: a second
    // frame arriving inside the stale window is computationally indistinguishable from the first,
    // i.e. the staleness is a stable window rather than a one-frame fluke that self-corrects on its
    // own. No sharper assertion exists from this harness: the only way to signal "a new
    // transmission started" is observe_group_call(), and that itself opens a new epoch -- exactly
    // the staleness this test is bounding, not a way to probe further inside it.
    rc |= expect_eq("stale-still-keys-old-tg", activate_via_map(&state, 0), 0x7B);

    // TG 200's voice LC opens its epoch, and the very next frame resolves correctly.
    observe_group_call(&state, 0U, 200U);
    rc |= expect_eq("self-heals-on-new-epoch", activate_via_map(&state, 0), 0x03);
    rc |= expect_eq("self-heals-key", (long long)state.R, 0xAAAAALL);

    dsd_state_ext_free_all(&state);
    return rc;
}

// DSD_KEY_NEED_NONE algorithms (Vertex 0x07, and anything unclassified) consume no keyring
// material at all, so keyring_kid_satisfies_need() can never be satisfied for them regardless of
// what the mapped key ID holds -- keyring_dmr_effective_kid() always returns unmapped. That alone
// would already take the "row present, nothing eligible" skipped-notice path, which prints "has no
// <label> key" for every other need. keyring_need_label() returns NULL for DSD_KEY_NEED_NONE
// specifically to stop that: reporting a missing key would point the operator at the wrong thing,
// since the row was never eligible to begin with. This pins that the suppression actually reaches
// the console: capture_notice_hits() would catch either notice under the shared "DMR TG Key Map"
// prefix, so zero hits across five frames proves neither the applied nor the skipped line fired.
static int
test_none_need_alg_produces_no_notice(void) {
    static dsd_state state;
    DSD_MEMSET(&state, 0, sizeof(state));
    int rc = 0;

    state.synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    state.keyloader = 1;
    state.payload_algid = 0x07; /* Vertex: DSD_KEY_NEED_NONE */
    state.payload_keyid = 0x03;
    state.rkey_array[0x03] = 0xAAAAAULL;
    state.rkey_array_loaded[0x03] = 1U;
    map_one(&state, 123U, 0x7B); /* row exists, but Vertex needs no keyring material at all */
    observe_group_call(&state, 0U, 123U);

    const int hits = capture_notice_hits(&state, 0, "DMR TG Key Map");
    rc |= expect_eq("none-need-notice-silent", hits, 0);

    dsd_state_ext_free_all(&state);
    return rc;
}

// Issue #995: a resolution for a working ALG ID the call does not carry (a packet's identifiers between voice
// superframes, a replaced call's values the new call publishes as carried) records no key choice for the call: it would
// pair one cipher's availability with the other's identifier.
static int
test_choice_for_another_algorithm_not_recorded(void) {
    static dsd_state state;
    dsd_call_snapshot call;
    int rc = 0;

    DSD_MEMSET(&state, 0, sizeof(state));
    state.keyloader = 1;
    observe_group_call(&state, 0U, 123U);
    const dsd_call_crypto_update rc4 = {.classification = DSD_CALL_CRYPTO_ENCRYPTED, .algid = 0x21U, .kid = 0x07U};
    rc |= expect_eq("other-alg-publish", dsd_call_state_update_crypto(&state, 0U, DSD_SYNC_DMR_BS_VOICE_POS, &rc4), 1);
    state.payload_algid = 0x25;
    state.payload_keyid = 0x07;
    rc |= expect_eq("other-alg-get", dsd_call_state_get(&state, 0U, &call), 1);
    (void)keyring_dmr_slot_kid_for_call(&state, 0, &call, dsd_dmr_alg_key_need(0x25), 0x07);
    rc |= expect_eq("other-alg-get-after", dsd_call_state_get(&state, 0U, &call), 1);
    rc |= expect_eq("other-alg-no-choice", call.key_selection.valid, 0);
    state.payload_algid = 0x21;
    (void)keyring_dmr_slot_kid_for_call(&state, 0, &call, dsd_dmr_alg_key_need(0x21), 0x07);
    rc |= expect_eq("same-alg-get", dsd_call_state_get(&state, 0U, &call), 1);
    rc |= expect_eq("same-alg-choice", call.key_selection.valid, 1);
    dsd_state_ext_free_all(&state);
    return rc;
}

// A matched row that is not applied says why: the mapped ID holds a key of the wrong kind (incompatible) or none
// (missing). Another ID's scalar key that sits on the mapped ID's first AES cell (0x05 + 0x101) is not the mapped ID's
// key, so the row is missing, not incompatible; a scalar key at the mapped ID itself under an AES ALG is incompatible.
static int
test_unapplied_row_reports_why(void) {
    static dsd_state state;
    dsd_call_snapshot call;
    int rc = 0;

    DSD_MEMSET(&state, 0, sizeof(state));
    state.keyloader = 1;
    map_one(&state, 300U, 0x05);
    state.rkey_array[0x05 + 0x101] = 0xABCDEULL;
    state.rkey_array_loaded[0x05 + 0x101] = 1U;
    observe_group_call(&state, 0, 300U);
    state.payload_keyid = 0x03;
    state.payload_algid = 0x21;
    (void)activate_via_map(&state, 0);
    rc |= expect_eq("unapplied-row-call", dsd_call_state_get(&state, 0U, &call), 1);
    rc |= expect_eq("unapplied-row-aliased-cell-is-missing", call.key_selection.fallback,
                    DSD_CALL_KEY_FALLBACK_MAPPED_MISSING);
    dsd_state_ext_free_all(&state);

    DSD_MEMSET(&state, 0, sizeof(state));
    state.keyloader = 1;
    map_one(&state, 301U, 0x06);
    state.rkey_array[0x06] = 0x12345ULL;
    state.rkey_array_loaded[0x06] = 1U;
    observe_group_call(&state, 0, 301U);
    state.payload_keyid = 0x03;
    state.payload_algid = 0x24;
    (void)activate_via_map(&state, 0);
    rc |= expect_eq("unapplied-row-call-aes", dsd_call_state_get(&state, 0U, &call), 1);
    rc |= expect_eq("unapplied-row-scalar-under-aes-is-incompatible", call.key_selection.fallback,
                    DSD_CALL_KEY_FALLBACK_MAPPED_INCOMPATIBLE);
    dsd_state_ext_free_all(&state);
    return rc;
}

int
main(void) {
    int rc = 0;
    rc |= test_unapplied_row_reports_why();
    rc |= test_kirisun_kid_predicate_matches_activation();
    rc |= test_lookup_hit_and_miss();
    rc |= test_mapped_tg_overrides_signaled_kid();
    rc |= test_unmapped_tg_leaves_slot_alone();
    rc |= test_aes_segments_via_mapped_kid_slot1();
    rc |= test_gates_hold_activation_back();
    rc |= test_private_call_is_not_a_talkgroup();
    rc |= test_ended_call_stops_steering_key_selection();
    rc |= test_choice_for_another_algorithm_not_recorded();
    rc |= test_non_dmr_call_snapshot_is_rejected();
    rc |= test_effective_kid_resolution();
    rc |= test_kid_material_reports_without_activating();
    rc |= test_kid_satisfies_need();
    rc |= test_mapped_kid_without_material_falls_back();
    rc |= test_both_notices_can_print_in_one_epoch();
    rc |= test_stale_active_epoch_self_heals_on_the_next_lc();
    rc |= test_none_need_alg_produces_no_notice();
    rc |= test_notice_is_emitted_once_per_epoch();
    if (rc == 0) {
        printf("CORE_DMR_TG_KEY_MAP: OK\n");
    }
    return rc;
}
