// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* Shared Phase 1/Phase 2 crypto resolution and slot-isolation regressions. */

#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/csv_import.h>
#include <dsd-neo/core/events.h>
#include <dsd-neo/core/keyring.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/p25p2_playout.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/protocol/p25/p25_crypto.h>
#include <dsd-neo/protocol/p25/p25_trunk_sm.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/signal_search_hooks.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "test_support.h"

static int
expect_int(const char* tag, long long got, long long want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "%s: got %lld want %lld\n", tag, got, want);
        return 1;
    }
    return 0;
}

static int
expect_u64(const char* tag, uint64_t got, uint64_t want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "%s: got 0x%016llX want 0x%016llX\n", tag, (unsigned long long)got,
                    (unsigned long long)want);
        return 1;
    }
    return 0;
}

static int
bytes_are_zero(const void* ptr, size_t size) {
    const unsigned char* bytes = (const unsigned char*)ptr;
    for (size_t i = 0; i < size; i++) {
        if (bytes[i] != 0U) {
            return 0;
        }
    }
    return 1;
}

static void
reset_fixture(dsd_opts* opts, dsd_state* state) {
    dsd_state_ext_free_all(state);
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    opts->trunk_tune_enc_calls = 1;
    opts->dmr_mute_encL = 1;
    opts->dmr_mute_encR = 1;
}

static int
begin_p1_call_with_protocol(dsd_state* state, int protocol, uint16_t service_options) {
    const dsd_call_observation observation = {
        .protocol = protocol,
        .slot = 0U,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = 3069U,
        .policy_target_id = 3069U,
        .ota_source_id = 101U,
        .service_options = service_options,
        .has_service_metadata = 1U,
    };
    return dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN);
}

static int
begin_p1_call(dsd_state* state, uint16_t service_options) {
    return begin_p1_call_with_protocol(state, DSD_SYNC_P25P1_POS, service_options);
}

static int
expect_p1_service(const char* tag, const dsd_state* state, uint16_t service_options) {
    dsd_call_snapshot call;
    if (dsd_call_state_get(state, 0U, &call) <= 0 || call.phase != DSD_CALL_PHASE_ACTIVE
        || call.protocol != DSD_SYNC_P25P1_POS) {
        DSD_FPRINTF(stderr, "%s: missing active canonical P25 Phase 1 call\n", tag);
        return 1;
    }
    return expect_int(tag, call.service_options, service_options);
}

static int
test_phase1_resolution_opens_anonymous_call(void) {
    static dsd_opts opts;
    static dsd_state state;
    static Event_History_I history[2];
    reset_fixture(&opts, &state);
    DSD_MEMSET(history, 0, sizeof(history));
    init_event_history(&history[0], 0, 255);
    init_event_history(&history[1], 0, 255);
    state.event_history_s = history;
    state.synctype = DSD_SYNC_P25P1_NEG;

    const uint64_t mi = UINT64_C(0x0102030405060708);
    int rc = 0;
    rc |= expect_int("late-entry P1 metadata resolves blocked",
                     p25_crypto_resolve(&opts, &state, DSD_P25_CRYPTO_PHASE1, 0, 0x81, 0x2345, mi, 0),
                     DSD_P25_CRYPTO_BLOCKED);

    dsd_call_snapshot call;
    rc |= expect_int("late-entry P1 opens canonical call", dsd_call_state_get(&state, 0U, &call), 1);
    rc |= expect_int("late-entry P1 call is active", call.phase, DSD_CALL_PHASE_ACTIVE);
    rc |= expect_int("late-entry P1 preserves inverted sync", call.protocol, DSD_SYNC_P25P1_NEG);
    rc |= expect_int("late-entry P1 call is anonymous voice", call.kind, DSD_CALL_KIND_VOICE);
    rc |= expect_int("late-entry P1 canonical crypto", call.crypto, DSD_CALL_CRYPTO_ENCRYPTED);
    rc |= expect_int("late-entry P1 canonical ALGID", call.algid, 0x81);
    rc |= expect_int("late-entry P1 canonical KID", call.kid, 0x2345);
    rc |= expect_u64("late-entry P1 canonical MI", call.mi, mi);
    rc |= expect_int("late-entry P1 canonical audio gate", call.audio_permitted, 0);
    rc |= expect_int("late-entry P1 synchronizes event tracking",
                     history[0].Event_History_Items[0].event_string[0] != '\0', 1);
    const uint64_t anonymous_epoch = call.epoch;

    const dsd_call_observation identity = {
        .protocol = DSD_SYNC_P25P1_NEG,
        .slot = 0U,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = 3069U,
        .policy_target_id = 3069U,
        .ota_source_id = 101U,
        .service_options = 0x40U,
        .has_service_metadata = 1U,
    };
    rc |= expect_int("late-entry P1 identity enriches anonymous epoch",
                     dsd_call_state_observe(&state, &identity, DSD_CALL_BOUNDARY_CONTINUE), 0);
    rc |= expect_int("late-entry P1 enriched call remains available", dsd_call_state_get(&state, 0U, &call), 1);
    rc |= expect_u64("late-entry P1 enrichment preserves epoch", call.epoch, anonymous_epoch);
    rc |= expect_int("late-entry P1 enrichment applies target", call.ota_target_id, 3069);
    rc |= expect_int("late-entry P1 enrichment preserves crypto", call.crypto, DSD_CALL_CRYPTO_ENCRYPTED);

    reset_fixture(&opts, &state);
    state.synctype = DSD_SYNC_P25P2_POS;
    rc |= expect_int("Phase 2 resolution remains assignment-owned",
                     p25_crypto_resolve(&opts, &state, DSD_P25_CRYPTO_PHASE2, 0, 0x81, 0x2345, mi, 0),
                     DSD_P25_CRYPTO_BLOCKED);
    rc |= expect_int("Phase 2 crypto does not invent a call", dsd_call_state_get(&state, 0U, &call), 0);
    return rc;
}

static int
test_phase1_resolution_replaces_foreign_call(void) {
    static dsd_opts opts;
    static dsd_state state;
    static Event_History_I history[2];
    static const int foreign_protocols[] = {
        DSD_SYNC_DMR_BS_VOICE_POS,
        DSD_SYNC_P25P2_POS,
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof(foreign_protocols) / sizeof(foreign_protocols[0]); i++) {
        reset_fixture(&opts, &state);
        DSD_MEMSET(history, 0, sizeof(history));
        init_event_history(&history[0], 0, 255);
        init_event_history(&history[1], 0, 255);
        state.event_history_s = history;

        const int foreign_protocol = foreign_protocols[i];
        rc |= expect_int("foreign call starts", begin_p1_call_with_protocol(&state, foreign_protocol, 0x40U), 1);
        dsd_event_sync_slot(&opts, &state, 0U);

        dsd_call_snapshot call;
        rc |= expect_int("foreign call is available", dsd_call_state_get(&state, 0U, &call), 1);
        const uint64_t foreign_epoch = call.epoch;
        rc |= expect_int("foreign event is attributed to its protocol", history[0].Event_History_Items[0].systype,
                         foreign_protocol);

        state.synctype = DSD_SYNC_P25P1_NEG;
        const uint64_t mi = UINT64_C(0x2122232425262728);
        rc |= expect_int("direct-transition P1 metadata resolves blocked",
                         p25_crypto_resolve(&opts, &state, DSD_P25_CRYPTO_PHASE1, 0, 0x81, 0x3456, mi, 0),
                         DSD_P25_CRYPTO_BLOCKED);

        rc |= expect_int("direct-transition P1 call is available", dsd_call_state_get(&state, 0U, &call), 1);
        rc |= expect_int("direct-transition P1 starts a new epoch", call.epoch != foreign_epoch, 1);
        rc |= expect_int("direct-transition P1 owns canonical call", call.protocol, DSD_SYNC_P25P1_NEG);
        rc |= expect_int("direct-transition P1 call is anonymous voice", call.kind, DSD_CALL_KIND_VOICE);
        rc |= expect_int("direct-transition P1 clears foreign target", call.ota_target_id, 0);
        rc |= expect_int("direct-transition P1 clears foreign source", call.ota_source_id, 0);
        rc |= expect_int("direct-transition P1 records ALGID", call.algid, 0x81);
        rc |= expect_int("direct-transition P1 records KID", call.kid, 0x3456);
        rc |= expect_u64("direct-transition P1 records MI", call.mi, mi);

        rc |= expect_int("direct-transition event is attributed to P1", history[0].Event_History_Items[0].systype,
                         DSD_SYNC_P25P1_NEG);
        rc |= expect_int("direct-transition event records ALGID", history[0].Event_History_Items[0].enc_alg, 0x81);
        rc |= expect_int("direct-transition event records KID", history[0].Event_History_Items[0].enc_key, 0x3456);
        rc |= expect_u64("direct-transition event records MI", history[0].Event_History_Items[0].mi, mi);
        rc |= expect_int("foreign event remains attributed to its protocol", history[0].Event_History_Items[1].systype,
                         foreign_protocol);
    }
    return rc;
}

