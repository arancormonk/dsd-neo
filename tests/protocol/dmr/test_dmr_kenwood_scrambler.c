// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * DMR Kenwood scrambler LC (PF set, FID 0x20, privacy bit set, its own check passed) and the call record.
 *
 * - With the scrambler key loaded (-9) the decoder reads the call as clear: the live service options the voice path,
 *   the audio gate, the encryption lockout and the scan hold act on lose the privacy bit. The call record still says
 *   what was received: encrypted, decryptable, with the privacy bit in its service options.
 * - Without -9 (a scalar key loaded) every field stays as the decoder has always set it.
 * - A FID 0x20 LC that is no Kenwood scrambler LC, and a Kenwood-shaped LC whose own check failed, open no call and
 *   leave the live service options alone.
 * - A Kenwood scrambler LC accepted under relaxed RAS handling (-F), whose own check failed, and one whose cleared
 *   privacy bit an established encrypted classification still overrides, are recorded as the decoder acts on them:
 *   the record, the lockout and the scan voice gate's reading of the record agree.
 */

#include <assert.h>
#include <dsd-neo/core/audio.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/crc_provenance.h>
#include <dsd-neo/core/enc_lockout.h>
#include <dsd-neo/core/keyring.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/crypto/dmr_keystream.h>
#include <dsd-neo/engine/scan_voice_gate.h>
#include <dsd-neo/protocol/dmr/dmr.h>
#include <dsd-neo/runtime/trunk_scan_hooks.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/state_fwd.h"

enum {
    TEST_TG = 0x123,
    TEST_SRC = 0x456,
    LC_HEADER = 1,
    LC_EMBEDDED = 3,
};

static int s_scan_calls = 0;
static int s_scan_encrypted = -1;

static void
note_scan_activity(const dsd_opts* opts, const dsd_state* state, uint32_t target, uint32_t source, int is_private,
                   int encrypted, int data_call) {
    (void)opts;
    (void)state;
    (void)target;
    (void)source;
    (void)is_private;
    (void)data_call;
    s_scan_calls++;
    s_scan_encrypted = encrypted;
}

static void
write_bits(uint8_t* bits, size_t start, uint64_t value, size_t nbits) {
    for (size_t i = 0; i < nbits; i++) {
        bits[start + i] = (uint8_t)((value >> ((nbits - 1U) - i)) & 1U);
    }
}

static void
build_lc(uint8_t bits[80], uint8_t pf, uint8_t flco, uint8_t fid, uint8_t so) {
    DSD_MEMSET(bits, 0, 80U);
    bits[0] = pf;
    write_bits(bits, 2U, flco, 6U);
    write_bits(bits, 8U, fid, 8U);
    write_bits(bits, 16U, so, 8U);
    write_bits(bits, 24U, TEST_TG, 24U);
    write_bits(bits, 48U, TEST_SRC, 24U);
}

/* Encryption lockout is the active policy, so an LC the decoder reads as encrypted and cannot decrypt arms it. */
static dsd_opts*
new_opts(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1U, sizeof(*opts));
    assert(opts != NULL);
    opts->trunk_enable = 1;
    opts->trunk_tune_enc_calls = 0;
    return opts;
}

static dsd_state*
new_state(void) {
    dsd_state* state = (dsd_state*)calloc(1U, sizeof(*state));
    assert(state != NULL);
    state->synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    state->lastsynctype = DSD_SYNC_DMR_BS_VOICE_POS;
    state->currentslot = 0;
    return state;
}

static void
free_state(dsd_state* state) {
    dsd_state_ext_free_all(state);
    free(state);
}

static void
run_lc(dsd_opts* opts, dsd_state* state, uint8_t pf, uint8_t fid, uint8_t so, uint32_t crc_correct, uint32_t irr,
       uint8_t type) {
    uint8_t bits[80];
    build_lc(bits, pf, 0x00U, fid, so);
    dsd_trunk_scan_hooks hooks = {0};
    hooks.dmr_conventional_activity = note_scan_activity;
    dsd_trunk_scan_hooks_set(&hooks);
    dmr_flco(opts, state, bits, crc_correct, &irr, type);
    dsd_trunk_scan_hooks_set(NULL);
}

