// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* Verify policy-backed P25 grant filtering behavior in the trunk SM path. */

#include <dsd-neo/core/audio.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/enc_lockout.h>
#include <dsd-neo/core/events.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/p25_patch.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/core/talkgroup_policy.h>
#include <dsd-neo/protocol/p25/p25_crypto.h>
#include <dsd-neo/protocol/p25/p25_trunk_sm.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/trunk_tuning_hooks.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "../../test_support/radio_policy_test.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "p25_trunk_sm_internal.h"
#include "test_env.h"

#if defined(__GNUC__) && !defined(__cplusplus)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-prototypes"
#endif

static dsd_trunk_tune_result
test_tune_request(dsd_opts* opts, dsd_state* state, long int freq, int ted_sps, uint64_t request_id) {
    (void)opts;
    (void)state;
    (void)ted_sps;
    (void)request_id;
    return freq > 0 ? DSD_TRUNK_TUNE_RESULT_OK : DSD_TRUNK_TUNE_RESULT_FAILED;
}

static dsd_trunk_tune_result
test_return_request(dsd_opts* opts, dsd_state* state, uint64_t request_id) {
    (void)opts;
    (void)state;
    (void)request_id;
    return DSD_TRUNK_TUNE_RESULT_OK;
}

static void
install_trunk_tuning_hooks(void) {
    dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){
        .tune_to_freq_request = test_tune_request,
        .tune_to_cc_request = test_tune_request,
        .return_to_cc_request = test_return_request,
    });
}

static int
expect_true(const char* tag, int cond) {
    if (!cond) {
        DSD_FPRINTF(stderr, "%s: expected true\n", tag);
        return 1;
    }
    return 0;
}

static int
active_call_matches(const dsd_state* state, uint8_t slot, dsd_call_kind kind, uint64_t ota_target,
                    uint64_t policy_target, uint64_t source) {
    dsd_call_snapshot call;
    return dsd_call_state_get(state, slot, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE && call.kind == kind
           && call.ota_target_id == ota_target && call.policy_target_id == policy_target
           && call.ota_source_id == source;
}

static int
seed_exact(dsd_state* st, uint32_t id, const char* mode, const char* name, int priority, int preempt) {
    dsd_tg_policy_entry row;
    if (dsd_tg_policy_make_exact_entry(id, mode, name, DSD_TG_POLICY_SOURCE_IMPORTED, &row) != 0) {
        return 1;
    }
    row.priority = priority;
    row.preempt = preempt ? 1u : 0u;
    return dsd_tg_policy_upsert_exact(st, &row, DSD_TG_POLICY_UPSERT_REPLACE_FIRST);
}

static void
mark_cc_reacquired(dsd_state* st) {
    if (!st) {
        return;
    }
    double now_m = dsd_decode_now_mono_s();
    if (now_m <= st->last_cc_sync_time_m) {
        now_m = st->last_cc_sync_time_m + 0.001;
    }
    st->last_cc_sync_time = time(NULL);
    st->last_cc_sync_time_m = now_m;
    st->p25_last_cc_msg_time = st->last_cc_sync_time;
    st->p25_last_cc_msg_time_m = now_m;
}

static void
seed_fdma_iden(dsd_state* st, int id) {
    st->p25_chan_iden = id;
    st->p25_iden_fdma[id].base_freq = 851000000 / 5;
    st->p25_iden_fdma[id].chan_type = 1;
    st->p25_iden_fdma[id].chan_spac = 100;
    st->p25_iden_fdma[id].trust = 2;
    st->p25_iden_fdma[id].populated = 1;
    st->p25_chan_tdma_explicit[id] = 1;
}

static void
seed_tdma_iden(dsd_state* st, int id) {
    st->p25_chan_iden = id;
    st->p25_iden_tdma[id].base_freq = 851000000 / 5;
    st->p25_iden_tdma[id].chan_type = 3;
    st->p25_iden_tdma[id].chan_spac = 100;
    st->p25_iden_tdma[id].trust = 2;
    st->p25_iden_tdma[id].populated = 1;
    st->p25_chan_tdma_explicit[id] = 2;
    // The SM defers TDMA grants until the descrambler seed (WACN/SYSID/NAC)
    // has been decoded from the control channel.
    st->p2_wacn = 0xBEE00;
    st->p2_sysid = 0x1A2;
    st->p2_cc = 0x293;
}

static int
tg_policy_is_absent(const dsd_state* st, uint32_t tg) {
    dsd_tg_policy_lookup lookup;
    if (dsd_tg_policy_lookup_id(st, tg, &lookup) != 0) {
        return 0;
    }
    return lookup.match == DSD_TG_POLICY_MATCH_NONE;
}

static int
enc_call_cache_is_absent(const dsd_state* st, uint32_t target, int is_group) {
    return !dsd_enc_lockout_entry_active(st, target, is_group);
}

static int
enc_tg_cache_is_absent(const dsd_state* st, uint32_t tg) {
    return enc_call_cache_is_absent(st, tg, 1);
}

static dsd_p25_crypto_state
classify_current_call_without_key(dsd_opts* opts, dsd_state* state, int target) {
    return p25_crypto_resolve(opts, state, DSD_P25_CRYPTO_PHASE1, 0, 0x84, 0x2714, 0x0123456789ABCDEFULL, target);
}

/* @p count CRC-good control-channel blocks 100 ms apart on the TEST decode clock, from *now_ns on. */
static void
hear_cc_for(dsd_opts* opts, dsd_state* st, uint64_t* now_ns, int count) {
    for (int i = 0; i < count; i++) {
        *now_ns += 100000000ULL;
        dsd_decode_clock_test_set_ns(*now_ns);
        p25_sm_note_validated_cc(opts, st);
    }
}

/* A member Hold (WG 1401) on a patch (SG 1400) whose Add was heard 2 s before the receiver left the control channel:
   after @p away_s away (a voice-channel dwell: no control-channel PDU) and @p cc_after_s of control channel without
   another Add, the SG's grant tunes while the members are current on the listening clock (20 s of hearing the control
   channel since the Add), and is judged on the SG alone once they are not. */
static int
patch_member_hold_after(uint64_t away_s, int cc_after_tenths, int want_tuned, const char* tag) {
    static dsd_opts opts;
    static dsd_state st;
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&st, 0, sizeof st);
    opts.trunk_enable = 1;
    opts.trunk_tune_group_calls = 1;
    opts.trunk_tune_enc_calls = 1;
    st.p25_cc_freq = 851000000;
    seed_fdma_iden(&st, 1);
    uint64_t now_ns = 4000000000000ULL;
    dsd_decode_clock_use_test(now_ns);
    p25_sm_init_ctx(p25_sm_get_ctx(), &opts, &st);
    hear_cc_for(&opts, &st, &now_ns, 10);
    p25_patch_add_wgid(&st, 1400, 1401);
    hear_cc_for(&opts, &st, &now_ns, 20);
    now_ns += away_s * 1000000000ULL;
    hear_cc_for(&opts, &st, &now_ns, cc_after_tenths);
    mark_cc_reacquired(&st);
    st.tg_hold = 1401;
    const unsigned before = st.p25_sm_tune_count;
    opts.trunk_is_tuned = 0;
    p25_sm_event(p25_sm_get_ctx(), &opts, &st,
                 &(p25_sm_event_t){.type = P25_SM_EV_GRANT,
                                   .slot = -1,
                                   .channel = (1 << 12) | 0x000A,
                                   .tg = 1400,
                                   .src = 2400,
                                   .svc_bits = 0x00,
                                   .is_group = 1});
    const int tuned = st.p25_sm_tune_count == before + 1;
    p25_sm_release(p25_sm_get_ctx(), &opts, &st, "explicit-release");
    dsd_state_ext_free_all(&st);
    dsd_decode_clock_use_system();
    return expect_true(tag, tuned == want_tuned);
}

/* A fresh trunking receiver on a Phase 1 control channel, the policy list empty. */
static void
patch_grant_fixture(dsd_opts* opts, dsd_state* st, int allow_list) {
    dsd_state_ext_free_all(st);
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(st, 0, sizeof(*st));
    opts->trunk_enable = 1;
    opts->trunk_tune_group_calls = 1;
    opts->trunk_tune_enc_calls = 1;
    opts->trunk_use_allow_list = allow_list;
    st->p25_cc_freq = 851000000;
    seed_fdma_iden(st, 1);
    p25_sm_init_ctx(p25_sm_get_ctx(), opts, st);
    mark_cc_reacquired(st);
}

static int
patch_grant_tunes(dsd_opts* opts, dsd_state* st, int tg, int src, int svc_bits) {
    const unsigned before = st->p25_sm_tune_count;
    opts->trunk_is_tuned = 0;
    p25_sm_event(p25_sm_get_ctx(), opts, st,
                 &(p25_sm_event_t){.type = P25_SM_EV_GRANT,
                                   .slot = -1,
                                   .channel = (1 << 12) | 0x000A,
                                   .tg = tg,
                                   .src = src,
                                   .svc_bits = svc_bits,
                                   .is_group = 1});
    return st->p25_sm_tune_count == before + 1;
}

/* Voice starts on the followed Phase 1 call: the call's policy target, 0 when no active call. */
static uint64_t
patch_voice_policy_target(dsd_opts* opts, dsd_state* st) {
    st->synctype = DSD_SYNC_P25P1_POS;
    p25_sm_event_t active = p25_sm_ev_active(0);
    p25_sm_event(p25_sm_get_ctx(), opts, st, &active);
    dsd_call_snapshot call;
    if (dsd_call_state_get(st, 0, &call) <= 0 || call.phase != DSD_CALL_PHASE_ACTIVE) {
        return 0U;
    }
    return call.policy_target_id;
}

static int
patch_gate_plays(const dsd_opts* opts, const dsd_state* st, unsigned long tg) {
    int muted = -1;
    return dsd_audio_group_gate_mono(opts, st, tg, 0, &muted) == 0 && muted == 0;
}