static int
test_phase1_pending_identity_starts_one_new_epoch(void) {
    static dsd_opts opts;
    static dsd_state state;
    reset_fixture(&opts, &state);

    int rc = 0;
    rc |= expect_int("retained carrier starts known P1 call", begin_p1_call(&state, 0x40U), 1);
    rc |= expect_int(
        "retained carrier resolves prior crypto",
        p25_crypto_resolve(NULL, &state, DSD_P25_CRYPTO_PHASE1, 0, 0x81, 0x1111, UINT64_C(0x0102030405060708), 3069),
        DSD_P25_CRYPTO_BLOCKED);

    dsd_call_snapshot call;
    rc |= expect_int("retained carrier prior call available", dsd_call_state_get(&state, 0U, &call), 1);
    const uint64_t prior_epoch = call.epoch;
    rc |= expect_int("retained carrier prior target", call.ota_target_id, 3069);
    rc |= expect_int("retained carrier prior source", call.ota_source_id, 101);

    state.p25_p1_identity_pending = 1;
    state.p25_p1_identity_epoch_started = 0;
    rc |= expect_int(
        "pending-identity HDU resolves new crypto",
        p25_crypto_resolve(NULL, &state, DSD_P25_CRYPTO_PHASE1, 0, 0x84, 0x2222, UINT64_C(0x1112131415161718), 3069),
        DSD_P25_CRYPTO_BLOCKED);
    rc |= expect_int("pending-identity call available", dsd_call_state_get(&state, 0U, &call), 1);
    rc |= expect_int("pending-identity HDU starts new epoch", call.epoch != prior_epoch, 1);
    const uint64_t pending_epoch = call.epoch;
    rc |= expect_int("pending-identity epoch is anonymous target", call.ota_target_id, 0);
    rc |= expect_int("pending-identity epoch is anonymous source", call.ota_source_id, 0);
    rc |= expect_int("pending-identity epoch records ALGID", call.algid, 0x84);
    rc |= expect_int("pending-identity epoch records KID", call.kid, 0x2222);

    rc |= expect_int(
        "repeat pending crypto remains blocked",
        p25_crypto_resolve(NULL, &state, DSD_P25_CRYPTO_PHASE1, 0, 0x84, 0x2222, UINT64_C(0x1112131415161718), 3069),
        DSD_P25_CRYPTO_BLOCKED);
    rc |= expect_int("repeat pending crypto call available", dsd_call_state_get(&state, 0U, &call), 1);
    rc |= expect_u64("repeat pending crypto keeps epoch", call.epoch, pending_epoch);

    const dsd_call_observation identity = {
        .protocol = DSD_SYNC_P25P1_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = 3069U,
        .policy_target_id = 3069U,
        .ota_source_id = 101U,
        .service_options = 0x40U,
        .has_service_metadata = 1U,
    };
    rc |= expect_int("repeated LCW identity enriches pending epoch",
                     dsd_call_state_observe(&state, &identity, DSD_CALL_BOUNDARY_CONTINUE), 0);
    rc |= expect_int("enriched pending call available", dsd_call_state_get(&state, 0U, &call), 1);
    rc |= expect_u64("repeated LCW identity keeps pending epoch", call.epoch, pending_epoch);
    rc |= expect_int("repeated LCW identity sets target", call.ota_target_id, 3069);
    rc |= expect_int("repeated LCW identity sets source", call.ota_source_id, 101);
    return rc;
}

static int
test_explicit_audio_unmute_respects_lockout(void) {
    static dsd_opts opts;
    static dsd_state state;
    reset_fixture(&opts, &state);
    state.p25_crypto_state[0] = DSD_P25_CRYPTO_BLOCKED;
    state.p25_crypto_state[1] = DSD_P25_CRYPTO_ENCRYPTED_PENDING;

    int rc = 0;
    rc |= expect_int("encrypted follow defaults to muted", p25_crypto_audio_permitted(&opts, &state, 0), 0);

    opts.unmute_encrypted_p25 = 1;
    rc |= expect_int("P25 explicit unmute permits blocked audio", p25_crypto_audio_permitted(&opts, &state, 0), 1);

    opts.unmute_encrypted_p25 = 0;
    opts.reverse_mute = 1;
    rc |= expect_int("reverse mute permits blocked audio", p25_crypto_audio_permitted(&opts, &state, 0), 1);

    opts.unmute_encrypted_p25 = 1;
    opts.trunk_tune_enc_calls = 0;
    rc |= expect_int("lockout probe overrides explicit unmute", p25_crypto_audio_permitted(&opts, &state, 0), 0);

    state.p25_crypto_state[0] = DSD_P25_CRYPTO_CLEAR;
    rc |= expect_int("lockout still permits classified clear audio", p25_crypto_audio_permitted(&opts, &state, 0), 1);
    return rc;
}

static int
test_phase1_resolution_does_not_override_phase2_gate(void) {
    static dsd_opts opts;
    static dsd_state state;
    reset_fixture(&opts, &state);

    int rc = 0;
    state.p25_p1_hdu_crypto_fresh = 1;
    p25_crypto_begin_voice_call(&state, DSD_P25_CRYPTO_PHASE1, 0, 0x40, 0);
    rc |= expect_int("P1 begin clears HDU freshness", state.p25_p1_hdu_crypto_fresh, 0);
    state.R = 0x0102030405060708ULL;
    rc |= expect_int("P1 DES key decryptable",
                     p25_crypto_resolve(&opts, &state, DSD_P25_CRYPTO_PHASE1, 0, 0x81, 0x1001, 1, 101),
                     DSD_P25_CRYPTO_DECRYPTABLE);
    rc |= expect_int("P1 resolution preserves user unmute", opts.unmute_encrypted_p25, 0);
    rc |= expect_int("P1 decryptable audio permitted", p25_crypto_audio_permitted(&opts, &state, 0), 1);

    state.p25_p1_hdu_crypto_fresh = 1;
    p25_crypto_reset_slot(&state, 0);
    rc |= expect_int("P1 reset clears HDU freshness", state.p25_p1_hdu_crypto_fresh, 0);
    state.R = 0ULL;
    p25_crypto_begin_voice_call(&state, DSD_P25_CRYPTO_PHASE2, 0, 0x40, 0);
    rc |= expect_int("P2 missing DES key blocked",
                     p25_crypto_resolve(&opts, &state, DSD_P25_CRYPTO_PHASE2, 0, 0x81, 0x1002, 2, 102),
                     DSD_P25_CRYPTO_BLOCKED);
    rc |= expect_int("P1 resolution cannot permit P2 blocked audio", p25_crypto_audio_permitted(&opts, &state, 0), 0);

    reset_fixture(&opts, &state);
    opts.unmute_encrypted_p25 = 1;
    p25_crypto_begin_voice_call(&state, DSD_P25_CRYPTO_PHASE1, 0, 0x40, 0);
    rc |= expect_int("P1 missing key blocked",
                     p25_crypto_resolve(&opts, &state, DSD_P25_CRYPTO_PHASE1, 0, 0x81, 0x1003, 3, 103),
                     DSD_P25_CRYPTO_BLOCKED);
    rc |= expect_int("P1 blocked resolution preserves explicit unmute", opts.unmute_encrypted_p25, 1);
    return rc;
}

static int
test_begin_and_sticky_unknown(void) {
    static dsd_opts opts;
    static dsd_state state;
    reset_fixture(&opts, &state);

    state.p25_p2_audio_allowed[0] = 1;
    state.fourv_counter[0] = 2;
    state.ess_b[0][0] = 1;
    state.s_l4[0][0] = 111;
    state.s_r4[0][0] = 222;

    p25_crypto_begin_voice_call(&state, DSD_P25_CRYPTO_PHASE2, 0, 0x40, 0);

    int rc = 0;
    rc |= expect_int("encrypted grant pending", state.p25_crypto_state[0], DSD_P25_CRYPTO_ENCRYPTED_PENDING);
    rc |= expect_int("encrypted grant gate", state.p25_p2_audio_allowed[0], 0);
    rc |= expect_int("encrypted grant int16 tail purged", state.s_l4[0][0], 0);
    rc |= expect_int("encrypted grant companion tail preserved", state.s_r4[0][0], 222);
    rc |= expect_int("encrypted grant ESS index preserved", state.fourv_counter[0], 2);
    rc |= expect_int("encrypted grant ESS bits preserved", state.ess_b[0][0], 1);

    state.p25_p2_audio_allowed[0] = 1;
    rc |= expect_int("ALGID zero stays pending",
                     p25_crypto_resolve(&opts, &state, DSD_P25_CRYPTO_PHASE2, 0, 0, 0, 0, 100),
                     DSD_P25_CRYPTO_ENCRYPTED_PENDING);
    rc |= expect_int("ALGID zero cannot reopen gate", state.p25_p2_audio_allowed[0], 0);

    p25_crypto_reset_slot(&state, 0);
    p25_crypto_begin_voice_call(&state, DSD_P25_CRYPTO_PHASE2, 0, 0x00, 0);
    rc |= expect_int("clear grant classified clear", state.p25_crypto_state[0], DSD_P25_CRYPTO_CLEAR);
    rc |= expect_int("clear grant waits for media policy", state.p25_p2_audio_allowed[0], 0);

    p25_crypto_reset_slot(&state, 0);
    p25_crypto_begin_voice_call(&state, DSD_P25_CRYPTO_PHASE2, 0, -1, 0);
    rc |= expect_int("unknown service grant pending", state.p25_crypto_state[0], DSD_P25_CRYPTO_ENCRYPTED_PENDING);

    p25_crypto_reset_slot(&state, 0);
    p25_crypto_begin_voice_call(&state, DSD_P25_CRYPTO_PHASE2, 0, 0x40, 1);
    rc |= expect_int("clear regroup override", state.p25_crypto_state[0], DSD_P25_CRYPTO_CLEAR);
    return rc;
}

static int
test_phase1_negative_clear_conflict_requires_corroboration(void) {
    static dsd_opts opts;
    static dsd_state state;
    reset_fixture(&opts, &state);

    int rc = 0;
    rc |= expect_int("seed inverted canonical P1 call", begin_p1_call_with_protocol(&state, DSD_SYNC_P25P1_NEG, 0x04U),
                     1);
    p25_crypto_begin_voice_call(&state, DSD_P25_CRYPTO_PHASE1, 0, 0x04, 0);
    rc |= expect_int(
        "inverted P1 clear-conflict tuple stays pending",
        p25_crypto_resolve(NULL, &state, DSD_P25_CRYPTO_PHASE1, 0, 0xA0, 0x0064, UINT64_C(0x0102030405060708), 3069),
        DSD_P25_CRYPTO_ENCRYPTED_PENDING);
    rc |= expect_int("inverted P1 clear-conflict tuple arms candidate", state.p25_p1_crypto_conflict.active, 1);
    return rc;
}