static void
assert_active_group_call(const dsd_state* state, dsd_call_snapshot* call) {
    assert(dsd_call_state_get(state, 0U, call) > 0);
    assert(call->phase == DSD_CALL_PHASE_ACTIVE);
    assert(call->kind == DSD_CALL_KIND_GROUP_VOICE);
    assert(call->ota_target_id == TEST_TG && call->ota_source_id == TEST_SRC);
}

static void
assert_no_active_call(const dsd_state* state) {
    dsd_call_snapshot call;
    assert(dsd_call_state_get(state, 0U, &call) <= 0 || call.phase != DSD_CALL_PHASE_ACTIVE);
}

/* -9 loaded: the record says encrypted and decryptable; decoding reads the call as clear, exactly as before. */
static void
scrambler_key_records_decryptable_call(void) {
    dsd_opts* opts = new_opts();
    dsd_state* state = new_state();
    state->ken_sc = 1;
    s_scan_calls = 0;
    s_scan_encrypted = -1;

    run_lc(opts, state, 1U, 0x20U, 0x40U, 1U, 0U, LC_HEADER);
    dsd_call_snapshot call;
    assert_active_group_call(state, &call);
    // The call record: encrypted, decryptable, the received privacy bit.
    assert(call.crypto == DSD_CALL_CRYPTO_DECRYPTABLE);
    assert(call.enc_received == 1U);
    assert(call.audio_permitted == 1U);
    assert(call.has_service_metadata == 1U);
    assert(call.service_options == 0x40U);
    assert(call.algid == 0U && call.kid == 0U);
    // Decoding: the live service options, the classification, the lockout and the scan hold read clear.
    assert(state->dmr_so == 0x00U);
    assert(state->dmr_fid == 0x00U);
    assert(state->dmr_enc_class[0] == DMR_ENC_CLASS_CLEAR);
    assert(dmr_enc_class_established_clear(state, 0U));
    assert(state->payload_algid == 0 && state->payload_keyid == 0);
    assert(!dsd_enc_lockout_lookup(state, TEST_TG, 1, NULL));
    assert(s_scan_calls == 1 && s_scan_encrypted == 0);

    // An embedded LC of the same call keeps the record and the live values.
    run_lc(opts, state, 1U, 0x20U, 0x40U, 1U, 0U, LC_EMBEDDED);
    assert_active_group_call(state, &call);
    assert(call.crypto == DSD_CALL_CRYPTO_DECRYPTABLE);
    assert(call.enc_received == 1U);
    assert(call.audio_permitted == 1U);
    assert(call.service_options == 0x40U);
    assert(state->dmr_so == 0x00U);
    assert(state->dmr_enc_class[0] == DMR_ENC_CLASS_CLEAR);
    assert(!dsd_enc_lockout_lookup(state, TEST_TG, 1, NULL));
    assert(s_scan_calls == 2 && s_scan_encrypted == 0);

    free_state(state);
    free(opts);
}

/* No -9, a scalar key loaded: every field as the decoder has always set it (a key other than the scrambler's is
   what decodes it, issue #992). */
static void
scalar_key_without_scrambler_key_unchanged(void) {
    dsd_opts* opts = new_opts();
    dsd_state* state = new_state();
    state->ken_sc = 0;
    state->R = 0x1234ULL;
    state->scalar_key_present[0] = 1U;
    s_scan_calls = 0;
    s_scan_encrypted = -1;

    run_lc(opts, state, 1U, 0x20U, 0x40U, 1U, 0U, LC_HEADER);
    dsd_call_snapshot call;
    assert_active_group_call(state, &call);
    assert(call.crypto == DSD_CALL_CRYPTO_DECRYPTABLE);
    assert(call.enc_received == 1U);
    assert(call.audio_permitted == 1U);
    assert(call.service_options == 0x40U);
    assert(state->dmr_so == 0x40U);
    assert(state->dmr_fid == 0x00U);
    assert(state->dmr_enc_class[0] == DMR_ENC_CLASS_ENC);
    assert(dmr_enc_class_established_enc(state, 0U));
    assert(!dsd_enc_lockout_lookup(state, TEST_TG, 1, NULL));
    assert(s_scan_calls == 1 && s_scan_encrypted == 1);

    free_state(state);
    free(opts);
}