static int
seed_catch_all(dsd_state* st, const char* mode) {
    dsd_tg_policy_entry e;
    DSD_MEMSET(&e, 0, sizeof(e));
    e.kind = DSD_TG_POLICY_ROW_PATTERN;
    DSD_SNPRINTF(e.pattern, sizeof(e.pattern), "%s", "*");
    DSD_SNPRINTF(e.mode, sizeof(e.mode), "%s", mode);
    DSD_SNPRINTF(e.name, sizeof(e.name), "%s", "EVERYONE-ELSE");
    e.source = DSD_TG_POLICY_SOURCE_IMPORTED;
    return dsd_tg_policy_add_pattern_entry(st, &e);
}

static int
seed_exact_audio_off(dsd_state* st, uint32_t id) {
    dsd_tg_policy_entry row;
    if (dsd_tg_policy_make_exact_entry(id, "A", "AUDIO-OFF", DSD_TG_POLICY_SOURCE_IMPORTED, &row) != 0) {
        return 1;
    }
    row.audio = 0u;
    row.record = 0u;
    row.stream = 0u;
    return dsd_tg_policy_upsert_exact(st, &row, DSD_TG_POLICY_UPSERT_REPLACE_FIRST);
}

static void
patch_grant_done(dsd_opts* opts, dsd_state* st) {
    p25_sm_release(p25_sm_get_ctx(), opts, st, "explicit-release");
    dsd_state_ext_free_all(st);
}

/* M1: a `*` catch-all with listening off skips no patch a listened member carries; the call is judged on the member and
   plays. An explicit row on the supergroup stays final (preservation). */
static int
test_patch_catch_all_member(void) {
    static dsd_opts opts;
    static dsd_state st;
    patch_grant_fixture(&opts, &st, 0);
    int rc = expect_true("m1 seed catch-all", seed_catch_all(&st, "B") == 0);
    rc |= expect_true("m1 seed member", seed_exact(&st, 1401, "A", "MEMBER", 0, 0) == 0);
    p25_patch_add_wgid(&st, 1400, 1402);
    p25_patch_add_wgid(&st, 1400, 1401);
    rc |=
        expect_true("m1 catch-all B patch tunes on its listened member", patch_grant_tunes(&opts, &st, 1400, 2400, 0));
    rc |= expect_true("m1 judged on the member", patch_voice_policy_target(&opts, &st) == 1401U);
    rc |= expect_true("m1 member plays", patch_gate_plays(&opts, &st, 1400));
    p25_sm_release(p25_sm_get_ctx(), &opts, &st, "explicit-release");
    mark_cc_reacquired(&st);
    // Preservation: an exact SG row with listening off stays final even beside the catch-all.
    rc |= expect_true("m1 seed exact SG B", seed_exact(&st, 1410, "B", "SG-OFF", 0, 0) == 0);
    p25_patch_add_wgid(&st, 1410, 1401);
    rc |= expect_true("m1 explicit SG B stays final", !patch_grant_tunes(&opts, &st, 1410, 2410, 0));
    patch_grant_done(&opts, &st);
    return rc;
}

/* M2: an SG that may tune but plays no audio does not beat a listened member of equal priority. */
static int
test_patch_media_ranks_before_priority(void) {
    static dsd_opts opts;
    static dsd_state st;
    patch_grant_fixture(&opts, &st, 0);
    int rc = expect_true("m2 seed SG audio off", seed_exact_audio_off(&st, 1420) == 0);
    rc |= expect_true("m2 seed member", seed_exact(&st, 1421, "A", "MEMBER", 0, 0) == 0);
    p25_patch_add_wgid(&st, 1420, 1421);
    rc |= expect_true("m2 tunes", patch_grant_tunes(&opts, &st, 1420, 2420, 0));
    rc |= expect_true("m2 judged on the listened member", patch_voice_policy_target(&opts, &st) == 1421U);
    rc |= expect_true("m2 plays", patch_gate_plays(&opts, &st, 1420));
    patch_grant_done(&opts, &st);
    return rc;
}

/* Preservation: priority orders members, and a Hold comes first. */
static int
test_patch_priority_and_hold(void) {
    static dsd_opts opts;
    static dsd_state st;
    patch_grant_fixture(&opts, &st, 0);
    int rc = expect_true("prio seed low", seed_exact(&st, 1431, "A", "LOW", 10, 0) == 0);
    rc |= expect_true("prio seed high", seed_exact(&st, 1432, "A", "HIGH", 60, 0) == 0);
    p25_patch_add_wgid(&st, 1430, 1431);
    p25_patch_add_wgid(&st, 1430, 1432);
    rc |= expect_true("prio tunes", patch_grant_tunes(&opts, &st, 1430, 2430, 0));
    rc |= expect_true("prio judged on the higher priority", patch_voice_policy_target(&opts, &st) == 1432U);
    p25_sm_release(p25_sm_get_ctx(), &opts, &st, "explicit-release");
    mark_cc_reacquired(&st);
    st.tg_hold = 1431;
    rc |= expect_true("hold tunes", patch_grant_tunes(&opts, &st, 1430, 2430, 0));
    rc |= expect_true("hold judged on the held member", patch_voice_policy_target(&opts, &st) == 1431U);
    st.tg_hold = 0;
    patch_grant_done(&opts, &st);
    return rc;
}

/* Preservation: a locked, unlisted SG with a listed member is admitted through the planned release of a clear grant,
   accepted (the release commits), and kept through the voice-start recheck. */
static int
test_patch_locked_sg_planned_release(void) {
    static dsd_opts opts;
    static dsd_state st;
    patch_grant_fixture(&opts, &st, 1);
    opts.trunk_tune_enc_calls = 0;
    int rc = expect_true("lock seed member", seed_exact(&st, 1451, "A", "MEMBER", 0, 0) == 0);
    p25_patch_add_wgid(&st, 1450, 1451);
    p25_sm_note_encrypted_call_typed(&opts, &st, 1450, 1, 0x84, 0x2714);
    rc |= expect_true("lock armed", !enc_tg_cache_is_absent(&st, 1450U));
    rc |= expect_true("lock encrypted grant refused", !patch_grant_tunes(&opts, &st, 1450, 2450, 0x40));
    rc |=
        expect_true("lock clear grant tunes through the planned release", patch_grant_tunes(&opts, &st, 1450, 2450, 0));
    rc |= expect_true("lock release committed", enc_tg_cache_is_absent(&st, 1450U));
    rc |= expect_true("lock voice recheck keeps the member", patch_voice_policy_target(&opts, &st) == 1451U);
    p25_sm_event_t talker = p25_sm_ev_active_call(0, 1450, 0, 2451, 1, 0x00);
    p25_sm_event(p25_sm_get_ctx(), &opts, &st, &talker);
    rc |= expect_true("lock new talker keeps the call",
                      p25_sm_get_ctx()->slots[0].voice_active
                          && active_call_matches(&st, 0U, DSD_CALL_KIND_GROUP_VOICE, 1450U, 1451U, 2451U));
    patch_grant_done(&opts, &st);
    return rc;
}

/* A blocked source applies to whichever candidate wins: a new grant is refused, and a followed call that learns the
   blocked talker is kept (radio-only rejection) and muted, not released. */
static int
test_patch_blocked_source(void) {
    static dsd_opts opts;
    static dsd_state st;
    patch_grant_fixture(&opts, &st, 1);
    int rc = expect_true("src seed member", seed_exact(&st, 1461, "A", "MEMBER", 0, 0) == 0);
    rc |= expect_true("src radio list", dsd_test_install_radio_policy(&st, 2462, "B", 0, 0, 0) == 0);
    p25_patch_add_wgid(&st, 1460, 1461);
    rc |= expect_true("src blocked talker's grant refused", !patch_grant_tunes(&opts, &st, 1460, 2462, 0));
    rc |= expect_true("src allowed talker tunes", patch_grant_tunes(&opts, &st, 1460, 2460, 0));
    rc |= expect_true("src judged on the member", patch_voice_policy_target(&opts, &st) == 1461U);
    p25_sm_event_t talker = p25_sm_ev_active_call(0, 1460, 0, 2462, 1, 0x00);
    p25_sm_event(p25_sm_get_ctx(), &opts, &st, &talker);
    rc |= expect_true("src blocked talker keeps the call",
                      p25_sm_get_ctx()->slots[0].voice_active
                          && active_call_matches(&st, 0U, DSD_CALL_KIND_GROUP_VOICE, 1460U, 1461U, 2462U));
    rc |= expect_true("src blocked talker muted", !patch_gate_plays(&opts, &st, 1460));
    patch_grant_done(&opts, &st);
    return rc;
}