static int
test_phase1_clear_conflict_requires_corroboration(void) {
    static dsd_opts opts;
    static dsd_state state;
    reset_fixture(&opts, &state);
    opts.unmute_encrypted_p25 = 1;

    int rc = 0;
    rc |= expect_int("seed canonical P1 call", begin_p1_call(&state, 0x04U), 1);
    p25_crypto_begin_voice_call(&state, DSD_P25_CRYPTO_PHASE1, 0, 0x04, 0);
    rc |= expect_int("P1 begin stores clear grant service", state.dmr_so, 0x04);
    rc |= expect_p1_service("P1 begin preserves canonical grant service", &state, 0x04U);

    rc |= expect_int(
        "first clear-conflict tuple stays pending",
        p25_crypto_resolve(NULL, &state, DSD_P25_CRYPTO_PHASE1, 0, 0xA0, 0x0064, UINT64_C(0x0102030405060708), 3069),
        DSD_P25_CRYPTO_ENCRYPTED_PENDING);
    rc |= expect_int("first clear-conflict tuple arms candidate", state.p25_p1_crypto_conflict.active, 1);
    rc |= expect_int("clear-conflict candidate ALGID", state.p25_p1_crypto_conflict.algid, 0xA0);
    rc |= expect_int("clear-conflict candidate KID", state.p25_p1_crypto_conflict.keyid, 0x0064);
    rc |= expect_int("pending conflict is not confirmed", p25_crypto_metadata_is_confirmed_encrypted(&state, 0), 0);
    rc |=
        expect_int("pending conflict overrides explicit audio unmute", p25_crypto_audio_permitted(&opts, &state, 0), 0);

    rc |= expect_int("ALGID zero does not confirm conflict",
                     p25_crypto_resolve(NULL, &state, DSD_P25_CRYPTO_PHASE1, 0, 0, 0, 0, 3069),
                     DSD_P25_CRYPTO_ENCRYPTED_PENDING);
    rc |= expect_int("ALGID zero preserves conflict candidate", state.p25_p1_crypto_conflict.active, 1);

    rc |= expect_int(
        "different tuple replaces conflict candidate",
        p25_crypto_resolve(NULL, &state, DSD_P25_CRYPTO_PHASE1, 0, 0x84, 0x1234, UINT64_C(0x1112131415161718), 3069),
        DSD_P25_CRYPTO_ENCRYPTED_PENDING);
    rc |= expect_int("replacement candidate ALGID", state.p25_p1_crypto_conflict.algid, 0x84);
    rc |= expect_int("replacement candidate KID", state.p25_p1_crypto_conflict.keyid, 0x1234);

    rc |= expect_int(
        "matching second tuple confirms encryption",
        p25_crypto_resolve(NULL, &state, DSD_P25_CRYPTO_PHASE1, 0, 0x84, 0x1234, UINT64_C(0x2122232425262728), 3069),
        DSD_P25_CRYPTO_BLOCKED);
    rc |= expect_int("confirmed tuple clears candidate", state.p25_p1_crypto_conflict.active, 0);
    rc |= expect_int("confirmed tuple is encrypted", p25_crypto_metadata_is_confirmed_encrypted(&state, 0), 1);
    rc |= expect_int("confirmed blocked tuple restores configured unmute", p25_crypto_audio_permitted(&opts, &state, 0),
                     1);

    p25_crypto_begin_voice_call(&state, DSD_P25_CRYPTO_PHASE1, 0, 0x04, 0);
    (void)p25_crypto_resolve(NULL, &state, DSD_P25_CRYPTO_PHASE1, 0, 0xA0, 0x0064, UINT64_C(0x3132333435363738), 3069);
    rc |= expect_int(
        "clear ALGID resolves quarantined tuple",
        p25_crypto_resolve(NULL, &state, DSD_P25_CRYPTO_PHASE1, 0, 0x80, 0, UINT64_C(0x4142434445464748), 3069),
        DSD_P25_CRYPTO_CLEAR);
    rc |= expect_int("clear ALGID clears candidate", state.p25_p1_crypto_conflict.active, 0);

    p25_crypto_begin_voice_call(&state, DSD_P25_CRYPTO_PHASE1, 0, 0x04, 0);
    state.p25_p1_identity_pending = 1;
    rc |= expect_int(
        "identity-pending tuple remains authoritative until LCW",
        p25_crypto_resolve(NULL, &state, DSD_P25_CRYPTO_PHASE1, 0, 0xA0, 0x0064, UINT64_C(0x5152535455565758), 3069),
        DSD_P25_CRYPTO_BLOCKED);
    rc |= expect_int("identity-pending tuple does not use stale clear service", state.p25_p1_crypto_conflict.active, 0);
    state.p25_p1_identity_pending = 0;
    state.p25_p1_identity_epoch_started = 0;
    const dsd_call_observation accepted_clear_identity = {
        .protocol = DSD_SYNC_P25P1_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = 3069U,
        .policy_target_id = 3069U,
        .ota_source_id = 101U,
        .service_options = 0x04U,
        .has_service_metadata = 1U,
    };
    rc |= expect_int("accepted clear LCW enriches pending epoch",
                     dsd_call_state_observe(&state, &accepted_clear_identity, DSD_CALL_BOUNDARY_CONTINUE), 0);
    rc |= expect_int("accepted clear LCW defers retained tuple", p25_crypto_p1_defer_clear_conflict(&state, 0x04), 1);
    rc |= expect_int("retained tuple becomes pending", state.p25_crypto_state[0], DSD_P25_CRYPTO_ENCRYPTED_PENDING);

    p25_crypto_reset_slot(&state, 0);
    rc |= expect_int("slot reset clears conflict", state.p25_p1_crypto_conflict.active, 0);
    rc |= expect_int(
        "Phase 2 bypasses Phase 1 conflict policy",
        p25_crypto_resolve(NULL, &state, DSD_P25_CRYPTO_PHASE2, 0, 0xA0, 0x0064, UINT64_C(0x6162636465666768), 3069),
        DSD_P25_CRYPTO_BLOCKED);
    rc |= expect_int("Phase 2 leaves P1 candidate clear", state.p25_p1_crypto_conflict.active, 0);

    state.p25_p1_crypto_conflict.active = 1U;
    state.p25_p1_crypto_conflict.algid = 0xA0U;
    state.p25_p1_crypto_conflict.keyid = 0x0064U;
    state.R = UINT64_C(0x0102030405060708);
    p25_crypto_begin_voice_call(&state, DSD_P25_CRYPTO_PHASE2, 0, 0x40, 0);
    rc |= expect_int("Phase 2 begin clears retained P1 candidate", state.p25_p1_crypto_conflict.active, 0);
    rc |= expect_int(
        "Phase 2 decryptable tuple after retained candidate",
        p25_crypto_resolve(NULL, &state, DSD_P25_CRYPTO_PHASE2, 0, 0x81, 0x1001, UINT64_C(0x7172737475767778), 3069),
        DSD_P25_CRYPTO_DECRYPTABLE);
    rc |= expect_int("Phase 2 metadata is not suppressed by retained P1 candidate",
                     p25_crypto_metadata_is_confirmed_encrypted(&state, 0), 1);
    rc |= expect_int("Phase 2 decryptable audio is not suppressed by retained P1 candidate",
                     p25_crypto_audio_permitted(&opts, &state, 0), 1);

    state.p25_p1_crypto_conflict.active = 1U;
    state.p25_p1_crypto_conflict.algid = 0x84U;
    state.p25_p1_crypto_conflict.keyid = 0x1234U;
    rc |= expect_int(
        "Phase 2 resolve clears retained P1 candidate without begin",
        p25_crypto_resolve(NULL, &state, DSD_P25_CRYPTO_PHASE2, 0, 0x80, 0, UINT64_C(0x8182838485868788), 3069),
        DSD_P25_CRYPTO_CLEAR);
    rc |= expect_int("Phase 2 resolve retired retained P1 candidate", state.p25_p1_crypto_conflict.active, 0);
    rc |= expect_int("Phase 2 clear audio survives retained P1 candidate", p25_crypto_audio_permitted(&opts, &state, 0),
                     1);

    p25_crypto_begin_voice_call(&state, DSD_P25_CRYPTO_PHASE1, 0, -1, 0);
    rc |= expect_int("unknown P1 service clears stale grant bits", state.dmr_so, 0);
    rc |= expect_p1_service("unknown crypto hint does not erase canonical service", &state, 0x04U);
    dsd_state_ext_free_all(&state);
    return rc;
}

static int
begin_p2_call(dsd_state* state, uint8_t slot, uint16_t service_options, uint8_t has_service_metadata) {
    const dsd_call_observation observation = {
        .protocol = DSD_SYNC_P25P2_POS,
        .slot = slot,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = 50061U,
        .policy_target_id = 50061U,
        .ota_source_id = 5200006U,
        .service_options = service_options,
        .has_service_metadata = has_service_metadata,
    };
    return dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN);
}