/* With -9 loaded, a FID 0x20 LC that is no Kenwood scrambler LC (PF clear, or no privacy bit) and a Kenwood-shaped LC
   whose own check failed open no call, keep the live service options and lock nothing out. */
static void
other_fid20_lcs_unchanged(void) {
    struct {
        uint8_t pf;
        uint8_t so;
        uint32_t crc_correct;
        uint32_t irr;
    } const cases[] = {
        {0U, 0x40U, 1U, 0U}, // PF clear
        {1U, 0x00U, 1U, 0U}, // no privacy bit
        {1U, 0x40U, 0U, 0U}, // check failed
        {1U, 0x40U, 1U, 1U}, // FEC failed
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        dsd_opts* opts = new_opts();
        dsd_state* state = new_state();
        state->ken_sc = 1;
        state->dmr_so = 0x00U;
        state->dmr_fid = 0x00U;
        s_scan_calls = 0;
        run_lc(opts, state, cases[i].pf, 0x20U, cases[i].so, cases[i].crc_correct, cases[i].irr, LC_HEADER);
        assert_no_active_call(state);
        assert(state->dmr_so == 0x00U);
        assert(state->dmr_fid == 0x00U);
        assert(state->dmr_enc_class[0] == DMR_ENC_CLASS_NONE);
        assert(!dsd_enc_lockout_lookup(state, TEST_TG, 1, NULL));
        assert(s_scan_calls == 0);
        free_state(state);
        free(opts);
    }
}

/* -9 and -F: a Kenwood header accepted as RAS (its own check failed) opens the call, but its record is the decoder's
   reading of it, clear, as before. */
static void
ras_accepted_kenwood_header_records_clear(void) {
    dsd_opts* opts = new_opts();
    dsd_state* state = new_state();
    state->ken_sc = 1;
    state->event_crc_invalid[0] = DSD_CRC_RAS_UNVERIFIED;

    run_lc(opts, state, 1U, 0x20U, 0x40U, 1U, 0U, LC_HEADER);
    dsd_call_snapshot call;
    assert_active_group_call(state, &call);
    assert(call.crypto == DSD_CALL_CRYPTO_CLEAR);
    assert(call.enc_received == 0U);
    assert(call.audio_permitted == 1U);
    assert(call.service_options == 0x00U);
    assert(state->dmr_so == 0x00U);
    assert(!dsd_enc_lockout_lookup(state, TEST_TG, 1, NULL));

    free_state(state);
    free(opts);
}

/* The scan voice gate's verdict on slot 0's call once its speech has been heard from @p from seconds into the call. */
static int
probe_after_speech(const dsd_opts* opts, dsd_state* state, double from) {
    dsd_call_snapshot call;
    assert(dsd_call_state_get(state, 0U, &call) > 0);
    assert(dsd_call_state_note_checked_media(state, 0U, state->synctype, call.started_m + from) > 0);
    assert(dsd_call_state_note_checked_media(state, 0U, state->synctype, call.started_m + from + 0.22) > 0);
    dsd_scan_voice_probe_result result;
    return dsd_scan_voice_probe(opts, state, &result);
}

/* -9 alone: a standard encrypted voice header establishes the slot's encrypted classification, which the first
   contradicting Kenwood embedded LC does not overturn, so the live privacy bit stays set. Its call is recorded as the
   decoder acts on it (encrypted, no key: the lockout's verdict) with its checked encryption evidence kept, and the
   scan voice gate, with encrypted-call tuning off, holds nothing on it. A second Kenwood LC flips the classification to clear: from then on the record says
   decryptable, which the gate takes as clear, as it took the clear record. */