int
main(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state st;
    install_trunk_tuning_hooks();
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&st, 0, sizeof st);

    opts.trunk_enable = 1;
    opts.trunk_tune_group_calls = 1;
    opts.trunk_tune_private_calls = 1;
    opts.trunk_tune_data_calls = 1;
    opts.trunk_tune_enc_calls = 1;
    opts.trunk_use_allow_list = 1;
    st.p25_cc_freq = 851000000;

    // FDMA IDEN
    int id = 1;
    seed_fdma_iden(&st, id);
    int ch = (id << 12) | 0x000A;
    (void)dsd_test_setenv("DSD_NEO_TG_PREEMPT_MIN_DWELL_MS", "0", 1);
    (void)dsd_test_setenv("DSD_NEO_TG_PREEMPT_COOLDOWN_MS", "0", 1);
    dsd_neo_config_init(); /* the policy reads both from the runtime config */

    // Unknown group is blocked in allow-list mode.
    unsigned before = st.p25_sm_tune_count;
    opts.trunk_is_tuned = 0;
    p25_sm_event(p25_sm_get_ctx(), &opts, &st,
                 &(p25_sm_event_t){.type = P25_SM_EV_GRANT,
                                   .slot = -1,
                                   .channel = ch,
                                   .tg = 1100,
                                   .src = 2100,
                                   .svc_bits = 0x00,
                                   .is_group = 1});
    rc |= expect_true("group unknown blocked in allow-list", st.p25_sm_tune_count == before);

    // Known allowed group tunes.
    rc |= expect_true("seed group A", seed_exact(&st, 1101, "A", "ALLOW", 0, 0) == 0);
    before = st.p25_sm_tune_count;
    opts.trunk_is_tuned = 0;
    p25_sm_event(p25_sm_get_ctx(), &opts, &st,
                 &(p25_sm_event_t){.type = P25_SM_EV_GRANT,
                                   .slot = -1,
                                   .channel = ch,
                                   .tg = 1101,
                                   .src = 2101,
                                   .svc_bits = 0x00,
                                   .is_group = 1});
    rc |= expect_true("group known A tunes", st.p25_sm_tune_count == before + 1);

    // Active patch members can satisfy grant policy while the OTA target remains the supergroup.
    p25_sm_release(p25_sm_get_ctx(), &opts, &st, "explicit-release");
    mark_cc_reacquired(&st);
    opts.trunk_use_allow_list = 0;
    st.tg_hold = 1401;
    p25_patch_add_wgid(&st, 1400, 1401);
    before = st.p25_sm_tune_count;
    opts.trunk_is_tuned = 0;
    p25_sm_event(p25_sm_get_ctx(), &opts, &st,
                 &(p25_sm_event_t){.type = P25_SM_EV_GRANT,
                                   .slot = -1,
                                   .channel = ch,
                                   .tg = 1400,
                                   .src = 2400,
                                   .svc_bits = 0x00,
                                   .is_group = 1});
    rc |= expect_true("patch member hold tunes supergroup", st.p25_sm_tune_count == before + 1);
    st.synctype = DSD_SYNC_P25P1_POS;
    p25_sm_event_t patch_hold_active = p25_sm_ev_active(0);
    p25_sm_event(p25_sm_get_ctx(), &opts, &st, &patch_hold_active);
    rc |= expect_true("patch member hold canonical policy target",
                      active_call_matches(&st, 0U, DSD_CALL_KIND_GROUP_VOICE, 1400U, 1401U, 2400U));
    // The hold passes the talkgroup policy (a hold on another talkgroup would mute it); it keeps the mute the
    // caller came in with, so a clear frame stays audible (issue #655).
    int enc = 0;
    rc |= expect_true("patch member hold audio gate call", dsd_audio_group_gate_mono(&opts, &st, 1400, enc, &enc) == 0);
    rc |= expect_true("patch member hold audio gate opens", enc == 0);
    st.tg_hold = 0;

    p25_sm_release(p25_sm_get_ctx(), &opts, &st, "explicit-release");
    mark_cc_reacquired(&st);
    opts.trunk_use_allow_list = 1;
    rc |= expect_true("seed patch member allow", seed_exact(&st, 1403, "A", "PATCH-MEMBER", 0, 0) == 0);
    p25_patch_add_wgid(&st, 1402, 1403);
    before = st.p25_sm_tune_count;
    opts.trunk_is_tuned = 0;
    p25_sm_event(p25_sm_get_ctx(), &opts, &st,
                 &(p25_sm_event_t){.type = P25_SM_EV_GRANT,
                                   .slot = -1,
                                   .channel = ch,
                                   .tg = 1402,
                                   .src = 2402,
                                   .svc_bits = 0x00,
                                   .is_group = 1});
    rc |= expect_true("patch member allowlist tunes supergroup", st.p25_sm_tune_count == before + 1);
    st.synctype = DSD_SYNC_P25P2_POS;
    p25_sm_event_t patch_allow_active = p25_sm_ev_active(0);
    p25_sm_event(p25_sm_get_ctx(), &opts, &st, &patch_allow_active);
    rc |= expect_true("patch member allowlist canonical policy target",
                      active_call_matches(&st, 0U, DSD_CALL_KIND_GROUP_VOICE, 1402U, 1403U, 2402U));
    rc |= expect_true("patch member allowlist p2 media gate", dsd_p25p2_decode_audio_allowed(&opts, &st, 0, 0) == 1);

    p25_sm_release(p25_sm_get_ctx(), &opts, &st, "explicit-release");
    mark_cc_reacquired(&st);
    p25_patch_add_wgid(&st, 1404, 1405);
    before = st.p25_sm_tune_count;
    opts.trunk_is_tuned = 0;
    p25_sm_event(p25_sm_get_ctx(), &opts, &st,
                 &(p25_sm_event_t){.type = P25_SM_EV_GRANT,
                                   .slot = -1,
                                   .channel = ch,
                                   .tg = 1404,
                                   .src = 2404,
                                   .svc_bits = 0x00,
                                   .is_group = 1});
    rc |= expect_true("patch no policy match blocked by allowlist", st.p25_sm_tune_count == before);

    // The grant path reads every current member: a 9th and a 32nd member (past the old 8-entry list) satisfy the
    // allow-list for their supergroup.
    for (int sized = 0; sized < 2; sized++) {
        const int member_count = sized == 0 ? 9 : DSD_P25_PATCH_GROUP_MAX;
        const int sg = 4600 + (sized * 100);
        for (int k = 1; k <= member_count; k++) {
            p25_patch_add_wgid(&st, sg, sg + k);
        }
        rc |= expect_true("seed last patch member allow",
                          seed_exact(&st, (uint32_t)(sg + member_count), "A", "PATCH-LAST", 0, 0) == 0);
        before = st.p25_sm_tune_count;
        opts.trunk_is_tuned = 0;
        p25_sm_event(p25_sm_get_ctx(), &opts, &st,
                     &(p25_sm_event_t){.type = P25_SM_EV_GRANT,
                                       .slot = -1,
                                       .channel = ch,
                                       .tg = sg,
                                       .src = 2600,
                                       .svc_bits = 0x00,
                                       .is_group = 1});
        rc |= expect_true(sized == 0 ? "patch 9th member allowlist tunes supergroup"
                                     : "patch 32nd member allowlist tunes supergroup",
                          st.p25_sm_tune_count == before + 1);
        p25_sm_release(p25_sm_get_ctx(), &opts, &st, "explicit-release");
        mark_cc_reacquired(&st);
    }

    // A user lockout of a patched supergroup is final. In blacklist mode every
    // unlisted member is allowed, so a member reprieve would let almost any
    // patch through its supergroup's lockout; a held member does not override
    // it either, just as a Hold does not override mode B on a plain talkgroup.
    opts.trunk_use_allow_list = 0;
    rc |= expect_true("seed patched supergroup B", seed_exact(&st, 1406, "B", "PATCH-SG-BLOCK", 0, 0) == 0);
    p25_patch_add_wgid(&st, 1406, 1407);
    before = st.p25_sm_tune_count;
    opts.trunk_is_tuned = 0;
    p25_sm_event(p25_sm_get_ctx(), &opts, &st,
                 &(p25_sm_event_t){.type = P25_SM_EV_GRANT,
                                   .slot = -1,
                                   .channel = ch,
                                   .tg = 1406,
                                   .src = 2406,
                                   .svc_bits = 0x00,
                                   .is_group = 1});
    rc |= expect_true("patched supergroup mode B not readmitted by member", st.p25_sm_tune_count == before);
    st.tg_hold = 1407;
    p25_sm_event(p25_sm_get_ctx(), &opts, &st,
                 &(p25_sm_event_t){.type = P25_SM_EV_GRANT,
                                   .slot = -1,
                                   .channel = ch,
                                   .tg = 1406,
                                   .src = 2406,
                                   .svc_bits = 0x00,
                                   .is_group = 1});
    rc |= expect_true("patched supergroup mode B not readmitted by held member", st.p25_sm_tune_count == before);
    st.tg_hold = 0;

    rc |= expect_true("session-avoid patched supergroup", dsd_tg_policy_session_avoid_add(&st, 1408) == 0);
    p25_patch_add_wgid(&st, 1408, 1409);
    p25_sm_event(p25_sm_get_ctx(), &opts, &st,
                 &(p25_sm_event_t){.type = P25_SM_EV_GRANT,
                                   .slot = -1,
                                   .channel = ch,
                                   .tg = 1408,
                                   .src = 2408,
                                   .svc_bits = 0x00,
                                   .is_group = 1});
    rc |= expect_true("patched supergroup session avoid not readmitted by member", st.p25_sm_tune_count == before);
    dsd_tg_policy_session_avoid_clear(&st);
    if (st.p25_sm_tune_count != before) {
        p25_sm_release(p25_sm_get_ctx(), &opts, &st, "explicit-release");
        mark_cc_reacquired(&st);
    }
    opts.trunk_use_allow_list = 1;

    // Explicit mode blocks remain enforced.
    rc |= expect_true("seed group B", seed_exact(&st, 1102, "B", "BLOCK", 0, 0) == 0);
    before = st.p25_sm_tune_count;
    opts.trunk_is_tuned = 0;
    p25_sm_event(p25_sm_get_ctx(), &opts, &st,
                 &(p25_sm_event_t){.type = P25_SM_EV_GRANT,
                                   .slot = -1,
                                   .channel = ch,
                                   .tg = 1102,
                                   .src = 2102,
                                   .svc_bits = 0x00,
                                   .is_group = 1});
    rc |= expect_true("group mode B blocked", st.p25_sm_tune_count == before);

    rc |= expect_true("seed group DE", seed_exact(&st, 1103, "DE", "ENC", 0, 0) == 0);
    before = st.p25_sm_tune_count;
    opts.trunk_is_tuned = 0;
    p25_sm_event(p25_sm_get_ctx(), &opts, &st,
                 &(p25_sm_event_t){.type = P25_SM_EV_GRANT,
                                   .slot = -1,
                                   .channel = ch,
                                   .tg = 1103,
                                   .src = 2103,
                                   .svc_bits = 0x00,
                                   .is_group = 1});
    rc |= expect_true("group mode DE blocked", st.p25_sm_tune_count == before);

    // Runtime encryption lockout uses a silent probe and must not persist as a
    // TG policy block for a later clear call.
    rc |= expect_true("seed mixed-mode group", seed_exact(&st, 1104, "A", "MIXED", 0, 0) == 0);
    p25_sm_release(p25_sm_get_ctx(), &opts, &st, "explicit-release");
    mark_cc_reacquired(&st);
    opts.trunk_tune_enc_calls = 0;
    opts.trunk_is_tuned = 0;
    before = st.p25_sm_tune_count;
    p25_sm_event(p25_sm_get_ctx(), &opts, &st,
                 &(p25_sm_event_t){.type = P25_SM_EV_GRANT,
                                   .slot = -1,
                                   .channel = ch,
                                   .tg = 1104,
                                   .src = 2104,
                                   .svc_bits = 0x40,
                                   .is_group = 1});
    rc |= expect_true("encrypted mixed-mode grant probes", st.p25_sm_tune_count == before + 1);
    rc |= expect_true("encrypted mixed-mode probe is pending",
                      st.p25_crypto_state[0] == DSD_P25_CRYPTO_ENCRYPTED_PENDING);
    rc |= expect_true("encrypted grant alone does not arm blocked-call cache", enc_tg_cache_is_absent(&st, 1104U));
    p25_sm_release(p25_sm_get_ctx(), &opts, &st, "explicit-release");
    mark_cc_reacquired(&st);
    before = st.p25_sm_tune_count;
    opts.trunk_is_tuned = 0;
    p25_sm_event(p25_sm_get_ctx(), &opts, &st,
                 &(p25_sm_event_t){.type = P25_SM_EV_GRANT,
                                   .slot = -1,
                                   .channel = ch,
                                   .tg = 1104,
                                   .src = 2105,
                                   .svc_bits = 0x00,
                                   .is_group = 1});
    rc |= expect_true("later clear mixed-mode grant tunes", st.p25_sm_tune_count == before + 1);
    opts.trunk_tune_enc_calls = 1;

    // A grant blocked while a TDMA companion slot carries an unrelated clear
    // call must leave that slot alone. Blocked grants no longer emit a lockout
    // notice at all -- the ledger is armed from confirmed voice, not from the
    // service-options bit -- and the notice they used to emit named slot 0
    // unconditionally, so a slot-1 target overwrote slot 0's live call row.
    {
        static dsd_opts comp_opts;
        static dsd_state comp_st;
        DSD_MEMSET(&comp_opts, 0, sizeof comp_opts);
        DSD_MEMSET(&comp_st, 0, sizeof comp_st);
        comp_opts.trunk_enable = 1;
        comp_opts.trunk_tune_group_calls = 1;
        comp_opts.trunk_tune_enc_calls = 0;
        comp_opts.trunk_use_allow_list = 1; // makes the unlisted grant below blocked
        comp_st.p25_cc_freq = 851000000;
        comp_st.lastsynctype = DSD_SYNC_P25P2_POS;
        comp_st.synctype = DSD_SYNC_P25P2_POS;
        seed_tdma_iden(&comp_st, id);
        comp_st.event_history_s = calloc(2, sizeof(Event_History_I));
        rc |= expect_true("companion history allocated", comp_st.event_history_s != NULL);
        if (comp_st.event_history_s != NULL) {
            for (int i = 0; i < 2; i++) {
                init_event_history(&comp_st.event_history_s[i], 0, 255);
            }
            p25_sm_init_ctx(p25_sm_get_ctx(), &comp_opts, &comp_st);

            const dsd_call_observation clear_call = {
                .protocol = DSD_SYNC_P25P2_POS,
                .slot = 0U,
                .kind = DSD_CALL_KIND_GROUP_VOICE,
                .ota_target_id = 2000,
                .policy_target_id = 2000,
                .ota_source_id = 2400,
                .observed_m = dsd_decode_now_mono_s(),
            };
            rc |= expect_true("companion clear call seeded",
                              dsd_call_state_observe(&comp_st, &clear_call, DSD_CALL_BOUNDARY_BEGIN) > 0);
            for (int i = 0; i < 3; i++) {
                watchdog_event_current(&comp_opts, &comp_st, 0);
                watchdog_event_history(&comp_opts, &comp_st, 0);
            }

            dsd_call_snapshot before_call;
            rc |= expect_true("companion clear call active", dsd_call_state_get(&comp_st, 0U, &before_call) > 0
                                                                 && before_call.phase == DSD_CALL_PHASE_ACTIVE);
            char before_row[sizeof(comp_st.event_history_s[0].Event_History_Items[0].event_string)];
            DSD_SNPRINTF(before_row, sizeof before_row, "%s",
                         comp_st.event_history_s[0].Event_History_Items[0].event_string);

            // Encrypted-flagged grant for the companion slot's target. The row
            // is compared before the next event tick, which would rebuild it
            // from the canonical call and hide a transient flush.
            p25_sm_event(p25_sm_get_ctx(), &comp_opts, &comp_st,
                         &(p25_sm_event_t){.type = P25_SM_EV_GRANT,
                                           .slot = -1,
                                           .channel = ch,
                                           .tg = 2001,
                                           .src = 2401,
                                           .svc_bits = 0x40,
                                           .is_group = 1});

            rc |= expect_true("blocked grant does not arm the ledger", enc_tg_cache_is_absent(&comp_st, 2001U));
            rc |= expect_true("a grant blocked for another reason leaves the count at zero",
                              dsd_enc_lockout_active_count(&comp_st) == 0);
            rc |= expect_true("blocked grant leaves companion event row intact",
                              strcmp(before_row, comp_st.event_history_s[0].Event_History_Items[0].event_string) == 0);
            dsd_call_snapshot after_call;
            rc |= expect_true(
                "blocked grant leaves companion call active",
                dsd_call_state_get(&comp_st, 0U, &after_call) > 0 && after_call.phase == DSD_CALL_PHASE_ACTIVE
                    && after_call.ota_target_id == before_call.ota_target_id && after_call.epoch == before_call.epoch);

            free(comp_st.event_history_s);
            comp_st.event_history_s = NULL;
        }
        dsd_state_ext_free_all(&comp_st);
        p25_sm_init_ctx(p25_sm_get_ctx(), &opts, &st);
    }

    // A target is probed once, retained only after authoritative crypto
    // metadata proves it cannot be decrypted, and recovered by a clear grant.
    {
        static dsd_opts cache_opts;
        static dsd_state cache_st;
        DSD_MEMSET(&cache_opts, 0, sizeof cache_opts);
        DSD_MEMSET(&cache_st, 0, sizeof cache_st);
        cache_opts.trunk_enable = 1;
        cache_opts.trunk_tune_group_calls = 1;
        cache_opts.trunk_tune_private_calls = 1;
        cache_opts.trunk_tune_data_calls = 1;
        cache_opts.trunk_tune_enc_calls = 0;
        cache_st.p25_cc_freq = 851000000;
        seed_fdma_iden(&cache_st, id);
        p25_sm_init_ctx(p25_sm_get_ctx(), &cache_opts, &cache_st);

        before = cache_st.p25_sm_tune_count;
        p25_sm_event(p25_sm_get_ctx(), &cache_opts, &cache_st,
                     &(p25_sm_event_t){.type = P25_SM_EV_GRANT,
                                       .slot = -1,
                                       .channel = ch,
                                       .tg = 1300,
                                       .src = 2300,
                                       .svc_bits = P25_SM_SVC_UNKNOWN,
                                       .is_group = 1});
        rc |= expect_true("unknown-svc grant initially tunes", cache_st.p25_sm_tune_count == before + 1);
        rc |= expect_true("unknown-svc probe starts pending",
                          cache_st.p25_crypto_state[0] == DSD_P25_CRYPTO_ENCRYPTED_PENDING);
        rc |= expect_true("pending probe does not arm cache", enc_tg_cache_is_absent(&cache_st, 1300U));

        rc |= expect_true("missing AES key classifies probe blocked",
                          classify_current_call_without_key(&cache_opts, &cache_st, 1300) == DSD_P25_CRYPTO_BLOCKED);
        rc |= expect_true("blocked group probe arms typed lockout", !enc_call_cache_is_absent(&cache_st, 1300U, 1));
        mark_cc_reacquired(&cache_st);
        dsd_enc_lockout_entry lockout_entry;
        rc |= expect_true("blocked probe records crypto evidence",
                          dsd_enc_lockout_lookup(&cache_st, 1300U, 1, &lockout_entry) && lockout_entry.algid == 0x84
                              && lockout_entry.keyid == 0x2714);
        // What the monitor's ENC LOCKOUT reading shows. It counts targets in the
        // ledger, so it moves once when a target is confirmed undecryptable and
        // then holds, however many grants for it the control channel repeats --
        // counting the refusals instead read 150 on a site that had carried about
        // a dozen transmissions.
        rc |= expect_true("confirmed lockout is one active entry", dsd_enc_lockout_active_count(&cache_st) == 1);
        before = cache_st.p25_sm_tune_count;
        cache_opts.trunk_is_tuned = 0;
        p25_sm_event(p25_sm_get_ctx(), &cache_opts, &cache_st,
                     &(p25_sm_event_t){.type = P25_SM_EV_GRANT,
                                       .slot = -1,
                                       .channel = ch,
                                       .tg = 1300,
                                       .src = 2301,
                                       .svc_bits = P25_SM_SVC_UNKNOWN,
                                       .is_group = 1});
        rc |= expect_true("unknown-svc grant suppressed by lockout", cache_st.p25_sm_tune_count == before);

        p25_sm_event(p25_sm_get_ctx(), &cache_opts, &cache_st,
                     &(p25_sm_event_t){.type = P25_SM_EV_GRANT,
                                       .slot = -1,
                                       .channel = ch,
                                       .tg = 1300,
                                       .src = 2301,
                                       .svc_bits = 0x40,
                                       .is_group = 1});
        rc |= expect_true("explicit encrypted grant suppressed by lockout", cache_st.p25_sm_tune_count == before);
        rc |= expect_true("repeated grants for one target do not inflate the count",
                          dsd_enc_lockout_active_count(&cache_st) == 1);
        rc |= expect_true("lockout stays armed with no retry backoff", !enc_call_cache_is_absent(&cache_st, 1300U, 1));
        rc |= expect_true("enc lockout does not add TG policy", tg_policy_is_absent(&cache_st, 1300U));

        cache_opts.trunk_is_tuned = 0;
        p25_sm_event(p25_sm_get_ctx(), &cache_opts, &cache_st,
                     &(p25_sm_event_t){.type = P25_SM_EV_GRANT,
                                       .slot = -1,
                                       .channel = ch,
                                       .tg = 1300,
                                       .src = 2302,
                                       .svc_bits = 0x00,
                                       .is_group = 1});
        rc |= expect_true("explicit clear grant bypasses enc lockout", cache_st.p25_sm_tune_count == before + 1);
        rc |= expect_true("explicit clear grant releases enc lockout", enc_tg_cache_is_absent(&cache_st, 1300U));
        rc |= expect_true("explicit clear grant does not add TG policy", tg_policy_is_absent(&cache_st, 1300U));
        p25_sm_release(p25_sm_get_ctx(), &cache_opts, &cache_st, "explicit-release");
        mark_cc_reacquired(&cache_st);

        p25_sm_note_encrypted_call_typed(&cache_opts, &cache_st, 1301, 1, 0x84, 0x2714);
        rc |= expect_true("seed locked group target", !enc_tg_cache_is_absent(&cache_st, 1301U));
        // New key material bumps the epoch: the entry is retained but stale,
        // so the next grant is admitted as one re-verification probe.
        dsd_enc_lockout_bump_key_epoch(&cache_st);
        rc |= expect_true("key change leaves entry stale", enc_tg_cache_is_absent(&cache_st, 1301U)
                                                               && dsd_enc_lockout_lookup(&cache_st, 1301U, 1, NULL));
        before = cache_st.p25_sm_tune_count;
        p25_sm_event(p25_sm_get_ctx(), &cache_opts, &cache_st,
                     &(p25_sm_event_t){.type = P25_SM_EV_GRANT,
                                       .slot = -1,
                                       .channel = ch,
                                       .tg = 1301,
                                       .src = 2303,
                                       .svc_bits = P25_SM_SVC_UNKNOWN,
                                       .is_group = 1});
        rc |= expect_true("stale-epoch lockout permits new probe", cache_st.p25_sm_tune_count == before + 1);
        rc |= expect_true("probe re-confirmation re-locks at current epoch",
                          classify_current_call_without_key(&cache_opts, &cache_st, 1301) == DSD_P25_CRYPTO_BLOCKED
                              && !enc_tg_cache_is_absent(&cache_st, 1301U));
        p25_sm_release(p25_sm_get_ctx(), &cache_opts, &cache_st, "explicit-release");
        mark_cc_reacquired(&cache_st);

        p25_sm_note_encrypted_call_typed(&cache_opts, &cache_st, 1302, 1, 0x84, 0x2714);
        cache_opts.trunk_tune_enc_calls = 1;
        before = cache_st.p25_sm_tune_count;
        p25_sm_event(p25_sm_get_ctx(), &cache_opts, &cache_st,
                     &(p25_sm_event_t){.type = P25_SM_EV_GRANT,
                                       .slot = -1,
                                       .channel = ch,
                                       .tg = 1302,
                                       .src = 2304,
                                       .svc_bits = 0x40,
                                       .is_group = 1});
        rc |= expect_true("encrypted-follow mode ignores blocked-call cache", cache_st.p25_sm_tune_count == before + 1);
        p25_sm_release(p25_sm_get_ctx(), &cache_opts, &cache_st, "explicit-release");
        mark_cc_reacquired(&cache_st);
        cache_opts.trunk_tune_enc_calls = 0;

        p25_sm_note_encrypted_call_typed(&cache_opts, &cache_st, 1303, 1, 0x84, 0x2714);
        p25_patch_set_kas(&cache_st, 1303, /*key*/ 0, /*alg*/ 0x84, /*ssn*/ 1);
        before = cache_st.p25_sm_tune_count;
        p25_sm_event(p25_sm_get_ctx(), &cache_opts, &cache_st,
                     &(p25_sm_event_t){.type = P25_SM_EV_GRANT,
                                       .slot = -1,
                                       .channel = ch,
                                       .tg = 1303,
                                       .src = 2305,
                                       .svc_bits = 0x40,
                                       .is_group = 1});
        rc |=
            expect_true("regroup clear override bypasses blocked-call cache", cache_st.p25_sm_tune_count == before + 1);
        rc |=
            expect_true("regroup clear override clears matching cache entry", enc_tg_cache_is_absent(&cache_st, 1303U));
        p25_sm_release(p25_sm_get_ctx(), &cache_opts, &cache_st, "explicit-release");
        mark_cc_reacquired(&cache_st);

        // A locked-out supergroup stays locked out while its patch is active.
        // The lockout is keyed on the over-the-air SG, and its member WGs
        // never carry the traffic themselves, so an unlocked member must not
        // readmit the SG's grants (a retune / re-lock cycle per grant update).
        p25_sm_note_encrypted_call_typed(&cache_opts, &cache_st, 1304, 1, 0x84, 0x0004);
        p25_patch_add_wgid(&cache_st, 1304, 1305);
        p25_patch_add_wgid(&cache_st, 1304, 1306);
        p25_patch_set_kas(&cache_st, 1304, /*key*/ 0x0004, /*alg*/ 0x84, /*ssn*/ 10);
        before = cache_st.p25_sm_tune_count;
        cache_opts.trunk_is_tuned = 0;
        p25_sm_event(p25_sm_get_ctx(), &cache_opts, &cache_st,
                     &(p25_sm_event_t){.type = P25_SM_EV_GRANT,
                                       .slot = -1,
                                       .channel = ch,
                                       .tg = 1304,
                                       .src = 2306,
                                       .svc_bits = 0x40,
                                       .is_group = 1});
        rc |= expect_true("locked patched supergroup encrypted grant suppressed", cache_st.p25_sm_tune_count == before);
        p25_sm_event(p25_sm_get_ctx(), &cache_opts, &cache_st,
                     &(p25_sm_event_t){.type = P25_SM_EV_GRANT,
                                       .slot = -1,
                                       .channel = ch,
                                       .tg = 1304,
                                       .src = 2306,
                                       .svc_bits = P25_SM_SVC_UNKNOWN,
                                       .is_group = 1});
        rc |=
            expect_true("locked patched supergroup unknown-svc grant suppressed", cache_st.p25_sm_tune_count == before);
        rc |= expect_true("locked patched supergroup keeps its lockout", !enc_tg_cache_is_absent(&cache_st, 1304U));
        if (cache_st.p25_sm_tune_count != before) {
            p25_sm_release(p25_sm_get_ctx(), &cache_opts, &cache_st, "explicit-release");
        }
        mark_cc_reacquired(&cache_st);

        // Group and private calls with the same numeric target retain separate
        // identities, and clear grants remove only the matching type.
        p25_sm_note_encrypted_call_typed(&cache_opts, &cache_st, 1400, 1, 0x84, 0x2714);
        before = cache_st.p25_sm_tune_count;
        p25_sm_event(p25_sm_get_ctx(), &cache_opts, &cache_st,
                     &(p25_sm_event_t){.type = P25_SM_EV_GRANT,
                                       .slot = -1,
                                       .channel = ch,
                                       .dst = 1400,
                                       .src = 2400,
                                       .svc_bits = P25_SM_SVC_UNKNOWN,
                                       .is_group = 0});
        rc |= expect_true("group cache does not suppress same-ID private probe",
                          cache_st.p25_sm_tune_count == before + 1);
        rc |= expect_true("private probe classifies blocked",
                          classify_current_call_without_key(&cache_opts, &cache_st, 1400) == DSD_P25_CRYPTO_BLOCKED);
        rc |= expect_true("group same-ID cache retained", !enc_call_cache_is_absent(&cache_st, 1400U, 1));
        rc |= expect_true("private same-ID cache armed", !enc_call_cache_is_absent(&cache_st, 1400U, 0));
        mark_cc_reacquired(&cache_st);

        before = cache_st.p25_sm_tune_count;
        p25_sm_event(p25_sm_get_ctx(), &cache_opts, &cache_st,
                     &(p25_sm_event_t){.type = P25_SM_EV_GRANT,
                                       .slot = -1,
                                       .channel = ch,
                                       .dst = 1400,
                                       .src = 2401,
                                       .svc_bits = 0x40,
                                       .is_group = 0});
        rc |= expect_true("private encrypted grant suppressed by private cache", cache_st.p25_sm_tune_count == before);
        p25_sm_event(p25_sm_get_ctx(), &cache_opts, &cache_st,
                     &(p25_sm_event_t){.type = P25_SM_EV_GRANT,
                                       .slot = -1,
                                       .channel = ch,
                                       .tg = 1400,
                                       .src = 2402,
                                       .svc_bits = P25_SM_SVC_UNKNOWN,
                                       .is_group = 1});
        rc |= expect_true("group unknown grant suppressed by group cache", cache_st.p25_sm_tune_count == before);

        p25_sm_event(p25_sm_get_ctx(), &cache_opts, &cache_st,
                     &(p25_sm_event_t){.type = P25_SM_EV_GRANT,
                                       .slot = -1,
                                       .channel = ch,
                                       .dst = 1400,
                                       .src = 2403,
                                       .svc_bits = 0x00,
                                       .is_group = 0});
        rc |= expect_true("private clear grant recovers private call", cache_st.p25_sm_tune_count == before + 1);
        rc |= expect_true("private clear removes only private cache", enc_call_cache_is_absent(&cache_st, 1400U, 0));
        rc |=
            expect_true("private clear preserves same-ID group cache", !enc_call_cache_is_absent(&cache_st, 1400U, 1));
        p25_sm_release(p25_sm_get_ctx(), &cache_opts, &cache_st, "explicit-release");
        mark_cc_reacquired(&cache_st);
        before = cache_st.p25_sm_tune_count;
        p25_sm_event(p25_sm_get_ctx(), &cache_opts, &cache_st,
                     &(p25_sm_event_t){.type = P25_SM_EV_GRANT,
                                       .slot = -1,
                                       .channel = ch,
                                       .tg = 1400,
                                       .src = 2404,
                                       .svc_bits = 0x00,
                                       .is_group = 1});
        rc |= expect_true("group clear grant recovers group call", cache_st.p25_sm_tune_count == before + 1);
        rc |= expect_true("group clear removes group cache", enc_call_cache_is_absent(&cache_st, 1400U, 1));
        p25_sm_release(p25_sm_get_ctx(), &cache_opts, &cache_st, "explicit-release");
        mark_cc_reacquired(&cache_st);
        p25_sm_init_ctx(p25_sm_get_ctx(), &opts, &st);
    }

    // Matching hold does not override explicit B/DE blocks in grant-compatible hold mode.
    st.tg_hold = 1102;
    before = st.p25_sm_tune_count;
    opts.trunk_is_tuned = 0;
    p25_sm_event(p25_sm_get_ctx(), &opts, &st,
                 &(p25_sm_event_t){.type = P25_SM_EV_GRANT,
                                   .slot = -1,
                                   .channel = ch,
                                   .tg = 1102,
                                   .src = 2202,
                                   .svc_bits = 0x00,
                                   .is_group = 1});
    rc |= expect_true("hold match still blocked by mode B", st.p25_sm_tune_count == before);
    st.tg_hold = 0;

    // TG 0 is evaluated like any other exact ID.
    p25_sm_release(p25_sm_get_ctx(), &opts, &st, "explicit-release");
    mark_cc_reacquired(&st);
    opts.trunk_is_tuned = 0;
    rc |= expect_true("seed tg0 A", seed_exact(&st, 0, "A", "ZERO-ALLOW", 0, 0) == 0);
    before = st.p25_sm_tune_count;
    p25_sm_event(
        p25_sm_get_ctx(), &opts, &st,
        &(p25_sm_event_t){
            .type = P25_SM_EV_GRANT, .slot = -1, .channel = ch, .tg = 0, .src = 2300, .svc_bits = 0x00, .is_group = 1});
    rc |= expect_true("tg0 allowed row tunes", st.p25_sm_tune_count == before + 1);

    rc |= expect_true("upsert tg0 B", seed_exact(&st, 0, "B", "ZERO-BLOCK", 0, 0) == 0);
    before = st.p25_sm_tune_count;
    opts.trunk_is_tuned = 0;
    p25_sm_event(
        p25_sm_get_ctx(), &opts, &st,
        &(p25_sm_event_t){
            .type = P25_SM_EV_GRANT, .slot = -1, .channel = ch, .tg = 0, .src = 2301, .svc_bits = 0x00, .is_group = 1});
    rc |= expect_true("tg0 blocked row blocks", st.p25_sm_tune_count == before);

    // The SM is the canonical private-grant policy gate.
    p25_sm_release(p25_sm_get_ctx(), &opts, &st, "explicit-release");
    mark_cc_reacquired(&st);
    before = st.p25_sm_tune_count;
    opts.trunk_is_tuned = 0;
    p25_sm_event(p25_sm_get_ctx(), &opts, &st,
                 &(p25_sm_event_t){.type = P25_SM_EV_GRANT,
                                   .slot = -1,
                                   .channel = ch,
                                   .dst = 9001,
                                   .src = 9002,
                                   .svc_bits = 0x00,
                                   .is_group = 0});
    rc |= expect_true("private unknown allowed in allow-list", st.p25_sm_tune_count == before + 1);

    // Explicit data grant wrappers force data-call policy without rewriting service bits.
    {
        static dsd_opts data_opts;
        static dsd_state data_st;
        DSD_MEMSET(&data_opts, 0, sizeof data_opts);
        DSD_MEMSET(&data_st, 0, sizeof data_st);
        data_opts.trunk_enable = 1;
        data_opts.trunk_tune_group_calls = 1;
        data_opts.trunk_tune_private_calls = 1;
        data_opts.trunk_tune_data_calls = 0;
        data_opts.trunk_tune_enc_calls = 1;
        data_st.p25_cc_freq = 851000000;
        seed_fdma_iden(&data_st, id);
        p25_sm_init_ctx(p25_sm_get_ctx(), &data_opts, &data_st);

        before = data_st.p25_sm_tune_count;
        p25_sm_event(p25_sm_get_ctx(), &data_opts, &data_st,
                     &(p25_sm_event_t){.type = P25_SM_EV_GRANT,
                                       .slot = -1,
                                       .channel = ch,
                                       .tg = 3100,
                                       .src = 4100,
                                       .svc_bits = 0x00,
                                       .is_group = 1,
                                       .data_call_override = 1});
        rc |= expect_true("group data clear svc blocked when data disabled", data_st.p25_sm_tune_count == before);
        p25_sm_event(p25_sm_get_ctx(), &data_opts, &data_st,
                     &(p25_sm_event_t){.type = P25_SM_EV_GRANT,
                                       .slot = -1,
                                       .channel = ch,
                                       .dst = 3101,
                                       .src = 4101,
                                       .svc_bits = P25_SM_SVC_UNKNOWN,
                                       .is_group = 0,
                                       .data_call_override = 1});
        rc |= expect_true("indiv data unknown svc blocked when data disabled", data_st.p25_sm_tune_count == before);

        data_opts.trunk_tune_data_calls = 1;
        data_opts.trunk_is_tuned = 0;
        p25_sm_event(p25_sm_get_ctx(), &data_opts, &data_st,
                     &(p25_sm_event_t){.type = P25_SM_EV_GRANT,
                                       .slot = -1,
                                       .channel = ch,
                                       .tg = 3102,
                                       .src = 4102,
                                       .svc_bits = 0x00,
                                       .is_group = 1,
                                       .data_call_override = 1});
        rc |= expect_true("group data clear svc tunes when data enabled", data_st.p25_sm_tune_count == before + 1);
        p25_sm_release(p25_sm_get_ctx(), &data_opts, &data_st, "explicit-release");
        mark_cc_reacquired(&data_st);
        data_opts.trunk_is_tuned = 0;
        before = data_st.p25_sm_tune_count;
        p25_sm_event(p25_sm_get_ctx(), &data_opts, &data_st,
                     &(p25_sm_event_t){.type = P25_SM_EV_GRANT,
                                       .slot = -1,
                                       .channel = ch,
                                       .dst = 3103,
                                       .src = 4103,
                                       .svc_bits = P25_SM_SVC_UNKNOWN,
                                       .is_group = 0,
                                       .data_call_override = 1});
        rc |= expect_true("indiv data unknown svc tunes when data enabled", data_st.p25_sm_tune_count == before + 1);

        p25_sm_release(p25_sm_get_ctx(), &data_opts, &data_st, "explicit-release");
        mark_cc_reacquired(&data_st);
        data_opts.trunk_tune_enc_calls = 0;
        data_opts.trunk_is_tuned = 0;
        before = data_st.p25_sm_tune_count;
        p25_sm_event(p25_sm_get_ctx(), &data_opts, &data_st,
                     &(p25_sm_event_t){.type = P25_SM_EV_GRANT,
                                       .slot = -1,
                                       .channel = ch,
                                       .tg = 3104,
                                       .src = 4104,
                                       .svc_bits = 0x40,
                                       .is_group = 1,
                                       .data_call_override = 1});
        rc |= expect_true("group data raw enc bit blocks when enc disabled", data_st.p25_sm_tune_count == before);
        rc |=
            expect_true("group data raw enc bit does not arm voice enc cache", enc_tg_cache_is_absent(&data_st, 3104U));
        p25_sm_event(p25_sm_get_ctx(), &data_opts, &data_st,
                     &(p25_sm_event_t){.type = P25_SM_EV_GRANT,
                                       .slot = -1,
                                       .channel = ch,
                                       .tg = 3104,
                                       .src = 4105,
                                       .svc_bits = P25_SM_SVC_UNKNOWN,
                                       .is_group = 1});
        rc |= expect_true("svc-less voice grant not skipped after encrypted data grant",
                          data_st.p25_sm_tune_count == before + 1);
        p25_sm_release(p25_sm_get_ctx(), &data_opts, &data_st, "explicit-release");
        mark_cc_reacquired(&data_st);

        p25_emit_enc_lockout_once_typed(&data_opts, &data_st, 0, 3105, /*svc*/ 0x40, 1, 0x84, 0x2714);
        rc |= expect_true("seed transient voice enc cache", !enc_tg_cache_is_absent(&data_st, 3105U));
        before = data_st.p25_sm_tune_count;
        data_opts.trunk_is_tuned = 0;
        p25_sm_event(p25_sm_get_ctx(), &data_opts, &data_st,
                     &(p25_sm_event_t){.type = P25_SM_EV_GRANT,
                                       .slot = -1,
                                       .channel = ch,
                                       .tg = 3105,
                                       .src = 4106,
                                       .svc_bits = P25_SM_SVC_UNKNOWN,
                                       .is_group = 1,
                                       .data_call_override = 1});
        rc |= expect_true("svc-less group data grant ignores voice enc cache", data_st.p25_sm_tune_count == before + 1);
        rc |= expect_true("svc-less group data grant preserves voice enc cache",
                          !enc_tg_cache_is_absent(&data_st, 3105U));
        p25_sm_release(p25_sm_get_ctx(), &data_opts, &data_st, "explicit-release");
        mark_cc_reacquired(&data_st);

        data_opts.trunk_tune_data_calls = 0;
        data_opts.trunk_is_tuned = 0;
        before = data_st.p25_sm_tune_count;
        p25_sm_event(p25_sm_get_ctx(), &data_opts, &data_st,
                     &(p25_sm_event_t){.type = P25_SM_EV_GRANT,
                                       .slot = -1,
                                       .channel = ch,
                                       .tg = 3105,
                                       .src = 4107,
                                       .svc_bits = 0x00,
                                       .is_group = 1,
                                       .data_call_override = 1});
        rc |= expect_true("clear group data grant blocked when data disabled", data_st.p25_sm_tune_count == before);
        rc |= expect_true("clear group data grant preserves voice enc cache", !enc_tg_cache_is_absent(&data_st, 3105U));
        p25_sm_event(p25_sm_get_ctx(), &data_opts, &data_st,
                     &(p25_sm_event_t){.type = P25_SM_EV_GRANT,
                                       .slot = -1,
                                       .channel = ch,
                                       .tg = 3105,
                                       .src = 4108,
                                       .svc_bits = P25_SM_SVC_UNKNOWN,
                                       .is_group = 1});
        rc |= expect_true("svc-less voice grant remains suppressed after clear data grant",
                          data_st.p25_sm_tune_count == before);
        p25_sm_init_ctx(p25_sm_get_ctx(), &opts, &st);
    }

    // Priority preemption: preempt-flagged low-priority candidate does not displace.
    rc |= expect_true("seed active high", seed_exact(&st, 1200, "A", "ACTIVE-HIGH", 80, 0) == 0);
    rc |= expect_true("seed candidate low preempt", seed_exact(&st, 1201, "A", "CAND-LOW", 10, 1) == 0);
    p25_sm_release(p25_sm_get_ctx(), &opts, &st, "explicit-release");
    mark_cc_reacquired(&st);
    before = st.p25_sm_tune_count;
    opts.trunk_is_tuned = 0;
    p25_sm_event(p25_sm_get_ctx(), &opts, &st,
                 &(p25_sm_event_t){.type = P25_SM_EV_GRANT,
                                   .slot = -1,
                                   .channel = ch,
                                   .tg = 1200,
                                   .src = 2200,
                                   .svc_bits = 0x00,
                                   .is_group = 1});
    rc |= expect_true("active high tuned", st.p25_sm_tune_count == before + 1);
    before = st.p25_sm_tune_count;
    p25_sm_event(p25_sm_get_ctx(), &opts, &st,
                 &(p25_sm_event_t){.type = P25_SM_EV_GRANT,
                                   .slot = -1,
                                   .channel = ch,
                                   .tg = 1201,
                                   .src = 2201,
                                   .svc_bits = 0x00,
                                   .is_group = 1});
    rc |= expect_true("low preempt candidate blocked", st.p25_sm_tune_count == before);

    // Priority preemption: higher-priority candidate without preempt flag does not displace.
    rc |= expect_true("seed candidate high no-preempt", seed_exact(&st, 1203, "A", "CAND-HIGH-NP", 95, 0) == 0);
    before = st.p25_sm_tune_count;
    p25_sm_event(p25_sm_get_ctx(), &opts, &st,
                 &(p25_sm_event_t){.type = P25_SM_EV_GRANT,
                                   .slot = -1,
                                   .channel = ch,
                                   .tg = 1203,
                                   .src = 2203,
                                   .svc_bits = 0x00,
                                   .is_group = 1});
    rc |= expect_true("high candidate without preempt flag blocked", st.p25_sm_tune_count == before);

    // Priority preemption: higher-priority preempt candidate displaces.
    rc |= expect_true("seed candidate high preempt", seed_exact(&st, 1202, "A", "CAND-HIGH", 95, 1) == 0);
    before = st.p25_sm_tune_count;
    p25_sm_event(p25_sm_get_ctx(), &opts, &st,
                 &(p25_sm_event_t){.type = P25_SM_EV_GRANT,
                                   .slot = -1,
                                   .channel = ch,
                                   .tg = 1202,
                                   .src = 2202,
                                   .svc_bits = 0x00,
                                   .is_group = 1});
    rc |= expect_true("high preempt candidate reused carrier",
                      st.p25_sm_tune_count == before && p25_sm_get_ctx()->vc_tg == 1202);

    /* WP-D1: a policy edit must drive actual cross-frequency P25 preemption. */
    p25_sm_release(p25_sm_get_ctx(), &opts, &st, "explicit-release");
    mark_cc_reacquired(&st);
    dsd_tg_policy_clear(&st);
    (void)dsd_test_setenv("DSD_NEO_TG_PREEMPT_MIN_DWELL_MS", "750", 1);
    (void)dsd_test_setenv("DSD_NEO_TG_PREEMPT_COOLDOWN_MS", "1000", 1);
    dsd_neo_config_init(); /* the policy reads both from the runtime config */
    seed_fdma_iden(&st, 7);
    const int d1_channel = 0x7010;
    rc |= expect_true("seed D1 active", seed_exact(&st, 1600, "A", "D1 active", 25, 0) == 0);
    rc |= expect_true("seed D1 candidate", seed_exact(&st, 1601, "A", "D1 candidate", 75, 0) == 0);
    p25_sm_event(p25_sm_get_ctx(), &opts, &st,
                 &(p25_sm_event_t){.type = P25_SM_EV_GRANT,
                                   .slot = -1,
                                   .channel = d1_channel,
                                   .tg = 1600,
                                   .src = 2600,
                                   .svc_bits = 0,
                                   .is_group = 1});
    st.synctype = DSD_SYNC_P25P1_POS;
    p25_sm_event_t voice = p25_sm_ev_active(0);
    p25_sm_event(p25_sm_get_ctx(), &opts, &st, &voice);
    before = st.p25_sm_tune_count;
    p25_sm_event_t candidate = {.type = P25_SM_EV_GRANT,
                                .slot = -1,
                                .channel = d1_channel + 1,
                                .tg = 1601,
                                .src = 2601,
                                .svc_bits = 0,
                                .is_group = 1};
    /* Age only the policy bookkeeping; no wall-clock sleep or timing race. */
    dsd_tg_policy_decision active_decision;
    dsd_tg_policy_evaluate_group_call(&opts, &st, 1600, 2600, 0, 0, &active_decision);
    dsd_tg_policy_call_route active_route = {
        .target_id = 1600, .source_id = 2600, .freq_hz = st.p25_vc_freq[0], .channel = d1_channel, .slot = -1};
    dsd_tg_policy_clear_active_call(&st, -1);
    dsd_tg_policy_note_active_call(&st, &active_route, &active_decision, dsd_decode_now_mono_s() - 2.0);
    p25_sm_event(p25_sm_get_ctx(), &opts, &st, &candidate);
    rc |= expect_true("[P25 SM] preempt-flag-off preserves active lower priority call",
                      st.p25_sm_tune_count == before && p25_sm_get_ctx()->vc_tg == 1600);
    dsd_tg_policy_entry edited = {.preempt = 1};
    rc |= expect_true("enable D1 preempt through policy API",
                      dsd_tg_policy_set_fields(&st, 1601, 1601, &edited, DSD_TG_POLICY_FIELD_PREEMPT) == 0);
    /* The SM's follow time is what dwell runs from: age it rather than the ledger. */
    dsd_tg_policy_clear_active_call(&st, -1);
    p25_sm_get_ctx()->slots[0].followed_since_m = dsd_decode_now_mono_s();
    p25_sm_event(p25_sm_get_ctx(), &opts, &st, &candidate);
    rc |= expect_true("D1 preempt respects dwell", st.p25_sm_tune_count == before);
    p25_sm_get_ctx()->slots[0].followed_since_m = dsd_decode_now_mono_s() - 2.0;
    p25_sm_event(p25_sm_get_ctx(), &opts, &st, &candidate);
    rc |= expect_true("[P25 SM] preempt-policy-allow",
                      st.p25_sm_tune_count == before + 1 && p25_sm_get_ctx()->vc_tg == 1601);
    p25_sm_event(p25_sm_get_ctx(), &opts, &st, &voice);
    rc |= expect_true("D1 preempt canonical call replaced",
                      active_call_matches(&st, 0, DSD_CALL_KIND_GROUP_VOICE, 1601, 1601, 2601));

    (void)dsd_test_setenv("DSD_NEO_TG_PREEMPT_MIN_DWELL_MS", "0", 1);
    (void)dsd_test_setenv("DSD_NEO_TG_PREEMPT_COOLDOWN_MS", "0", 1);
    dsd_neo_config_init(); /* the policy reads both from the runtime config */

    // Patch-member priority/preempt displaces using the matched member policy, not the OTA SG's default priority.
    p25_sm_release(p25_sm_get_ctx(), &opts, &st, "explicit-release");
    mark_cc_reacquired(&st);
    rc |= expect_true("seed patch active base", seed_exact(&st, 1500, "A", "PATCH-ACTIVE", 80, 0) == 0);
    rc |= expect_true("seed patch member preempt", seed_exact(&st, 1502, "A", "PATCH-PREEMPT", 95, 1) == 0);
    p25_patch_add_wgid(&st, 1501, 1502);
    before = st.p25_sm_tune_count;
    opts.trunk_is_tuned = 0;
    p25_sm_event(p25_sm_get_ctx(), &opts, &st,
                 &(p25_sm_event_t){.type = P25_SM_EV_GRANT,
                                   .slot = -1,
                                   .channel = ch,
                                   .tg = 1500,
                                   .src = 2500,
                                   .svc_bits = 0x00,
                                   .is_group = 1});
    rc |= expect_true("patch preempt active tuned", st.p25_sm_tune_count == before + 1);
    before = st.p25_sm_tune_count;
    p25_sm_event(p25_sm_get_ctx(), &opts, &st,
                 &(p25_sm_event_t){.type = P25_SM_EV_GRANT,
                                   .slot = -1,
                                   .channel = ch,
                                   .tg = 1501,
                                   .src = 2501,
                                   .svc_bits = 0x00,
                                   .is_group = 1});
    rc |= expect_true("patch member preempt reuses carrier",
                      st.p25_sm_tune_count == before && p25_sm_get_ctx()->vc_tg == 1502);
    rc |= expect_true("patch member preempt policy target", p25_sm_get_ctx()->slots[0].target_id == 1502);

    // Same-frequency TDMA grants update one slot without clearing the other slot's patch policy mapping.
    {
        static dsd_opts dual_opts;
        static dsd_state dual_st;
        DSD_MEMSET(&dual_opts, 0, sizeof dual_opts);
        DSD_MEMSET(&dual_st, 0, sizeof dual_st);
        dual_opts.trunk_enable = 1;
        dual_opts.trunk_tune_group_calls = 1;
        dual_opts.trunk_tune_private_calls = 1;
        dual_opts.trunk_tune_data_calls = 1;
        dual_opts.trunk_tune_enc_calls = 1;
        dual_opts.trunk_use_allow_list = 1;
        dual_st.p25_cc_freq = 851000000;
        seed_tdma_iden(&dual_st, id);
        p25_sm_init_ctx(p25_sm_get_ctx(), &dual_opts, &dual_st);

        rc |= expect_true("seed dual slot member 0", seed_exact(&dual_st, 1502, "A", "SLOT0-MEMBER", 0, 0) == 0);
        rc |= expect_true("seed dual slot member 1", seed_exact(&dual_st, 1602, "A", "SLOT1-MEMBER", 0, 0) == 0);
        p25_patch_add_wgid(&dual_st, 1501, 1502);
        p25_patch_add_wgid(&dual_st, 1601, 1602);

        p25_sm_event(p25_sm_get_ctx(), &dual_opts, &dual_st,
                     &(p25_sm_event_t){.type = P25_SM_EV_GRANT,
                                       .slot = -1,
                                       .channel = 0x100B,
                                       .tg = 1601,
                                       .src = 2601,
                                       .svc_bits = 0x00,
                                       .is_group = 1});
        p25_sm_ctx_t* dual_ctx = p25_sm_get_ctx();
        unsigned dual_tunes_after_slot1 = dual_st.p25_sm_tune_count;
        rc |= expect_true("dual slot1 grant context",
                          dual_ctx->slots[1].grant_active && dual_ctx->slots[1].target_id == 1602);
        p25_sm_event_t dual_slot1_active = p25_sm_ev_active(1);
        p25_sm_event(dual_ctx, &dual_opts, &dual_st, &dual_slot1_active);
        rc |= expect_true("dual slot1 canonical policy target",
                          active_call_matches(&dual_st, 1U, DSD_CALL_KIND_GROUP_VOICE, 1601U, 1602U, 2601U));
        dual_st.p25_p2_audio_allowed[1] = 1;

        p25_sm_event(p25_sm_get_ctx(), &dual_opts, &dual_st,
                     &(p25_sm_event_t){.type = P25_SM_EV_GRANT,
                                       .slot = -1,
                                       .channel = 0x100A,
                                       .tg = 1501,
                                       .src = 2600,
                                       .svc_bits = 0x00,
                                       .is_group = 1});
        rc |= expect_true("dual slot0 same-carrier no retune", dual_st.p25_sm_tune_count == dual_tunes_after_slot1);
        rc |= expect_true("dual slot0 same-carrier active slot", dual_st.p25_p2_active_slot == 0);
        rc |= expect_true("dual slot0 grant policy target", dual_ctx->slots[0].target_id == 1502);
        rc |= expect_true("dual slot1 canonical policy target preserved",
                          active_call_matches(&dual_st, 1U, DSD_CALL_KIND_GROUP_VOICE, 1601U, 1602U, 2601U));
        rc |= expect_true("dual slot1 active preserved",
                          dual_ctx->slots[1].voice_active == 1 && dual_ctx->slots[1].target_id == 1602);
        rc |= expect_true("dual slot0 grant context",
                          dual_ctx->slots[0].grant_active && dual_ctx->slots[0].target_id == 1502);

        rc |= expect_true("seed same-slot replacement", seed_exact(&dual_st, 1701, "A", "SLOT0-REPL", 0, 0) == 0);
        p25_sm_event(p25_sm_get_ctx(), &dual_opts, &dual_st,
                     &(p25_sm_event_t){.type = P25_SM_EV_GRANT,
                                       .slot = -1,
                                       .channel = 0x100A,
                                       .tg = 1701,
                                       .src = 2701,
                                       .svc_bits = 0x00,
                                       .is_group = 1});
        rc |= expect_true("dual same-slot replacement no retune", dual_st.p25_sm_tune_count == dual_tunes_after_slot1);
        rc |= expect_true("dual same-slot replacement target",
                          dual_ctx->slots[0].grant_active && dual_ctx->slots[0].target_id == 1701);
        rc |= expect_true("dual same-slot preserves other slot",
                          dual_ctx->slots[1].voice_active == 1 && dual_ctx->slots[1].target_id == 1602);

        dual_ctx->slots[1].voice_active = 0;
        dual_ctx->slots[1].last_active_m = 0.0;
        dual_st.p25_p2_audio_allowed[1] = 0;
        p25_sm_event(p25_sm_get_ctx(), &dual_opts, &dual_st,
                     &(p25_sm_event_t){.type = P25_SM_EV_GRANT,
                                       .slot = -1,
                                       .channel = 0x100B,
                                       .tg = 1701,
                                       .src = 2702,
                                       .svc_bits = 0x00,
                                       .is_group = 1});
        rc |= expect_true("dual moved target no retune", dual_st.p25_sm_tune_count == dual_tunes_after_slot1);
        rc |= expect_true("dual moved target active slot", dual_st.p25_p2_active_slot == 1);
        rc |= expect_true("dual moved target clears old slot", dual_ctx->slots[0].grant_active == 0);
        rc |= expect_true("dual moved target stores new slot",
                          dual_ctx->slots[1].grant_active && dual_ctx->slots[1].target_id == 1701);
        dsd_state_ext_free_all(&dual_st);
    }

    // Group TG IDs and individual RID destinations are separate namespaces.
    {
        static dsd_opts namespace_opts;
        static dsd_state namespace_st;
        DSD_MEMSET(&namespace_opts, 0, sizeof namespace_opts);
        DSD_MEMSET(&namespace_st, 0, sizeof namespace_st);
        namespace_opts.trunk_enable = 1;
        namespace_opts.trunk_tune_group_calls = 1;
        namespace_opts.trunk_tune_private_calls = 1;
        namespace_opts.trunk_tune_data_calls = 1;
        namespace_opts.trunk_tune_enc_calls = 1;
        namespace_opts.trunk_use_allow_list = 1;
        namespace_st.p25_cc_freq = 851000000;
        seed_tdma_iden(&namespace_st, id);
        p25_sm_init_ctx(p25_sm_get_ctx(), &namespace_opts, &namespace_st);

        rc |= expect_true("seed namespace group", seed_exact(&namespace_st, 1234, "A", "GROUP-SAME-RID", 0, 0) == 0);
        p25_sm_event(p25_sm_get_ctx(), &namespace_opts, &namespace_st,
                     &(p25_sm_event_t){.type = P25_SM_EV_GRANT,
                                       .slot = -1,
                                       .channel = 0x100A,
                                       .dst = 1234,
                                       .src = 4234,
                                       .svc_bits = 0x00,
                                       .is_group = 0});
        p25_sm_ctx_t* namespace_ctx = p25_sm_get_ctx();
        unsigned namespace_tunes_after_private = namespace_st.p25_sm_tune_count;
        rc |= expect_true("namespace private slot0 stored",
                          namespace_ctx->slots[0].grant_active && namespace_ctx->slots[0].target_id == 1234
                              && namespace_ctx->slots[0].is_group == 0 && namespace_ctx->slots[0].dst == 1234);
        p25_sm_event_t namespace_private_active = p25_sm_ev_active(0);
        p25_sm_event(namespace_ctx, &namespace_opts, &namespace_st, &namespace_private_active);
        rc |= expect_true("namespace private canonical call",
                          active_call_matches(&namespace_st, 0U, DSD_CALL_KIND_PRIVATE_VOICE, 1234U, 1234U, 4234U));
        namespace_st.p25_p2_audio_allowed[0] = 1;

        p25_sm_event(p25_sm_get_ctx(), &namespace_opts, &namespace_st,
                     &(p25_sm_event_t){.type = P25_SM_EV_GRANT,
                                       .slot = -1,
                                       .channel = 0x100B,
                                       .tg = 1234,
                                       .src = 5234,
                                       .svc_bits = 0x00,
                                       .is_group = 1});
        rc |= expect_true("namespace group same-carrier no retune",
                          namespace_st.p25_sm_tune_count == namespace_tunes_after_private);
        rc |= expect_true("namespace private slot preserved",
                          namespace_ctx->slots[0].grant_active && namespace_ctx->slots[0].voice_active == 1
                              && namespace_ctx->slots[0].target_id == 1234 && namespace_ctx->slots[0].is_group == 0
                              && namespace_ctx->slots[0].dst == 1234);
        rc |= expect_true("namespace group slot stored",
                          namespace_ctx->slots[1].grant_active && namespace_ctx->slots[1].target_id == 1234
                              && namespace_ctx->slots[1].is_group == 1 && namespace_ctx->slots[1].ota_tg == 1234);
        dsd_state_ext_free_all(&namespace_st);
    }

    (void)dsd_test_unsetenv("DSD_NEO_TG_PREEMPT_MIN_DWELL_MS");
    (void)dsd_test_unsetenv("DSD_NEO_TG_PREEMPT_COOLDOWN_MS");
    dsd_neo_config_init(); /* the policy reads both from the runtime config */

    // The core regression for the grant path: a 60 s voice-channel dwell does not age the members.
    rc |= patch_member_hold_after(60U, 10, 1, "patch member hold survives a 60 s voice-channel dwell");
    // Preservation of the TTL: 21 s of control channel without an Add lets the members expire.
    rc |= patch_member_hold_after(0U, 190, 0, "patch member hold expires after 21 s of control channel without an Add");
    rc |= test_patch_catch_all_member();
    rc |= test_patch_media_ranks_before_priority();
    rc |= test_patch_priority_and_hold();
    rc |= test_patch_locked_sg_planned_release();
    rc |= test_patch_blocked_source();
    p25_sm_init_ctx(p25_sm_get_ctx(), &opts, &st);
    dsd_state_ext_free_all(&st);
    dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){0});
    return rc;
}

#if defined(__GNUC__) && !defined(__cplusplus)
#pragma GCC diagnostic pop
#endif