static int
test_phase2_clear_conflict_requires_corroboration(void) {
    static dsd_opts opts;
    static dsd_state state;
    reset_fixture(&opts, &state);

    int rc = 0;
    rc |= expect_int("seed canonical clear P2 call", begin_p2_call(&state, 0U, 0x04U, 1U), 1);
    p25_crypto_begin_voice_call(&state, DSD_P25_CRYPTO_PHASE2, 0, 0x04, 0);
    rc |= expect_int("clear grant classified clear", state.p25_crypto_state[0], DSD_P25_CRYPTO_CLEAR);

    // A single FEC-accepted ESS can still carry an undetected corruption, and
    // BLOCKED ends the call and releases the channel under encryption lockout.
    rc |= expect_int(
        "first non-clear tuple against clear service stays pending",
        p25_crypto_resolve(NULL, &state, DSD_P25_CRYPTO_PHASE2, 0, 0x13, 0x2222, UINT64_C(0x0102030405060708), 50061),
        DSD_P25_CRYPTO_ENCRYPTED_PENDING);
    rc |= expect_int("first tuple arms P2 conflict", state.p25_p2_crypto_conflict[0].active, 1);
    rc |= expect_int("P2 conflict candidate ALGID", state.p25_p2_crypto_conflict[0].algid, 0x13);
    rc |= expect_int("pending P2 conflict is not confirmed", p25_crypto_metadata_is_confirmed_encrypted(&state, 0), 0);

    // Random corruption keeps producing different tuples and never confirms.
    rc |= expect_int(
        "different tuple replaces P2 candidate",
        p25_crypto_resolve(NULL, &state, DSD_P25_CRYPTO_PHASE2, 0, 0x37, 0x3333, UINT64_C(0x1112131415161718), 50061),
        DSD_P25_CRYPTO_ENCRYPTED_PENDING);
    rc |= expect_int("replacement P2 candidate ALGID", state.p25_p2_crypto_conflict[0].algid, 0x37);

    // A clear ESS retires the quarantine and reopens audio.
    rc |=
        expect_int("clear ALGID resolves quarantined P2 tuple",
                   p25_crypto_resolve(NULL, &state, DSD_P25_CRYPTO_PHASE2, 0, 0x80, 0, 0, 50061), DSD_P25_CRYPTO_CLEAR);
    rc |= expect_int("clear ALGID clears P2 candidate", state.p25_p2_crypto_conflict[0].active, 0);

    // A genuinely encrypted transmission repeats its tuple every ESS.
    rc |= expect_int(
        "first AES tuple stays pending",
        p25_crypto_resolve(NULL, &state, DSD_P25_CRYPTO_PHASE2, 0, 0x84, 0x026C, UINT64_C(0x2122232425262728), 50061),
        DSD_P25_CRYPTO_ENCRYPTED_PENDING);
    rc |= expect_int(
        "matching second AES tuple confirms encryption",
        p25_crypto_resolve(NULL, &state, DSD_P25_CRYPTO_PHASE2, 0, 0x84, 0x026C, UINT64_C(0x3132333435363738), 50061),
        DSD_P25_CRYPTO_BLOCKED);
    rc |= expect_int("confirmed tuple clears P2 candidate", state.p25_p2_crypto_conflict[0].active, 0);
    rc |= expect_int("confirmed P2 tuple is encrypted", p25_crypto_metadata_is_confirmed_encrypted(&state, 0), 1);

    // A decryptable tuple never waits for corroboration.
    p25_crypto_begin_voice_call(&state, DSD_P25_CRYPTO_PHASE2, 0, 0x04, 0);
    state.R = UINT64_C(0x0102030405060708);
    rc |= expect_int(
        "decryptable tuple bypasses P2 quarantine",
        p25_crypto_resolve(NULL, &state, DSD_P25_CRYPTO_PHASE2, 0, 0x81, 0x1001, UINT64_C(0x4142434445464748), 50061),
        DSD_P25_CRYPTO_DECRYPTABLE);
    state.R = 0ULL;

    // Without explicit-clear service metadata a single non-clear tuple remains
    // authoritative (late entry, encrypted grants, conventional traffic).
    reset_fixture(&opts, &state);
    rc |= expect_int("seed service-less P2 call", begin_p2_call(&state, 0U, 0U, 0U), 1);
    p25_crypto_begin_voice_call(&state, DSD_P25_CRYPTO_PHASE2, 0, -1, 0);
    rc |= expect_int(
        "service-less P2 tuple blocks on one observation",
        p25_crypto_resolve(NULL, &state, DSD_P25_CRYPTO_PHASE2, 0, 0x84, 0x026C, UINT64_C(0x5152535455565758), 50061),
        DSD_P25_CRYPTO_BLOCKED);
    rc |= expect_int("service-less P2 tuple arms no candidate", state.p25_p2_crypto_conflict[0].active, 0);

    // Slot isolation: a slot 1 quarantine never leaks into slot 0.
    reset_fixture(&opts, &state);
    rc |= expect_int("seed canonical clear P2 call on slot 1", begin_p2_call(&state, 1U, 0x04U, 1U), 1);
    p25_crypto_begin_voice_call(&state, DSD_P25_CRYPTO_PHASE2, 1, 0x04, 0);
    rc |= expect_int(
        "slot 1 non-clear tuple stays pending",
        p25_crypto_resolve(NULL, &state, DSD_P25_CRYPTO_PHASE2, 1, 0x13, 0x2222, UINT64_C(0x6162636465666768), 50061),
        DSD_P25_CRYPTO_ENCRYPTED_PENDING);
    rc |= expect_int("slot 1 candidate armed", state.p25_p2_crypto_conflict[1].active, 1);
    rc |= expect_int("slot 0 candidate untouched", state.p25_p2_crypto_conflict[0].active, 0);
    p25_crypto_reset_slot(&state, 1);
    rc |= expect_int("slot reset clears P2 candidate", state.p25_p2_crypto_conflict[1].active, 0);

    dsd_state_ext_free_all(&state);
    return rc;
}

static int
test_expire_pending_returns_slot_to_unclassified(void) {
    static dsd_opts opts;
    static dsd_state state;
    reset_fixture(&opts, &state);
    opts.trunk_tune_enc_calls = 0;

    int rc = 0;
    p25_crypto_begin_voice_call(&state, DSD_P25_CRYPTO_PHASE2, 0, -1, 0);
    rc |= expect_int("unknown service grant pending", state.p25_crypto_state[0], DSD_P25_CRYPTO_ENCRYPTED_PENDING);

    // The classification window lapsing is absence of evidence, not an
    // encryption verdict: the slot returns to unclassified, never to blocked.
    p25_crypto_expire_pending(&state, 0);
    rc |= expect_int("expired pending returns to unknown", state.p25_crypto_state[0], DSD_P25_CRYPTO_UNKNOWN);
    rc |= expect_int("expired pending keeps audio gated", p25_crypto_audio_permitted(&opts, &state, 0), 0);

    // Classified slots are untouched.
    state.p25_crypto_state[0] = DSD_P25_CRYPTO_CLEAR;
    p25_crypto_expire_pending(&state, 0);
    rc |= expect_int("expire leaves clear classification", state.p25_crypto_state[0], DSD_P25_CRYPTO_CLEAR);
    state.p25_crypto_state[0] = DSD_P25_CRYPTO_BLOCKED;
    p25_crypto_expire_pending(&state, 0);
    rc |= expect_int("expire leaves blocked classification", state.p25_crypto_state[0], DSD_P25_CRYPTO_BLOCKED);

    // An armed quarantine candidate dies with its classification window: the
    // next transmission must not corroborate against a tuple from the expired
    // epoch.
    reset_fixture(&opts, &state);
    rc |= expect_int("seed clear P2 call before expiry", begin_p2_call(&state, 0U, 0x04U, 1U), 1);
    p25_crypto_begin_voice_call(&state, DSD_P25_CRYPTO_PHASE2, 0, 0x04, 0);
    rc |= expect_int(
        "non-clear tuple quarantined before expiry",
        p25_crypto_resolve(NULL, &state, DSD_P25_CRYPTO_PHASE2, 0, 0x13, 0x2222, UINT64_C(0x0102030405060708), 50061),
        DSD_P25_CRYPTO_ENCRYPTED_PENDING);
    rc |= expect_int("quarantine armed before expiry", state.p25_p2_crypto_conflict[0].active, 1);
    p25_crypto_expire_pending(&state, 0);
    rc |= expect_int("expiry returns quarantined slot to unknown", state.p25_crypto_state[0], DSD_P25_CRYPTO_UNKNOWN);
    rc |= expect_int("expiry clears quarantine candidate", state.p25_p2_crypto_conflict[0].active, 0);

    dsd_state_ext_free_all(&state);
    return rc;
}