static void
established_encryption_keeps_the_decoders_record(void) {
    for (int trunked = 0; trunked <= 1; trunked++) {
        dsd_opts* opts = new_opts();
        opts->trunk_enable = (uint8_t)trunked;
        opts->trunk_tune_group_calls = 1;
        opts->trunk_tune_enc_calls = 0;
        dsd_state* state = new_state();
        state->ken_sc = 1;

        run_lc(opts, state, 0U, 0x00U, 0x40U, 1U, 0U, LC_HEADER);
        assert(dmr_enc_class_established_enc(state, 0U));
        run_lc(opts, state, 1U, 0x20U, 0x40U, 1U, 0U, LC_EMBEDDED);
        dsd_call_snapshot call;
        assert_active_group_call(state, &call);
        assert(state->dmr_so == 0x40U);
        assert(dmr_enc_class_established_enc(state, 0U));
        assert(call.crypto == DSD_CALL_CRYPTO_ENCRYPTED_PENDING);
        assert(call.audio_permitted == 0U);
        // The checked Kenwood LC's received privacy bit is encryption evidence too: it keeps the header's.
        assert(call.enc_received == 1U);
        assert(call.service_options == 0x40U);
        // The record and the lockout agree: not decryptable, locked out where lockout is the policy.
        assert(dsd_enc_lockout_entry_active(state, TEST_TG, 1) == trunked);
        if (!trunked) {
            assert(probe_after_speech(opts, state, 0.02) == 0);
        }

        run_lc(opts, state, 1U, 0x20U, 0x40U, 1U, 0U, LC_EMBEDDED);
        assert_active_group_call(state, &call);
        assert(state->dmr_so == 0x00U);
        assert(dmr_enc_class_established_clear(state, 0U));
        assert(call.crypto == DSD_CALL_CRYPTO_DECRYPTABLE);
        assert(call.audio_permitted == 1U);
        assert(call.enc_received == 1U);
        assert(call.service_options == 0x40U);
        assert(!dsd_enc_lockout_entry_active(state, TEST_TG, 1));
        if (!trunked) {
            assert(probe_after_speech(opts, state, 0.30) == 1);
        }

        free_state(state);
        free(opts);
    }
}

/* Issue #995: the record says the -9 scrambler key decrypts a checked Kenwood call (dsd_call_snapshot::vendor_key),
   with the key generation it was published under, so a display never judges it by the keyring. Live values a missed
   terminator left behind (RC4, key 0) make the keyloader resolve for an algorithm the call does not carry: no key choice
   is recorded. Two ordinary encrypted LCs retire the verdict; a reacquired call keeps it. Decoding is as above. */
static void
scrambler_verdict_is_recorded(void) {
    dsd_opts* opts = new_opts();
    dsd_state* state = new_state();
    state->ken_sc = 1;
    state->keyloader = 1;
    state->enc_lockout_key_epoch = 3U;
    run_lc(opts, state, 1U, 0x20U, 0x40U, 1U, 0U, LC_HEADER);
    dsd_call_snapshot call;
    assert_active_group_call(state, &call);
    assert(call.crypto == DSD_CALL_CRYPTO_DECRYPTABLE && call.vendor_key == DSD_CALL_VENDOR_KEY_KENWOOD_SCRAMBLER);
    assert(call.vendor_key_epoch == 3U);
    assert(!dsd_call_snapshot_key_id(&call, NULL));
    // The previous call's RC4 key 0 still live: the voice path's resolution records nothing for this call.
    state->payload_algid = 0x21;
    state->payload_keyid = 0;
    (void)keyring_dmr_slot_kid_for_call(state, 0, &call, dsd_dmr_alg_key_need(0x21), 0);
    assert_active_group_call(state, &call);
    assert(call.key_selection.valid == 0U);
    assert(state->dmr_so == 0x00U); // decoding reads it as clear, as before
    state->payload_algid = 0;
    // A sync loss and the same call reacquired keep the verdict.
    assert(dsd_call_state_end_ex(state, 0U, 0.0, DSD_CALL_END_SYNC_LOSS) == 1);
    run_lc(opts, state, 1U, 0x20U, 0x40U, 1U, 0U, LC_EMBEDDED);
    assert_active_group_call(state, &call);
    assert(call.vendor_key == DSD_CALL_VENDOR_KEY_KENWOOD_SCRAMBLER);
    // Ordinary encrypted LCs of the call take it back as the decoder does: the verdict goes with the first.
    run_lc(opts, state, 0U, 0x00U, 0x40U, 1U, 0U, LC_EMBEDDED);
    run_lc(opts, state, 0U, 0x00U, 0x40U, 1U, 0U, LC_EMBEDDED);
    assert_active_group_call(state, &call);
    assert(call.vendor_key == DSD_CALL_VENDOR_KEY_NONE);
    free_state(state);
    free(opts);
}