static int
test_algorithm_and_manual_key_resolution(void) {
    static dsd_opts opts;
    static dsd_state state;
    reset_fixture(&opts, &state);

    int rc = 0;
    p25_crypto_begin_voice_call(&state, DSD_P25_CRYPTO_PHASE2, 0, -1, 0);
    rc |=
        expect_int("definitive clear ALGID",
                   p25_crypto_resolve(&opts, &state, DSD_P25_CRYPTO_PHASE2, 0, 0x80, 0, 0, 101), DSD_P25_CRYPTO_CLEAR);
    rc |= expect_int("clear classification", state.p25_crypto_state[0], DSD_P25_CRYPTO_CLEAR);
    rc |= expect_int("clear preserves user mute setting", opts.unmute_encrypted_p25, 0);
    state.p25_p2_audio_allowed[0] = 1;
    rc |= expect_int("ALGID zero preserves definitive clear",
                     p25_crypto_resolve(&opts, &state, DSD_P25_CRYPTO_PHASE2, 0, 0, 0, 0, 101), DSD_P25_CRYPTO_CLEAR);
    rc |= expect_int("ALGID zero preserves clear gate", state.p25_p2_audio_allowed[0], 1);

    p25_crypto_begin_voice_call(&state, DSD_P25_CRYPTO_PHASE2, 0, 0x40, 0);
    rc |= expect_int("missing DES key blocked",
                     p25_crypto_resolve(&opts, &state, DSD_P25_CRYPTO_PHASE2, 0, 0x81, 0x1001, 1, 101),
                     DSD_P25_CRYPTO_BLOCKED);
    rc |= expect_int("missing key gate", state.p25_p2_audio_allowed[0], 0);

    state.R = 0x0102030405060708ULL;
    rc |= expect_int("manual DES key decryptable",
                     p25_crypto_resolve(&opts, &state, DSD_P25_CRYPTO_PHASE2, 0, 0x81, 0x1001, 2, 101),
                     DSD_P25_CRYPTO_DECRYPTABLE);
    state.p25_p2_audio_allowed[0] = 1;
    rc |= expect_int("ALGID zero preserves decryptable state",
                     p25_crypto_resolve(&opts, &state, DSD_P25_CRYPTO_PHASE2, 0, 0, 0, 0, 101),
                     DSD_P25_CRYPTO_DECRYPTABLE);
    rc |= expect_int("ALGID zero preserves decryptable gate", state.p25_p2_audio_allowed[0], 1);
    rc |= expect_int("ALGID zero preserves decryptable key id", state.payload_keyid, 0x1001);
    state.R = 0x0000001122334455ULL;
    rc |= expect_int("manual RC4 key decryptable",
                     p25_crypto_resolve(&opts, &state, DSD_P25_CRYPTO_PHASE2, 0, 0xAA, 0x1002, 3, 101),
                     DSD_P25_CRYPTO_DECRYPTABLE);
    rc |= expect_int("P1 manual RC4 key decryptable",
                     p25_crypto_resolve(&opts, &state, DSD_P25_CRYPTO_PHASE1, 0, 0xAA, 0x1002, 3, 101),
                     DSD_P25_CRYPTO_DECRYPTABLE);

    state.aes_key_loaded[0] = 1;
    state.aes_key_segments[0] = 1U;
    rc |= expect_int("incomplete AES-128 blocked",
                     p25_crypto_resolve(&opts, &state, DSD_P25_CRYPTO_PHASE2, 0, 0x89, 0x1003, 4, 101),
                     DSD_P25_CRYPTO_BLOCKED);
    state.aes_key_segments[0] = 2U;
    rc |= expect_int("manual AES-128 decryptable",
                     p25_crypto_resolve(&opts, &state, DSD_P25_CRYPTO_PHASE2, 0, 0x89, 0x1003, 5, 101),
                     DSD_P25_CRYPTO_DECRYPTABLE);
    state.aes_key_segments[0] = 3U;
    rc |= expect_int("incomplete AES-256 blocked",
                     p25_crypto_resolve(&opts, &state, DSD_P25_CRYPTO_PHASE2, 0, 0x84, 0x1004, 6, 101),
                     DSD_P25_CRYPTO_BLOCKED);
    state.aes_key_segments[0] = 4U;
    rc |= expect_int("manual AES-256 decryptable",
                     p25_crypto_resolve(&opts, &state, DSD_P25_CRYPTO_PHASE2, 0, 0x84, 0x1004, 7, 101),
                     DSD_P25_CRYPTO_DECRYPTABLE);
    rc |= expect_int("P1 manual AES-256 decryptable",
                     p25_crypto_resolve(&opts, &state, DSD_P25_CRYPTO_PHASE1, 0, 0x84, 0x1004, 7, 101),
                     DSD_P25_CRYPTO_DECRYPTABLE);

    state.R = 0x0123456789ABCDEFULL;
    rc |= expect_int("P2 DES-XL unsupported",
                     p25_crypto_resolve(&opts, &state, DSD_P25_CRYPTO_PHASE2, 0, 0x9F, 0x1005, 8, 101),
                     DSD_P25_CRYPTO_BLOCKED);
    rc |= expect_int("P1 DES-XL decryptable",
                     p25_crypto_resolve(&opts, &state, DSD_P25_CRYPTO_PHASE1, 0, 0x9F, 0x1005, 9, 101),
                     DSD_P25_CRYPTO_DECRYPTABLE);
    rc |= expect_int("P1 decryptable preserves user mute setting", opts.unmute_encrypted_p25, 0);

    state.aes_key_loaded[0] = 1;
    state.aes_key_segments[0] = 3U;
    rc |= expect_int("P1 TDEA decryptable",
                     p25_crypto_resolve(&opts, &state, DSD_P25_CRYPTO_PHASE1, 0, 0x83, 0x1006, 10, 101),
                     DSD_P25_CRYPTO_DECRYPTABLE);
    rc |= expect_int("P2 TDEA unsupported",
                     p25_crypto_resolve(&opts, &state, DSD_P25_CRYPTO_PHASE2, 0, 0x83, 0x1006, 11, 101),
                     DSD_P25_CRYPTO_BLOCKED);
    rc |= expect_int("unknown algorithm blocked",
                     p25_crypto_resolve(&opts, &state, DSD_P25_CRYPTO_PHASE1, 0, 0x82, 0x1007, 12, 101),
                     DSD_P25_CRYPTO_BLOCKED);
    return rc;
}

static int
test_imported_key_activation_is_slot_aware(void) {
    static dsd_opts opts;
    static dsd_state state;
    reset_fixture(&opts, &state);
    state.keyloader = 1;

    const int des_kid = 0x1234;
    state.rkey_array[des_kid] = 0x0102030405060708ULL;
    state.rkey_array_loaded[des_kid] = 1U;

    int rc = 0;
    rc |= expect_int("imported slot0 DES decryptable",
                     p25_crypto_resolve(&opts, &state, DSD_P25_CRYPTO_PHASE2, 0, 0x81, des_kid, 0x1111, 200),
                     DSD_P25_CRYPTO_DECRYPTABLE);
    rc |= expect_int("P1 imported slot0 DES decryptable",
                     p25_crypto_resolve(&opts, &state, DSD_P25_CRYPTO_PHASE1, 0, 0x81, des_kid, 0x1111, 200),
                     DSD_P25_CRYPTO_DECRYPTABLE);
    rc |= expect_u64("imported slot0 scalar activated", state.R, 0x0102030405060708ULL);
    rc |= expect_u64("imported slot0 does not alter slot1", state.RR, 0ULL);

    const int aes_kid = 0x2345;
    state.rkey_array[aes_kid] = 0x1111222233334444ULL;
    state.rkey_array_loaded[aes_kid] = 1U;
    state.rkey_array[aes_kid + 0x101] = 0x5555666677778888ULL;
    state.rkey_array_loaded[aes_kid + 0x101] = 1U;
    rc |= expect_int("imported slot1 AES-128 decryptable",
                     p25_crypto_resolve(&opts, &state, DSD_P25_CRYPTO_PHASE2, 1, 0x89, aes_kid, 0x2222, 201),
                     DSD_P25_CRYPTO_DECRYPTABLE);
    rc |= expect_u64("imported slot1 AES word 1", state.A1[1], 0x1111222233334444ULL);
    rc |= expect_u64("imported slot1 AES word 2", state.A2[1], 0x5555666677778888ULL);
    rc |= expect_int("imported slot1 AES segment count", state.aes_key_segments[1], 2);
    rc |= expect_u64("imported slot1 preserves slot0 scalar", state.R, 0x0102030405060708ULL);

    const int sparse_aes_kid = 0x4567;
    state.rkey_array[sparse_aes_kid] = 0x0101010101010101ULL;
    state.rkey_array_loaded[sparse_aes_kid] = 1U;
    state.rkey_array[sparse_aes_kid + 0x201] = 0x0303030303030303ULL;
    state.rkey_array_loaded[sparse_aes_kid + 0x201] = 1U;
    rc |= expect_int("sparse imported AES-128 blocked",
                     p25_crypto_resolve(&opts, &state, DSD_P25_CRYPTO_PHASE2, 1, 0x89, sparse_aes_kid, 0x2223, 201),
                     DSD_P25_CRYPTO_BLOCKED);
    rc |= expect_int("sparse imported AES key width", state.aes_key_segments[1], 1);

    state.currentslot = 1;
    state.payload_keyidR = aes_kid;
    state.RR = 0ULL;
    keyring_activate_slot(&opts, &state, state.currentslot);
    rc |= expect_u64("keyring activates explicit slot", state.RR, 0x1111222233334444ULL);

    rc |= expect_int("missing imported key blocked",
                     p25_crypto_resolve(&opts, &state, DSD_P25_CRYPTO_PHASE2, 1, 0x81, 0x3456, 0x3333, 201),
                     DSD_P25_CRYPTO_BLOCKED);
    rc |= expect_u64("missing imported key clears active scalar", state.RR, 0ULL);

    state.A1[1] = 0x9999AAAABBBBCCCCULL;
    p25_crypto_reset_slot(&state, 0);
    rc |= expect_u64("release clears imported slot0 scalar", state.R, 0ULL);
    rc |= expect_u64("release preserves imported keyring material", state.rkey_array[des_kid], 0x0102030405060708ULL);
    rc |= expect_u64("release does not clear other active slot word", state.A1[1], 0x9999AAAABBBBCCCCULL);
    return rc;
}

/* Load a hex key CSV through the real importer, which flags every parsed cell rkey_array_loaded. */
static int
import_hex_keys(dsd_state* state, const char* rows) {
    char path[DSD_TEST_PATH_MAX] = {0};
    int fd = dsd_test_mkstemp(path, sizeof path, "p25_zero_keys");
    if (fd < 0) {
        DSD_FPRINTF(stderr, "import_hex_keys: mkstemp failed\n");
        return 1;
    }
    (void)dsd_close(fd);
    FILE* fp = dsd_fopen_private(path, "w");
    if (fp == NULL) {
        (void)remove(path);
        return 1;
    }
    DSD_FPRINTF(fp, "key id(hex),key value (hex)\n%s", rows);
    fclose(fp);
    const int rc = csvKeyImportHexPath(path, 0, state, NULL);
    (void)remove(path);
    return rc == 0 ? 0 : 1;
}

/* An imported key whose value is all zero is a key, exactly as the same value entered directly is: presence comes
 * from the import flags, not from the words. Key ID 0 and a key ID with hex letters behave like any other; an
 * incomplete AES collection and a key ID nothing was imported for stay refused. */
static int
test_imported_zero_keys_are_present(void) {
    static dsd_opts opts;
    static dsd_state state;
    reset_fixture(&opts, &state);
    state.keyloader = 1;

    int rc = import_hex_keys(&state, "0,0,0,0,0\n"
                                     "1A2B,0000000000000000,0,0,0000000000000000\n"
                                     "3C00,0,0,0\n"
                                     "0ABC,0\n"
                                     "0BCD,0000000000\n");
    rc |= expect_int("zero keys imported", rc, 0);

    const dsd_p25_crypto_phase phases[2] = {DSD_P25_CRYPTO_PHASE1, DSD_P25_CRYPTO_PHASE2};
    const char* names[2] = {"P1", "P2"};
    for (int i = 0; i < 2; i++) {
        char tag[96];
        for (int slot = 0; slot < (phases[i] == DSD_P25_CRYPTO_PHASE2 ? 2 : 1); slot++) {
            DSD_SNPRINTF(tag, sizeof tag, "%s slot%d zero AES-256 key ID 0 decryptable", names[i], slot);
            rc |= expect_int(tag, p25_crypto_resolve(&opts, &state, phases[i], slot, 0x84, 0x0000, 0x11, 200),
                             DSD_P25_CRYPTO_DECRYPTABLE);
            rc |= expect_int("zero AES-256 activates loaded", state.aes_key_loaded[slot], 1);
            rc |= expect_int("zero AES-256 activates four segments", state.aes_key_segments[slot], 4);
            DSD_SNPRINTF(tag, sizeof tag, "%s slot%d zero AES-256 key ID 1A2B decryptable", names[i], slot);
            rc |= expect_int(tag, p25_crypto_resolve(&opts, &state, phases[i], slot, 0x84, 0x1A2B, 0x12, 200),
                             DSD_P25_CRYPTO_DECRYPTABLE);
            DSD_SNPRINTF(tag, sizeof tag, "%s slot%d three-segment collection refused for AES-256", names[i], slot);
            rc |= expect_int(tag, p25_crypto_resolve(&opts, &state, phases[i], slot, 0x84, 0x3C00, 0x13, 200),
                             DSD_P25_CRYPTO_BLOCKED);
            DSD_SNPRINTF(tag, sizeof tag, "%s slot%d zero DES key decryptable", names[i], slot);
            rc |= expect_int(tag, p25_crypto_resolve(&opts, &state, phases[i], slot, 0x81, 0x0ABC, 0x14, 200),
                             DSD_P25_CRYPTO_DECRYPTABLE);
            rc |= expect_int("zero DES activates present", state.scalar_key_present[slot], 1);
            DSD_SNPRINTF(tag, sizeof tag, "%s slot%d zero RC4 key decryptable", names[i], slot);
            rc |= expect_int(tag, p25_crypto_resolve(&opts, &state, phases[i], slot, 0xAA, 0x0BCD, 0x15, 200),
                             DSD_P25_CRYPTO_DECRYPTABLE);
            DSD_SNPRINTF(tag, sizeof tag, "%s slot%d absent DES key refused", names[i], slot);
            rc |= expect_int(tag, p25_crypto_resolve(&opts, &state, phases[i], slot, 0x81, 0x0ABD, 0x16, 200),
                             DSD_P25_CRYPTO_BLOCKED);
            rc |= expect_int("absent DES activates absent", state.scalar_key_present[slot], 0);
            DSD_SNPRINTF(tag, sizeof tag, "%s slot%d absent AES-256 key refused", names[i], slot);
            rc |= expect_int(tag, p25_crypto_resolve(&opts, &state, phases[i], slot, 0x84, 0x5D00, 0x17, 200),
                             DSD_P25_CRYPTO_BLOCKED);
            rc |= expect_int("absent AES-256 activates unloaded", state.aes_key_loaded[slot], 0);
        }
    }
    dsd_state_ext_free_all(&state);
    return rc;
}

static int
test_slot_local_transition_purge_and_mi_refresh(void) {
    static dsd_opts opts;
    static dsd_state state;
    reset_fixture(&opts, &state);

    state.audio_out_float_buf = (float*)calloc(200U, sizeof(float));
    state.audio_out_float_bufR = (float*)calloc(200U, sizeof(float));
    state.audio_out_buf = (short*)calloc(200U, sizeof(short));
    state.audio_out_bufR = (short*)calloc(200U, sizeof(short));
    if (!state.audio_out_float_buf || !state.audio_out_float_bufR || !state.audio_out_buf || !state.audio_out_bufR) {
        free(state.audio_out_float_buf);
        free(state.audio_out_float_bufR);
        free(state.audio_out_buf);
        free(state.audio_out_bufR);
        DSD_FPRINTF(stderr, "audio buffer allocation failed\n");
        return 1;
    }

    state.p25_crypto_state[0] = DSD_P25_CRYPTO_CLEAR;
    state.p25_crypto_state[1] = DSD_P25_CRYPTO_CLEAR;
    state.payload_algid = 0x80;
    state.payload_algidR = 0x80;
    state.p25_p2_audio_allowed[0] = 1;
    state.p25_p2_audio_allowed[1] = 1;
    state.audio_out_temp_buf[0] = 1.0f;
    state.audio_out_temp_bufR[0] = 2.0f;
    state.s_l4[0][0] = 5;
    state.s_r4[0][0] = 6;
    state.s_l4u[0][0] = 7;
    state.s_r4u[0][0] = 8;
    /* A frame the P25 Phase 2 playout already admitted on slot 1 (issue #651). */
    const dsd_p25p2_playout_verdict admitted = {0U, 0U, 1U, 1U};
    dsd_p25p2_playout_stage(&opts, &state, 0, 0, 1U, &admitted);
    state.fourv_counter[0] = 2;
    state.ess_b[0][0] = 1;
    state.audio_out_float_buf[0] = 9.0f;
    state.audio_out_float_bufR[0] = 10.0f;
    state.audio_out_buf[0] = 11;
    state.audio_out_bufR[0] = 12;

    int rc = 0;
    rc |= expect_int("clear-to-blocked transition",
                     p25_crypto_resolve(&opts, &state, DSD_P25_CRYPTO_PHASE2, 0, 0x81, 0x4000, 0x4444, 300),
                     DSD_P25_CRYPTO_BLOCKED);
    rc |= expect_int("transition purges selected int16 tail", state.s_l4[0][0], 0);
    rc |= expect_int("transition preserves companion int16 tail", state.s_r4[0][0], 6);
    rc |= expect_int("transition purges selected upsample tail", state.s_l4u[0][0], 0);
    rc |= expect_int("transition preserves companion upsample tail", state.s_r4u[0][0], 8);
    /* The purge resets the vocoder's working state; admitted playout audio and stream timing stay (issue #651). */
    rc |= expect_int("transition keeps admitted playout audio", dsd_p25p2_playout_level(&state, 0), 1);
    rc |= expect_int("transition preserves ESS index", state.fourv_counter[0], 2);
    rc |= expect_int("transition preserves ESS bits", state.ess_b[0][0], 1);
    rc |= expect_int("transition purges selected dynamic float lead",
                     bytes_are_zero(state.audio_out_float_buf, 100U * sizeof(float)), 1);
    rc |= expect_int("transition preserves companion dynamic float lead", state.audio_out_float_bufR[0] == 10.0f, 1);
    rc |= expect_int("transition purges selected dynamic int16 lead",
                     bytes_are_zero(state.audio_out_buf, 100U * sizeof(short)), 1);
    rc |= expect_int("transition preserves companion dynamic int16 lead", state.audio_out_bufR[0], 12);

    state.R = 0x0102030405060708ULL;
    state.p25_crypto_state[0] = DSD_P25_CRYPTO_DECRYPTABLE;
    state.payload_algid = 0x81;
    state.payload_keyid = 0x4000;
    state.payload_miP = 0x5000ULL;
    state.s_l4[0][0] = 13;
    state.DMRvcL = 14;
    state.bit_counterL = 15;
    state.dropL = 333;
    state.ks_octetL[0] = 0xA5;
    rc |= expect_int("MI refresh remains decryptable",
                     p25_crypto_resolve(&opts, &state, DSD_P25_CRYPTO_PHASE2, 0, 0x81, 0x4000, 0x5001, 300),
                     DSD_P25_CRYPTO_DECRYPTABLE);
    rc |= expect_int("MI refresh keeps admitted playout audio", dsd_p25p2_playout_level(&state, 0), 1);
    rc |= expect_int("MI refresh preserves int16 audio", state.s_l4[0][0], 13);
    rc |= expect_int("P2 MI refresh preserves crypto voice counter", state.DMRvcL, 14);
    rc |= expect_int("P2 MI refresh preserves crypto bit counter", state.bit_counterL, 15);
    rc |= expect_int("P2 MI refresh preserves RC4 position", state.dropL, 333);
    rc |= expect_int("P2 MI refresh preserves keystream", state.ks_octetL[0], 0xA5);

    state.DMRvcL = 16;
    state.bit_counterL = 17;
    state.dropL = 444;
    state.ks_octetL[0] = 0x5A;
    rc |= expect_int("P1 MI refresh remains decryptable",
                     p25_crypto_resolve(&opts, &state, DSD_P25_CRYPTO_PHASE1, 0, 0x81, 0x4000, 0x5002, 300),
                     DSD_P25_CRYPTO_DECRYPTABLE);
    rc |= expect_int("P1 MI refresh resets crypto voice counter", state.DMRvcL, 0);
    rc |= expect_int("P1 MI refresh resets crypto bit counter", state.bit_counterL, 0);
    rc |= expect_int("P1 MI refresh resets RC4 position", state.dropL, 267);
    rc |= expect_int("P1 MI refresh clears keystream", state.ks_octetL[0], 0);

    state.s_l4[0][0] = 14;
    rc |= expect_int("key identity change remains decryptable",
                     p25_crypto_resolve(&opts, &state, DSD_P25_CRYPTO_PHASE2, 0, 0x81, 0x4001, 0x5003, 300),
                     DSD_P25_CRYPTO_DECRYPTABLE);
    rc |= expect_int("key identity change purges int16 tail", state.s_l4[0][0], 0);

    free(state.audio_out_float_buf);
    free(state.audio_out_float_bufR);
    free(state.audio_out_buf);
    free(state.audio_out_bufR);
    return rc;
}

/* Issue #575: an ESS that opens a Phase 1 call carries no frequency. With trunking off a grant's frequency belongs to
 * the call whose target it named, and the ESS opens a call that names none: it takes neither a grant frequency another
 * call's grant left in p25_vc_freq[] nor trunk_vc_freq[], which a DMR grant decoded with trunking off leaves behind for
 * display, and its row falls back to the tuned frequency. A trunking receiver's call takes the voice channel it
 * followed. */