/* Issue #995: a PI held before the call (its RC4 key 0) is no key of a call the -9 scrambler key decrypts: the checked
   Kenwood header's verdict stands, with no key ID. */
static void
held_pi_does_not_retire_the_scrambler_verdict(void) {
    dsd_opts* opts = new_opts();
    dsd_state* state = new_state();
    state->ken_sc = 1;
    state->keyloader = 1;
    uint8_t pi[10] = {0x21, 0x10, 0x00, 0x11, 0x22, 0x33, 0x44, 0x00, 0x00, 0x00};
    state->currentslot = 0;
    dmr_pi(opts, state, pi, 1U, 0U);
    run_lc(opts, state, 1U, 0x20U, 0x40U, 1U, 0U, LC_HEADER);
    dsd_call_snapshot call;
    assert_active_group_call(state, &call);
    assert(call.crypto == DSD_CALL_CRYPTO_DECRYPTABLE && call.vendor_key == DSD_CALL_VENDOR_KEY_KENWOOD_SCRAMBLER);
    assert(!dsd_call_snapshot_key_id(&call, NULL));
    free_state(state);
    free(opts);
}

/* Issue #991: -A (or -S) loaded during a call -9 was decoding turns -9 off, and the call stays read as clear until its
   own signalling says otherwise: the second consecutive encrypted voice LC restores the live privacy bit, an LC between
   them that is no voice LC saying nothing either way. */
static void
replaced_scrambler_key_waits_for_the_calls_lcs(void) {
    dsd_opts* opts = new_opts();
    dsd_state* state = new_state();
    assert(ken_dmr_scrambler_key_load_checked(state, "12345", 0) == DSD_KEY_LOAD_OK);
    run_lc(opts, state, 1U, 0x20U, 0x40U, 1U, 0U, LC_HEADER);
    assert(state->dmr_so == 0x00U && dmr_enc_class_established_clear(state, 0U));

    assert(anytone_bp_key_load_checked(state, "1234", 0) == DSD_KEY_LOAD_OK);
    assert(state->ken_sc == 0 && state->any_bp == 1);
    assert(state->dmr_so == 0x00U); // the replacement itself does not bring the bit back
    run_lc(opts, state, 1U, 0x20U, 0x40U, 1U, 0U, LC_EMBEDDED);
    assert(state->dmr_so == 0x00U);
    uint8_t alias[80];
    build_lc(alias, 0U, 0x04U, 0x00U, 0x40U); /* a talker alias header */
    uint32_t irr = 0U;
    dmr_flco(opts, state, alias, 1U, &irr, LC_EMBEDDED);
    assert(state->dmr_so == 0x00U);
    run_lc(opts, state, 1U, 0x20U, 0x40U, 1U, 0U, LC_EMBEDDED);
    assert(state->dmr_so == 0x40U && dmr_enc_class_established_enc(state, 0U));

    free_state(state);
    free(opts);
}

int
main(void) {
    scalar_key_without_scrambler_key_unchanged();
    other_fid20_lcs_unchanged();
    scrambler_key_records_decryptable_call();
    scrambler_verdict_is_recorded();
    held_pi_does_not_retire_the_scrambler_verdict();
    ras_accepted_kenwood_header_records_clear();
    established_encryption_keeps_the_decoders_record();
    replaced_scrambler_key_waits_for_the_calls_lcs();
    printf("DMR_KENWOOD_SCRAMBLER: OK\n");
    return 0;
}