static int
test_phase1_resolution_stamps_only_this_carriers_frequency(void) {
    static dsd_opts opts;
    static dsd_state state;
    static p25_sm_ctx_t saved_ctx;
    dsd_call_snapshot call;
    int rc = 0;

    reset_fixture(&opts, &state);
    state.synctype = DSD_SYNC_P25P1_POS;
    /* As a grant update naming another call, TG 0x4567, leaves them. */
    state.p25_vc_freq[0] = 851012500L;
    state.p25_conventional_grant_freq[0] = 851012500L;
    state.p25_conventional_grant_target[0] = 0x4567U;
    state.trunk_vc_freq[0] = 852012500L;
    rc |= expect_int("trunking-off P1 ESS resolves clear",
                     p25_crypto_resolve(&opts, &state, DSD_P25_CRYPTO_PHASE1, 0, 0x80, 0, 0, 0), DSD_P25_CRYPTO_CLEAR);
    rc |= expect_int("trunking-off P1 ESS opens a call", dsd_call_state_get(&state, 0U, &call), 1);
    rc |= expect_int("trunking-off P1 ESS takes no other call's grant frequency", call.frequency_hz, 0);

    reset_fixture(&opts, &state);
    state.synctype = DSD_SYNC_P25P1_POS;
    state.trunk_vc_freq[0] = 852012500L;
    rc |= expect_int("DMR-leftover P1 ESS resolves clear",
                     p25_crypto_resolve(&opts, &state, DSD_P25_CRYPTO_PHASE1, 0, 0x80, 0, 0, 0), DSD_P25_CRYPTO_CLEAR);
    rc |= expect_int("DMR-leftover P1 ESS opens a call", dsd_call_state_get(&state, 0U, &call), 1);
    rc |= expect_int("DMR-leftover P1 ESS takes no frequency", call.frequency_hz, 0);

    p25_sm_ctx_t* ctx = p25_sm_get_ctx();
    saved_ctx = *ctx;
    reset_fixture(&opts, &state);
    opts.trunk_enable = 1;
    opts.trunk_is_tuned = 1;
    ctx->state = P25_SM_TUNED;
    state.synctype = DSD_SYNC_P25P1_POS;
    state.p25_vc_freq[0] = state.p25_vc_freq[1] = 851012500L;
    state.trunk_vc_freq[0] = state.trunk_vc_freq[1] = 851012500L;
    rc |= expect_int("followed P1 ESS resolves clear",
                     p25_crypto_resolve(&opts, &state, DSD_P25_CRYPTO_PHASE1, 0, 0x80, 0, 0, 0), DSD_P25_CRYPTO_CLEAR);
    rc |= expect_int("followed P1 ESS opens a call", dsd_call_state_get(&state, 0U, &call), 1);
    rc |= expect_int("followed P1 ESS takes the voice channel", call.frequency_hz, 851012500L);
    *ctx = saved_ctx;
    dsd_state_ext_free_all(&state);
    return rc;
}

/* Call notes a signal search would hear, per slot. */
static int s_call_notes[2];

static void
count_call_note(const dsd_state* state, uint8_t slot) {
    (void)state;
    if (slot < 2U) {
        ++s_call_notes[slot];
    }
}

static int
expect_received(const char* tag, const dsd_state* state, uint8_t slot, uint8_t bits, uint8_t algid, uint16_t kid) {
    dsd_call_snapshot call;
    if (dsd_call_state_get(state, slot, &call) <= 0) {
        DSD_FPRINTF(stderr, "%s: no call\n", tag);
        return 1;
    }
    int rc = expect_int(tag, call.crypto_received, bits);
    if ((bits & DSD_CALL_CRYPTO_RX_ALG) != 0U) {
        rc |= expect_int(tag, call.received_algid, algid);
    }
    if ((bits & DSD_CALL_CRYPTO_RX_KID) != 0U) {
        rc |= expect_int(tag, call.received_kid, kid);
    }
    return rc;
}

/* A resolution of a checked HDU/LDU2/ESS/MAC_PTT tuple is received crypto, and notes the call it updated (a Phase 2
   MAC_PTT's identity first, its crypto after, with no later LCW); a tuple a quarantine deferred, an ALGID-zero ESS and
   the trunk SM's republish of the live values are not. */
static int
test_resolution_publishes_received_crypto(void) {
    static dsd_opts opts;
    static dsd_state state;
    reset_fixture(&opts, &state);
    DSD_MEMSET(s_call_notes, 0, sizeof(s_call_notes));
    dsd_signal_search_call_set(count_call_note);

    int rc = 0;
    rc |= expect_int("seed encrypted P2 call on slot 1", begin_p2_call(&state, 1U, 0x40U, 1U), 1);
    rc |= expect_received("identity alone receives no crypto", &state, 1U, 0U, 0U, 0U);
    (void)p25_crypto_resolve(&opts, &state, DSD_P25_CRYPTO_PHASE2, 1, 0x84, 0x1234, UINT64_C(0x0102030405060708),
                             50061);
    rc |= expect_received("MAC_PTT/ESS tuple received", &state, 1U, DSD_CALL_CRYPTO_RX_ALG | DSD_CALL_CRYPTO_RX_KID,
                          0x84, 0x1234);
    rc |= expect_int("resolution notes slot 1's call", s_call_notes[1], 1);
    rc |= expect_int("resolution notes no other slot", s_call_notes[0], 0);
    // An ALGID-zero ESS keeps the classification and changes nothing received.
    (void)p25_crypto_resolve(&opts, &state, DSD_P25_CRYPTO_PHASE2, 1, 0, 0, 0, 50061);
    rc |= expect_received("ALGID zero keeps the received tuple", &state, 1U,
                          DSD_CALL_CRYPTO_RX_ALG | DSD_CALL_CRYPTO_RX_KID, 0x84, 0x1234);

    // A Phase 1 HDU/LDU2 tuple opens the anonymous call it describes, received.
    (void)p25_crypto_resolve(&opts, &state, DSD_P25_CRYPTO_PHASE1, 0, 0xAA, 0x0042, UINT64_C(0x1111111111111111), 0);
    rc |=
        expect_received("P1 tuple received", &state, 0U, DSD_CALL_CRYPTO_RX_ALG | DSD_CALL_CRYPTO_RX_KID, 0xAA, 0x0042);
    rc |= expect_int("P1 resolution notes slot 0's call", s_call_notes[0], 1);

    // A clear call's contradicting tuple is quarantined, not received, until a second one corroborates it.
    reset_fixture(&opts, &state);
    rc |= expect_int("seed clear P2 call", begin_p2_call(&state, 0U, 0x04U, 1U), 1);
    p25_crypto_begin_voice_call(&state, DSD_P25_CRYPTO_PHASE2, 0, 0x04, 0);
    (void)p25_crypto_resolve(NULL, &state, DSD_P25_CRYPTO_PHASE2, 0, 0x13, 0x2222, UINT64_C(0x0102030405060708), 50061);
    rc |= expect_int("quarantined tuple pending", state.p25_crypto_state[0], DSD_P25_CRYPTO_ENCRYPTED_PENDING);
    rc |= expect_received("quarantined tuple not received", &state, 0U, 0U, 0U, 0U);
    (void)p25_crypto_resolve(NULL, &state, DSD_P25_CRYPTO_PHASE2, 0, 0x13, 0x2222, UINT64_C(0x0102030405060708), 50061);
    rc |= expect_received("corroborated tuple received", &state, 0U, DSD_CALL_CRYPTO_RX_ALG | DSD_CALL_CRYPTO_RX_KID,
                          0x13, 0x2222);
    // The slot's crypto reset at the end of the transmission republishes cleared live values; the call keeps what
    // it received.
    p25_crypto_reset_slot(&state, 0);
    p25_crypto_mark_encrypted_pending(&state, 0);
    rc |= expect_received("reset keeps the received tuple", &state, 0U, DSD_CALL_CRYPTO_RX_ALG | DSD_CALL_CRYPTO_RX_KID,
                          0x13, 0x2222);
    dsd_signal_search_call_set(NULL);
    dsd_state_ext_free_all(&state);
    return rc;
}

/* Conventional Phase 1: a call whose TDU was missed is replaced by the next transmission's link control. The new call
   publishes none of the previous call's ALG ID and key id (a clear one reads clear), while the live decryption inputs
   stay exactly as the decoder always left them; its own checked LDU2 then gives it its own. A late-entry LDU2 decoded
   while the previous call is still active belongs to that call (documented limit): the call its LDU1 then opens shows
   none until its next LDU2. */
static int
test_conventional_p1_replacement_publishes_only_its_own_crypto(void) {
    static dsd_opts opts;
    static dsd_state state;
    int rc = 0;
    for (int late_ldu2 = 0; late_ldu2 < 2; late_ldu2++) {
        reset_fixture(&opts, &state);
        dsd_decode_clock_use_test(1000000000ULL);
        state.synctype = DSD_SYNC_P25P1_POS;
        state.lastsynctype = DSD_SYNC_P25P1_POS;
        p25_sm_init_ctx(p25_sm_get_ctx(), &opts, &state);
        (void)p25_sm_emit_active_call(&opts, &state, 0, 1001, 0, 101, 1, 0x40);
        (void)p25_crypto_resolve(&opts, &state, DSD_P25_CRYPTO_PHASE1, 0, 0x84, 0x1234, UINT64_C(0x0102030405060708),
                                 1001);
        dsd_call_snapshot call;
        rc |= expect_int("first call active", dsd_call_state_get(&state, 0U, &call), 1);
        const uint64_t first_epoch = call.epoch;
        rc |= expect_int("first call ALGID", call.algid, 0x84);
        dsd_decode_clock_test_set_ns(1100000000ULL);
        rc |= expect_int("first call voice", dsd_call_state_update_media(&state, 0U, 1, 0.0), 1);
        int live_alg = 0x84, live_kid = 0x1234;
        uint64_t live_mi = UINT64_C(0x0102030405060708);
        if (late_ldu2) {
            dsd_decode_clock_test_set_ns(1200000000ULL);
            (void)p25_crypto_resolve(&opts, &state, DSD_P25_CRYPTO_PHASE1, 0, 0xAA, 0x0042,
                                     UINT64_C(0x1111111111111111), 1001);
            rc |= expect_int("dsd_call_state_get", dsd_call_state_get(&state, 0U, &call), 1);
            rc |= expect_int("an LDU2 while the call is active is that call's", call.algid, 0xAA);
            live_alg = 0xAA;
            live_kid = 0x0042;
            live_mi = UINT64_C(0x1111111111111111);
        }
        // As on the air: the new transmission's first voice frame marks media on the still-active call before its
        // LDU1's link control forks it.
        dsd_decode_clock_test_set_ns(1250000000ULL);
        rc |= expect_int("new voice on the old call", dsd_call_state_update_media(&state, 0U, 1, 0.0), 1);
        dsd_decode_clock_test_set_ns(1300000000ULL);
        (void)p25_sm_emit_active_call(&opts, &state, 0, 2002, 0, 202, 1, late_ldu2 ? 0x40 : 0x00);
        rc |= expect_int("replacement call active", dsd_call_state_get(&state, 0U, &call), 1);
        rc |= expect_int("replacement is a new epoch", call.epoch != first_epoch, 1);
        rc |= expect_int("replacement names its talkgroup", (int)call.ota_target_id, 2002);
        rc |= expect_int("replacement publishes no inherited ALGID", call.algid, 0);
        rc |= expect_int("replacement publishes no inherited KID", call.kid, 0);
        rc |= expect_int("replacement receives nothing", call.crypto_received, 0);
        rc |= expect_int("replacement reads its own service options", call.crypto,
                         late_ldu2 ? DSD_CALL_CRYPTO_ENCRYPTED_PENDING : DSD_CALL_CRYPTO_CLEAR);
        // Decryption inputs exactly as the decoder leaves them at such a fork: untouched.
        rc |= expect_int("live ALGID untouched", state.payload_algid, live_alg);
        rc |= expect_int("live KID untouched", state.payload_keyid, live_kid);
        rc |= expect_u64("live MI untouched", state.payload_miP, live_mi);
        // The replacement's own checked LDU2 makes the crypto its own (twice: against clear service options the first
        // tuple is held back until a repeat corroborates it).
        dsd_decode_clock_test_set_ns(1400000000ULL);
        for (int repeat = 0; repeat < 2; repeat++) {
            (void)p25_crypto_resolve(&opts, &state, DSD_P25_CRYPTO_PHASE1, 0, 0x84, 0x1234,
                                     UINT64_C(0x2222222222222222), 2002);
        }
        rc |= expect_int("dsd_call_state_get", dsd_call_state_get(&state, 0U, &call), 1);
        rc |= expect_int("own LDU2 ALGID", call.algid, 0x84);
        rc |= expect_int("own LDU2 KID", call.kid, 0x1234);
        rc |= expect_int("own LDU2 received", call.crypto_received, DSD_CALL_CRYPTO_RX_ALG | DSD_CALL_CRYPTO_RX_KID);
        dsd_decode_clock_use_system();
    }
    // A single call, HDU then LDU1 then LDU2: its own crypto throughout.
    reset_fixture(&opts, &state);
    state.synctype = DSD_SYNC_P25P1_POS;
    state.lastsynctype = DSD_SYNC_P25P1_POS;
    p25_sm_init_ctx(p25_sm_get_ctx(), &opts, &state);
    (void)p25_crypto_resolve(&opts, &state, DSD_P25_CRYPTO_PHASE1, 0, 0xAA, 0x0042, UINT64_C(0x1111111111111111), 0);
    (void)p25_sm_emit_active_call(&opts, &state, 0, 3003, 0, 303, 1, 0x40);
    dsd_call_snapshot call;
    rc |= expect_int("dsd_call_state_get", dsd_call_state_get(&state, 0U, &call), 1);
    rc |= expect_int("single call HDU ALGID kept by its LDU1", call.algid, 0xAA);
    rc |= expect_int("single call names itself", (int)call.ota_target_id, 3003);
    (void)p25_crypto_resolve(&opts, &state, DSD_P25_CRYPTO_PHASE1, 0, 0xAA, 0x0042, UINT64_C(0x3333333333333333), 3003);
    rc |= expect_int("dsd_call_state_get", dsd_call_state_get(&state, 0U, &call), 1);
    rc |= expect_int("single call LDU2 KID", call.kid, 0x0042);
    rc |= expect_int("single call live ALGID", state.payload_algid, 0xAA);
    dsd_state_ext_free_all(&state);
    return rc;
}

/* A call's encryption indication (enc_received, which a detection's "Encrypted" needs) comes from checked content
   only: service options with the encryption bit from a hard-decoded link control, and an ALG ID from an HDU or LDU2
   whose own decode checked it. A link control or tuple only a soft-erasure RS retry recovered says nothing. */
static int
test_soft_recovered_p1_content_is_no_encryption_indication(void) {
    static dsd_opts opts;
    static dsd_state state;
    int rc = 0;
    for (int soft = 0; soft < 2; soft++) {
        reset_fixture(&opts, &state);
        dsd_decode_clock_use_test(5000000000ULL);
        state.synctype = DSD_SYNC_P25P1_POS;
        state.lastsynctype = DSD_SYNC_P25P1_POS;
        p25_sm_init_ctx(p25_sm_get_ctx(), &opts, &state);
        state.p25_p1_lcw_soft = (uint8_t)soft;
        (void)p25_sm_emit_active_call(&opts, &state, 0, 1001, 0, 101, 1, 0x40);
        state.p25_p1_lcw_soft = 0U;
        dsd_call_snapshot call;
        rc |= expect_int("call active", dsd_call_state_get(&state, 0U, &call), 1);
        rc |= expect_int(soft ? "soft LCW service options say nothing" : "hard LCW service options say encrypted",
                         call.enc_received, !soft);
        // An LDU2 tuple: received only when checked; decryption resolves it either way.
        (void)p25_crypto_resolve_checked(&opts, &state, DSD_P25_CRYPTO_PHASE1, 0, 0x84, 0x1234,
                                         UINT64_C(0x0102030405060708), 1001, !soft);
        rc |= expect_int("dsd_call_state_get", dsd_call_state_get(&state, 0U, &call), 1);
        rc |= expect_int(soft ? "soft tuple not received" : "hard tuple received", call.crypto_received,
                         soft ? 0 : (DSD_CALL_CRYPTO_RX_ALG | DSD_CALL_CRYPTO_RX_KID));
        rc |= expect_int(soft ? "soft tuple says nothing" : "hard tuple says encrypted", call.enc_received, !soft);
        rc |= expect_int("decryption resolves the tuple", state.payload_algid, 0x84);
    }
    dsd_decode_clock_use_system();
    return rc;
}

/* Issue #995: a P25 call's key ID is what its own accepted tuples named: none before its first tuple (the pending
   call's 0/0 is a placeholder), KID $0000 of an encrypting tuple (the default key, TIA-102.AAAD), a soft-recovered tuple
   as unchecked, and never a clear tuple's $0000, hard or soft, which withdraws an earlier one. */
static int
test_resolution_names_the_calls_key_id(void) {
    static dsd_opts opts;
    static dsd_state state;
    int rc = 0;
    for (int soft = 0; soft < 2; soft++) {
        reset_fixture(&opts, &state);
        dsd_decode_clock_use_test(6000000000ULL);
        state.synctype = DSD_SYNC_P25P1_POS;
        state.lastsynctype = DSD_SYNC_P25P1_POS;
        p25_sm_init_ctx(p25_sm_get_ctx(), &opts, &state);
        (void)p25_sm_emit_active_call(&opts, &state, 0, 1001, 0, 101, 1, 0x40);
        dsd_call_snapshot call;
        uint16_t kid = 0xBEEFU;
        rc |= expect_int("call active", dsd_call_state_get(&state, 0U, &call), 1);
        rc |= expect_int("pending call names no key ID", dsd_call_snapshot_key_id(&call, &kid), 0);
        (void)p25_crypto_resolve_checked(&opts, &state, DSD_P25_CRYPTO_PHASE1, 0, 0x84, 0x0000,
                                         UINT64_C(0x0102030405060708), 1001, !soft);
        rc |= expect_int("dsd_call_state_get", dsd_call_state_get(&state, 0U, &call), 1);
        rc |= expect_int("default key ID 0 is the call's", dsd_call_snapshot_key_id(&call, &kid), 1);
        rc |= expect_int("default key ID value", kid, 0);
        rc |= expect_int(soft ? "soft tuple unchecked" : "hard tuple received", call.kid_evidence,
                         soft ? DSD_CALL_KID_EVIDENCE_UNCHECKED : DSD_CALL_KID_EVIDENCE_RECEIVED);
        (void)p25_crypto_resolve_checked(&opts, &state, DSD_P25_CRYPTO_PHASE1, 0, 0x80, 0x0000, 0U, 1001, !soft);
        rc |= expect_int("dsd_call_state_get", dsd_call_state_get(&state, 0U, &call), 1);
        rc |= expect_int("clear tuple withdraws the key ID", dsd_call_snapshot_key_id(&call, &kid), 0);
        rc |= expect_int("clear tuple names no algorithm", dsd_call_snapshot_algorithm(&call, NULL), 0);
    }
    dsd_decode_clock_use_system();
    return rc;
}

int
main(void) {
    int rc = 0;
    rc |= test_phase1_resolution_opens_anonymous_call();
    rc |= test_phase1_resolution_replaces_foreign_call();
    rc |= test_phase1_pending_identity_starts_one_new_epoch();
    rc |= test_explicit_audio_unmute_respects_lockout();
    rc |= test_phase1_resolution_does_not_override_phase2_gate();
    rc |= test_begin_and_sticky_unknown();
    rc |= test_phase1_negative_clear_conflict_requires_corroboration();
    rc |= test_phase1_clear_conflict_requires_corroboration();
    rc |= test_phase2_clear_conflict_requires_corroboration();
    rc |= test_expire_pending_returns_slot_to_unclassified();
    rc |= test_algorithm_and_manual_key_resolution();
    rc |= test_imported_key_activation_is_slot_aware();
    rc |= test_imported_zero_keys_are_present();
    rc |= test_slot_local_transition_purge_and_mi_refresh();
    rc |= test_phase1_resolution_stamps_only_this_carriers_frequency();
    rc |= test_resolution_publishes_received_crypto();
    rc |= test_resolution_names_the_calls_key_id();
    rc |= test_conventional_p1_replacement_publishes_only_its_own_crypto();
    rc |= test_soft_recovered_p1_content_is_no_encryption_indication();
    return rc;
}
