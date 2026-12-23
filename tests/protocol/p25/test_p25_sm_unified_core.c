// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2025 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * Basic tests for the unified P25 state machine.
 * 4-state model: IDLE, ON_CC, TUNED, HUNTING
 */

#include <dsd-neo/core/audio.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/events.h>
#include <dsd-neo/core/file_io.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/core/talkgroup_policy.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/protocol/p25/p25_crc.h>
#include <dsd-neo/protocol/p25/p25_crypto.h>
#include <dsd-neo/protocol/p25/p25_trunk_sm.h>
#include <dsd-neo/protocol/p25/p25_xcch.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/trunk_scan_hooks.h>
#include <dsd-neo/runtime/trunk_tuning_hooks.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "../../../src/protocol/p25/p25_trunk_sm_internal.h"
#include "../../test_support/radio_policy_test.h"
#include "dsd-neo/core/enc_lockout.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_ext.h"
#include "dsd-neo/core/state_fwd.h"
#include "test_support.h"

static dsd_opts g_opts;
static dsd_state g_state;
static int g_return_requests;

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
    g_return_requests++;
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

static void
reset_test_state(void) {
    dsd_state_ext_free_all(&g_state);
    DSD_MEMSET(&g_opts, 0, sizeof(g_opts));
    DSD_MEMSET(&g_state, 0, sizeof(g_state));
    g_return_requests = 0;
    g_opts.trunk_enable = 1;
    g_opts.trunk_hangtime = 2.0f; // op25 TGID_HOLD_TIME
    g_opts.trunk_tune_group_calls = 1;
    g_opts.verbose = 0;
    g_state.p25_cc_freq = 851000000; // Fake CC freq
    // The SM defers TDMA grants until the descrambler seed (WACN/SYSID/NAC)
    // has been decoded from the control channel.
    g_state.p2_wacn = 0xBEE00;
    g_state.p2_sysid = 0x1A2;
    g_state.p2_cc = 0x293;
}

static int
canonical_call_is(uint8_t slot, dsd_call_phase phase, dsd_call_kind kind, uint64_t target, uint64_t source) {
    dsd_call_snapshot call;
    return dsd_call_state_get(&g_state, slot, &call) > 0 && call.phase == phase && call.kind == kind
           && call.ota_target_id == target && call.policy_target_id == target && call.ota_source_id == source;
}

static int
canonical_slot_is_active(uint8_t slot) {
    dsd_call_snapshot call;
    return dsd_call_state_get(&g_state, slot, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE;
}

static int
canonical_call_has_service(uint8_t slot, uint16_t service_options, uint8_t emergency, uint8_t priority) {
    dsd_call_snapshot call;
    return dsd_call_state_get(&g_state, slot, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE
           && call.service_options == service_options && call.emergency == emergency && call.priority == priority;
}

static int
canonical_call_set_service(uint8_t slot, uint16_t service_options) {
    dsd_call_snapshot call = {0};
    const int found = dsd_call_state_get(&g_state, slot, &call);
    if (found <= 0 || call.phase != DSD_CALL_PHASE_ACTIVE) {
        return 0;
    }
    const dsd_call_observation observation = {
        .protocol = call.protocol,
        .slot = slot,
        .kind = call.kind,
        .ota_target_id = call.ota_target_id,
        .policy_target_id = call.policy_target_id,
        .ota_source_id = call.ota_source_id,
        .channel = call.channel,
        .frequency_hz = call.frequency_hz,
        .service_options = service_options,
        .emergency = (uint8_t)((service_options & 0x80U) != 0U),
        .priority = (uint8_t)(service_options & 0x07U),
        .has_service_metadata = 1U,
        .observed_m = dsd_decode_now_mono_s(),
    };
    return dsd_call_state_observe(&g_state, &observation, DSD_CALL_BOUNDARY_CONTINUE) >= 0;
}

static void
make_ptt_signature(uint8_t signature[P25_SM_PTT_SIGNATURE_BYTES], uint64_t mi, int algid, int keyid, int src, int tg) {
    for (int i = 0; i < 8; i++) {
        signature[i] = (uint8_t)((mi >> (56 - i * 8)) & UINT64_C(0xFF));
    }
    signature[8] = 0x99U;
    signature[9] = (uint8_t)algid;
    signature[10] = (uint8_t)((keyid >> 8) & 0xFF);
    signature[11] = (uint8_t)(keyid & 0xFF);
    signature[12] = (uint8_t)((src >> 16) & 0xFF);
    signature[13] = (uint8_t)((src >> 8) & 0xFF);
    signature[14] = (uint8_t)(src & 0xFF);
    signature[15] = (uint8_t)((tg >> 8) & 0xFF);
    signature[16] = (uint8_t)(tg & 0xFF);
}

static p25_sm_event_t
raw_ptt_event(int slot, int tg, int src, const uint8_t signature[P25_SM_PTT_SIGNATURE_BYTES], double observed_m,
              int facch) {
    p25_sm_event_t ev = p25_sm_ev_ptt_call(slot, tg, 0, src, 1, 0);
    DSD_MEMCPY(ev.ptt_signature, signature, sizeof(ev.ptt_signature));
    ev.ptt_signature_valid = 1;
    ev.observed_m = observed_m;
    ev.facch = facch ? 1 : 0;
    return ev;
}

static void
start_tdma_fixture(p25_sm_ctx_t* ctx, int second_slot) {
    g_state.trunk_chan_map[0x1234] = 851500000;
    g_state.trunk_chan_map[0x1235] = 851500000;
    g_state.p25_chan_tdma_explicit[1] = 2;
    p25_sm_init_ctx(ctx, &g_opts, &g_state);
    p25_sm_event_t grant = p25_sm_ev_group_grant(second_slot ? 0x1235 : 0x1234, 851500000, second_slot ? 2000 : 1000,
                                                 second_slot ? 456 : 123, 0);
    p25_sm_event(ctx, &g_opts, &g_state, &grant);
}

static int
canonical_call_begin_p1(uint64_t target, uint64_t source, uint16_t service_options) {
    const dsd_call_observation observation = {
        .protocol = DSD_SYNC_P25P1_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = target,
        .policy_target_id = target,
        .ota_source_id = source,
        .service_options = service_options,
        .emergency = (uint8_t)((service_options & 0x80U) != 0U),
        .priority = (uint8_t)(service_options & 0x07U),
        .has_service_metadata = 1U,
        .observed_m = dsd_decode_now_mono_s(),
    };
    return dsd_call_state_observe(&g_state, &observation, DSD_CALL_BOUNDARY_BEGIN) > 0;
}

/*
 * Force the derived hangtime countdown to have started at @p started_m. The
 * deadline is the most recent moment any slot carried followed traffic, so one
 * slot carries the forced value and the other is cleared.
 */
static void
set_hangtime_started(p25_sm_ctx_t* ctx, double started_m) {
    ctx->slots[0].last_followed_m = started_m;
    ctx->slots[1].last_followed_m = 0.0;
}

static void
expire_traffic_hang(p25_sm_ctx_t* ctx) {
    set_hangtime_started(ctx, dsd_decode_now_mono_s() - ctx->config.hangtime_s - 0.1);
    p25_sm_tick_ctx(ctx, &g_opts, &g_state);
}

static int
seed_exact(uint32_t id, const char* mode, const char* name) {
    dsd_tg_policy_entry row;

    if (dsd_tg_policy_make_exact_entry(id, mode, name, DSD_TG_POLICY_SOURCE_IMPORTED, &row) != 0) {
        return 1;
    }
    return dsd_tg_policy_upsert_exact(&g_state, &row, DSD_TG_POLICY_UPSERT_REPLACE_FIRST);
}

static int
encrypted_call_cache_has(uint32_t target, int is_group) {
    return dsd_enc_lockout_entry_active(&g_state, target, is_group);
}

// Test: Init sets correct initial state
static int
test_init_with_cc(void) {
    reset_test_state();
    p25_sm_ctx_t ctx;

    p25_sm_init_ctx(&ctx, &g_opts, &g_state);

    if (ctx.state != P25_SM_ON_CC) {
        DSD_FPRINTF(stderr, "FAIL: Expected ON_CC, got %s\n", p25_sm_state_name(ctx.state));
        return 1;
    }
    if (!ctx.initialized) {
        DSD_FPRINTF(stderr, "FAIL: Expected initialized=1\n");
        return 1;
    }
    return 0;
}

// Test: Init without CC sets IDLE
static int
test_init_without_cc(void) {
    reset_test_state();
    g_state.p25_cc_freq = 0; // No CC known
    p25_sm_ctx_t ctx;

    p25_sm_init_ctx(&ctx, &g_opts, &g_state);

    if (ctx.state != P25_SM_IDLE) {
        DSD_FPRINTF(stderr, "FAIL: Expected IDLE, got %s\n", p25_sm_state_name(ctx.state));
        return 1;
    }
    return 0;
}

// Test: Grant transitions to TUNED
static int
test_grant_to_tuned(void) {
    reset_test_state();
    // Set up a channel->freq mapping so grant can compute frequency
    g_state.trunk_chan_map[0x1234] = 851500000;

    p25_sm_ctx_t ctx;
    p25_sm_init_ctx(&ctx, &g_opts, &g_state);

    p25_sm_event_t ev = p25_sm_ev_group_grant(0x1234, 851500000, 1000, 123, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);

    // In 4-state model, grant goes to TUNED (which includes armed/following/hangtime)
    if (ctx.state != P25_SM_TUNED) {
        DSD_FPRINTF(stderr, "FAIL: Expected TUNED after grant, got %s\n", p25_sm_state_name(ctx.state));
        return 1;
    }
    if (ctx.vc_freq_hz != 851500000) {
        DSD_FPRINTF(stderr, "FAIL: Expected vc_freq_hz=851500000, got %ld\n", ctx.vc_freq_hz);
        return 1;
    }
    if (ctx.vc_tg != 1000) {
        DSD_FPRINTF(stderr, "FAIL: Expected vc_tg=1000, got %d\n", ctx.vc_tg);
        return 1;
    }
    return 0;
}

// Test: PTT sets voice_active in TUNED state
static int
test_ptt_voice_active(void) {
    reset_test_state();
    g_state.trunk_chan_map[0x1234] = 851500000;

    p25_sm_ctx_t ctx;
    p25_sm_init_ctx(&ctx, &g_opts, &g_state);

    // Grant
    p25_sm_event_t ev = p25_sm_ev_group_grant(0x1234, 851500000, 1000, 123, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);

    // PTT
    ev = p25_sm_ev_ptt(0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);

    // Still in TUNED state (now unified)
    if (ctx.state != P25_SM_TUNED) {
        DSD_FPRINTF(stderr, "FAIL: Expected TUNED after PTT, got %s\n", p25_sm_state_name(ctx.state));
        return 1;
    }
    if (ctx.slots[0].voice_active != 1) {
        DSD_FPRINTF(stderr, "FAIL: Expected slot[0].voice_active=1\n");
        return 1;
    }
    return 0;
}

static int
test_private_ptt_preserves_grant_identity(void) {
    reset_test_state();
    g_opts.trunk_tune_private_calls = 1;
    g_state.trunk_chan_map[0x1234] = 851500000;
    g_state.p25_chan_tdma_explicit[1] = 2;

    p25_sm_ctx_t ctx;
    p25_sm_init_ctx(&ctx, &g_opts, &g_state);
    p25_sm_event_t ev = p25_sm_ev_indiv_grant(0x1234, 851500000, 0xABCDEF, 0x010203, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);

    ev = p25_sm_ev_ptt_call(0, 0, 0, 0x010203, 1, P25_SM_SVC_UNKNOWN);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (!ctx.slots[0].voice_active || ctx.slots[0].is_group || ctx.slots[0].dst != 0xABCDEF
        || ctx.slots[0].target_id != 0xABCDEF
        || !canonical_call_is(0U, DSD_CALL_PHASE_ACTIVE, DSD_CALL_KIND_PRIVATE_VOICE, 0xABCDEF, 0x010203)) {
        DSD_FPRINTF(stderr, "FAIL: Zero-address MAC_PTT did not retain the private grant identity\n");
        return 1;
    }

    ev = p25_sm_ev_end(0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_ptt_call(0, 0x4567, 0, 0x010203, 1, P25_SM_SVC_UNKNOWN);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (ctx.slots[0].voice_active || ctx.slots[0].is_group || ctx.slots[0].dst != 0xABCDEF
        || ctx.slots[0].target_id != 0xABCDEF || ctx.slots[0].svc_bits != P25_SM_SVC_UNKNOWN
        || g_state.p25_crypto_state[0] != DSD_P25_CRYPTO_ENCRYPTED_PENDING
        || !canonical_call_is(0U, DSD_CALL_PHASE_ACTIVE, DSD_CALL_KIND_PRIVATE_VOICE, 0xABCDEF, 0x010203)) {
        DSD_FPRINTF(stderr, "FAIL: Nonzero MAC_PTT group field replaced the private grant identity\n");
        return 1;
    }

    ev = p25_sm_ev_end_call_at(0, 0x4567, 0x010203, ctx.slots[0].last_start_m + 0.001);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (ctx.slots[0].voice_active || !ctx.slots[0].grant_active || ctx.slots[0].last_end_m <= 0.0
        || p25_sm_hangtime_started_m(&ctx) <= 0.0) {
        DSD_FPRINTF(stderr, "FAIL: Private END treated the MAC group field as the destination identity\n");
        return 1;
    }
    return 0;
}

static int
test_authoritative_group_replaces_private_identity(void) {
    reset_test_state();
    g_opts.trunk_tune_private_calls = 1;
    g_state.trunk_chan_map[0x1234] = 851500000;
    g_state.p25_chan_tdma_explicit[1] = 2;

    p25_sm_ctx_t ctx;
    p25_sm_init_ctx(&ctx, &g_opts, &g_state);
    p25_sm_event_t ev = p25_sm_ev_indiv_grant(0x1234, 851500000, 0xABCDEF, 0x010203, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_ptt_call(0, 0x4567, 0, 0x010203, 1, P25_SM_SVC_UNKNOWN);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (!ctx.slots[0].voice_active || ctx.slots[0].is_group || ctx.slots[0].target_id != 0xABCDEF) {
        DSD_FPRINTF(stderr, "FAIL: Private MAC_PTT fixture did not preserve its assignment\n");
        return 1;
    }

    ev = p25_sm_ev_active_call(0, 0x2345, 0, 0x040506, 1, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (!ctx.slots[0].voice_active || !ctx.slots[0].is_group || ctx.slots[0].ota_tg != 0x2345 || ctx.slots[0].dst != 0
        || ctx.slots[0].target_id != 0x2345 || ctx.slots[0].src != 0x040506
        || !canonical_call_is(0U, DSD_CALL_PHASE_ACTIVE, DSD_CALL_KIND_GROUP_VOICE, 0x2345, 0x040506)) {
        DSD_FPRINTF(stderr, "FAIL: Authoritative group ACTIVE retained the preceding private identity\n");
        return 1;
    }
    return 0;
}

static int
test_inband_zero_source_preserves_grant_identity(void) {
    for (int use_active = 0; use_active <= 1; use_active++) {
        reset_test_state();
        g_state.trunk_chan_map[0x1234] = 851500000;
        g_state.p25_chan_tdma_explicit[1] = 2;

        p25_sm_ctx_t ctx;
        p25_sm_init_ctx(&ctx, &g_opts, &g_state);
        p25_sm_event_t ev = p25_sm_ev_group_grant(0x1234, 851500000, 1000, 123, 0);
        p25_sm_event(&ctx, &g_opts, &g_state, &ev);
        ev = use_active ? p25_sm_ev_active_call(0, 1000, 0, 0, 1, 0) : p25_sm_ev_ptt_call(0, 1000, 0, 0, 1, 0);
        p25_sm_event(&ctx, &g_opts, &g_state, &ev);
        if (!ctx.slots[0].voice_active || ctx.slots[0].src != 123
            || !canonical_call_is(0U, DSD_CALL_PHASE_ACTIVE, DSD_CALL_KIND_GROUP_VOICE, 1000, 123)) {
            DSD_FPRINTF(stderr, "FAIL: Source-less in-band identity discarded the grant RID\n");
            return 1;
        }

        ev = p25_sm_ev_end_call_at(0, 1000, 456, ctx.slots[0].last_start_m + 0.001);
        p25_sm_event(&ctx, &g_opts, &g_state, &ev);
        if (!ctx.slots[0].voice_active || ctx.slots[0].last_end_m > 0.0) {
            DSD_FPRINTF(stderr, "FAIL: Delayed END bypassed the retained grant source guard\n");
            return 1;
        }
    }
    return 0;
}

// A decode instant far from any platform clock reading (1e9 s), so a window that read the platform
// clock instead of the decode clock could not land on the expected side of its boundary. A double
// resolves about 1.2e-7 s there, so a case moves the clock in whole milliseconds: a 1 ns nudge on a
// stamp vanishes (issue #747).
#define P25_TEST_DECODE_T0_NS 1000000000000000000ULL

static void
decode_clock_at_ms(uint64_t offset_ms) {
    dsd_decode_clock_test_set_ns(P25_TEST_DECODE_T0_NS + (offset_ms * 1000000ULL));
}

// Two events sent back to back stamp the system clock at one reading on a coarse clock (a
// virtualised CI runner; macOS reads it in microseconds), so the cases run on the test decode clock,
// which holds still until a case moves it on between the events whose stamps it orders (issues #619
// and #747).
static uint64_t g_decode_step_ms;

static void
decode_clock_step(void) {
    g_decode_step_ms += 1U;
    decode_clock_at_ms(g_decode_step_ms);
}

static int
run_on_test_decode_clock(int (*test)(void)) {
    g_decode_step_ms = 0U;
    dsd_decode_clock_use_test(P25_TEST_DECODE_T0_NS);
    const int rc = test();
    dsd_decode_clock_use_system();
    return rc;
}

static int
test_same_identity_ptt_starts_new_epoch_after_missed_end(void) {
    reset_test_state();
    g_state.trunk_chan_map[0x1234] = 851500000;
    g_state.p25_chan_tdma_explicit[1] = 2;

    p25_sm_ctx_t ctx;
    p25_sm_init_ctx(&ctx, &g_opts, &g_state);
    p25_sm_event_t ev = p25_sm_ev_group_grant(0x1234, 851500000, 1000, 123, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_ptt_call(0, 1000, 0, 123, 1, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (!ctx.slots[0].voice_active || g_state.p25_crypto_state[0] != DSD_P25_CRYPTO_CLEAR) {
        DSD_FPRINTF(stderr, "FAIL: Same-identity missed-END fixture did not begin clear\n");
        return 1;
    }

    const double first_start_m = ctx.slots[0].last_start_m;
    decode_clock_step();
    ev = p25_sm_ev_ptt_call(0, 1000, 0, 123, 1, P25_SM_SVC_UNKNOWN);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (ctx.slots[0].last_start_m <= first_start_m || ctx.slots[0].voice_active
        || ctx.slots[0].svc_bits != P25_SM_SVC_UNKNOWN
        || g_state.p25_crypto_state[0] != DSD_P25_CRYPTO_ENCRYPTED_PENDING || g_state.p25_p2_audio_allowed[0] != 0
        || ctx.slots[0].crypto_attempt_m <= 0.0) {
        DSD_FPRINTF(stderr, "FAIL: Same-identity follow-up PTT did not replace the unclosed epoch\n");
        return 1;
    }

    if (p25_crypto_resolve(NULL, &g_state, DSD_P25_CRYPTO_PHASE2, 0, 0x80, 0, 0, 1000) != DSD_P25_CRYPTO_CLEAR) {
        DSD_FPRINTF(stderr, "FAIL: Same-identity follow-up crypto fixture did not resolve clear\n");
        return 1;
    }
    const double followup_start_m = ctx.slots[0].last_start_m;
    ev = p25_sm_ev_active_call(0, 1000, 0, 123, 1, P25_SM_SVC_UNKNOWN);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (!ctx.slots[0].voice_active || fabs(ctx.slots[0].last_start_m - followup_start_m) > 1.0e-9
        || g_state.p25_crypto_state[0] != DSD_P25_CRYPTO_CLEAR) {
        DSD_FPRINTF(stderr, "FAIL: Repeated same-identity ACTIVE opened another epoch\n");
        return 1;
    }
    return 0;
}

static int
test_raw_ptt_retransmissions_coalesce_history(void) {
    static Event_History_I event_history[2];
    reset_test_state();
    DSD_MEMSET(event_history, 0, sizeof(event_history));
    init_event_history(&event_history[0], 0, 255);
    init_event_history(&event_history[1], 0, 255);
    g_state.event_history_s = event_history;

    p25_sm_ctx_t ctx;
    start_tdma_fixture(&ctx, 0);
    uint8_t signature[P25_SM_PTT_SIGNATURE_BYTES];
    const uint64_t mi = UINT64_C(0x0102030405060708);
    make_ptt_signature(signature, mi, 0x80, 0x2468, 123, 1000);
    const double first_m = dsd_decode_now_mono_s() - 10.0;
    p25_sm_event_t ev = raw_ptt_event(0, 1000, 123, signature, first_m, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);

    dsd_call_snapshot call;
    if (!canonical_call_is(0U, DSD_CALL_PHASE_ACTIVE, DSD_CALL_KIND_GROUP_VOICE, 1000, 123)
        || dsd_call_state_get(&g_state, 0U, &call) <= 0 || call.epoch != 1U || !ctx.slots[0].ptt_signature_valid) {
        DSD_FPRINTF(stderr, "FAIL: Raw PTT retransmission fixture did not open its first epoch\n");
        return 1;
    }
    const double first_start_m = ctx.slots[0].last_start_m;
    if (p25_crypto_resolve(&g_opts, &g_state, DSD_P25_CRYPTO_PHASE2, 0, 0x80, 0x2468, mi, 1000) != DSD_P25_CRYPTO_CLEAR
        || dsd_event_enrich_alias(&g_state, 0U, call.protocol, call.epoch, "RETX-ALIAS") <= 0) {
        DSD_FPRINTF(stderr, "FAIL: Raw PTT retransmission fixture did not seed crypto/alias metadata\n");
        return 1;
    }
    dsd_event_sync_slot(&g_opts, &g_state, 0U);

    signature[0] ^= 0x01U;  // Clear-call MI is not an epoch discriminator.
    signature[8] ^= 0x02U;  // The remaining crypto synchronization octet is also non-authoritative.
    signature[10] ^= 0x04U; // Neither is the clear-call KID.
    // Binary-exact offsets keep the inclusive one-second boundary exact instead
    // of rounding a nominal 1.2 - 0.2 interval just outside the window.
    ev = raw_ptt_event(0, 1000, 123, signature, first_m + 0.25, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    signature[7] ^= 0x08U;
    signature[11] ^= 0x10U;
    ev = raw_ptt_event(0, 1000, 123, signature, first_m + 1.25, 1);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (dsd_call_state_get(&g_state, 0U, &call) <= 0 || call.epoch != 1U
        || fabs(ctx.slots[0].last_start_m - first_start_m) > 1.0e-9
        || fabs(ctx.slots[0].ptt_last_seen_m - (first_m + 1.25)) > 1.0e-9
        || g_state.p25_crypto_state[0] != DSD_P25_CRYPTO_CLEAR || g_state.payload_algid != 0x80
        || strcmp(g_state.generic_talker_alias[0], "RETX-ALIAS") != 0
        || event_history[0].Event_History_Items[1].event_string[0] != '\0') {
        DSD_FPRINTF(stderr, "FAIL: Matching clear PTTs inside the inclusive window rotated or cleared the epoch\n");
        return 1;
    }

    ev = p25_sm_ev_end_call_at(0, 1000, 123, first_m + 1.3);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    // The marker survives the explicit END so a straddling SACCH PTT repeat
    // inside the retention tail stays recognizable as retention.
    if (!ctx.slots[0].ptt_signature_valid || dsd_call_state_get(&g_state, 0U, &call) <= 0
        || call.phase != DSD_CALL_PHASE_ENDED || call.epoch != 1U
        || event_history[0].Event_History_Items[1].target_id != 1000U
        || strcmp(event_history[0].Event_History_Items[1].alias, "RETX-ALIAS") != 0
        || event_history[0].Event_History_Items[2].event_string[0] != '\0') {
        DSD_FPRINTF(stderr, "FAIL: Retransmitted PTT epoch did not commit exactly one enriched history row\n");
        return 1;
    }

    ev = raw_ptt_event(0, 1000, 123, signature, first_m + 1.4, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (dsd_call_state_get(&g_state, 0U, &call) <= 0 || call.phase != DSD_CALL_PHASE_ACTIVE || call.epoch != 2U) {
        DSD_FPRINTF(stderr, "FAIL: Accepted END did not permit an immediate same-signature epoch\n");
        return 1;
    }
    const double boundary_start_m = ctx.slots[0].last_start_m;
    ev = raw_ptt_event(0, 1000, 123, signature, first_m + 2.400001, 1);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (dsd_call_state_get(&g_state, 0U, &call) <= 0 || call.epoch != 3U
        || ctx.slots[0].last_start_m <= boundary_start_m
        || event_history[0].Event_History_Items[1].target_id != 1000U) {
        DSD_FPRINTF(stderr, "FAIL: Post-window identical PTT did not open and record a separate epoch\n");
        return 1;
    }
    return 0;
}

static int
test_raw_ptt_signature_changes_open_epochs(void) {
    reset_test_state();
    p25_sm_ctx_t ctx;
    start_tdma_fixture(&ctx, 0);

    uint8_t signature[P25_SM_PTT_SIGNATURE_BYTES];
    make_ptt_signature(signature, UINT64_C(0x0102030405060708), 0x84, 0x1111, 123, 1000);
    const double first_m = dsd_decode_now_mono_s() - 10.0;
    p25_sm_event_t ev = raw_ptt_event(0, 1000, 123, signature, first_m, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);

    dsd_call_snapshot call;
    if (dsd_call_state_get(&g_state, 0U, &call) <= 0 || call.epoch != 1U) {
        return 1;
    }
    uint64_t expected_epoch = call.epoch;

    signature[0] ^= 0x01U; // MI
    ev = raw_ptt_event(0, 1000, 123, signature, first_m + 0.1, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    expected_epoch++;
    if (dsd_call_state_get(&g_state, 0U, &call) <= 0 || call.epoch != expected_epoch) {
        DSD_FPRINTF(stderr, "FAIL: Changed MI did not open a new PTT epoch\n");
        return 1;
    }

    signature[9] = 0x89U; // ALGID
    ev = raw_ptt_event(0, 1000, 123, signature, first_m + 0.2, 1);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    expected_epoch++;
    if (dsd_call_state_get(&g_state, 0U, &call) <= 0 || call.epoch != expected_epoch) {
        DSD_FPRINTF(stderr, "FAIL: Changed ALGID did not open a new PTT epoch\n");
        return 1;
    }

    signature[10] ^= 0x01U; // KID
    ev = raw_ptt_event(0, 1000, 123, signature, first_m + 0.3, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    expected_epoch++;
    if (dsd_call_state_get(&g_state, 0U, &call) <= 0 || call.epoch != expected_epoch) {
        DSD_FPRINTF(stderr, "FAIL: Changed KID did not open a new PTT epoch\n");
        return 1;
    }

    signature[14] = 124U; // Source identity
    ev = raw_ptt_event(0, 1000, 124, signature, first_m + 0.4, 1);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    expected_epoch++;
    if (dsd_call_state_get(&g_state, 0U, &call) <= 0 || call.epoch != expected_epoch || call.ota_source_id != 124U) {
        DSD_FPRINTF(stderr, "FAIL: Changed PTT identity did not open a new epoch\n");
        return 1;
    }
    return 0;
}

static int
test_raw_ptt_boundary_invalidation(void) {
    const p25_sm_event_type_e boundaries[] = {P25_SM_EV_END, P25_SM_EV_IDLE, P25_SM_EV_HANGTIME};
    for (size_t i = 0; i < sizeof(boundaries) / sizeof(boundaries[0]); i++) {
        reset_test_state();
        p25_sm_ctx_t ctx;
        start_tdma_fixture(&ctx, 0);
        uint8_t signature[P25_SM_PTT_SIGNATURE_BYTES];
        make_ptt_signature(signature, UINT64_C(0x1112131415161718), 0x80, 0, 123, 1000);
        const double first_m = dsd_decode_now_mono_s() - 10.0;
        p25_sm_event_t ev = raw_ptt_event(0, 1000, 123, signature, first_m, 0);
        p25_sm_event(&ctx, &g_opts, &g_state, &ev);

        if (boundaries[i] == P25_SM_EV_END) {
            ev = p25_sm_ev_end_call_at(0, 1000, 123, first_m + 0.1);
        } else if (boundaries[i] == P25_SM_EV_IDLE) {
            ev = p25_sm_ev_idle_at(0, first_m + 0.1);
        } else {
            ev = p25_sm_ev_hangtime(0);
            ev.observed_m = first_m + 0.1;
        }
        p25_sm_event(&ctx, &g_opts, &g_state, &ev);
        // An explicit END keeps the marker so a straddling SACCH PTT repeat
        // inside its retention tail stays recognizable; inactivity teardowns
        // have no straddle to recognize and drop it.
        const int marker_should_survive = boundaries[i] == P25_SM_EV_END;
        if (ctx.slots[0].ptt_signature_valid != marker_should_survive) {
            DSD_FPRINTF(stderr, "FAIL: Boundary %d marker handling changed\n", (int)boundaries[i]);
            return 1;
        }

        ev = raw_ptt_event(0, 1000, 123, signature, first_m + 0.2, 1);
        p25_sm_event(&ctx, &g_opts, &g_state, &ev);
        dsd_call_snapshot call;
        if (dsd_call_state_get(&g_state, 0U, &call) <= 0 || call.phase != DSD_CALL_PHASE_ACTIVE || call.epoch != 2U) {
            DSD_FPRINTF(stderr, "FAIL: Boundary %d suppressed an immediate same-signature PTT\n", (int)boundaries[i]);
            return 1;
        }
    }

    reset_test_state();
    p25_sm_ctx_t ctx;
    start_tdma_fixture(&ctx, 0);
    uint8_t signature[P25_SM_PTT_SIGNATURE_BYTES];
    make_ptt_signature(signature, UINT64_C(0x2122232425262728), 0x80, 0, 123, 1000);
    const double first_m = dsd_decode_now_mono_s() - 10.0;
    p25_sm_event_t ev = raw_ptt_event(0, 1000, 123, signature, first_m, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    p25_sm_release(&ctx, &g_opts, &g_state, "ptt-marker-test");
    if (ctx.slots[0].ptt_signature_valid || ctx.state != P25_SM_ON_CC) {
        DSD_FPRINTF(stderr, "FAIL: Retune/release retained a PTT marker\n");
        return 1;
    }
    start_tdma_fixture(&ctx, 0);
    ev = raw_ptt_event(0, 1000, 123, signature, first_m + 0.1, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    dsd_call_snapshot call;
    if (dsd_call_state_get(&g_state, 0U, &call) <= 0 || call.phase != DSD_CALL_PHASE_ACTIVE || call.epoch != 2U) {
        DSD_FPRINTF(stderr, "FAIL: Retune did not permit an immediate same-signature PTT\n");
        return 1;
    }

    reset_test_state();
    start_tdma_fixture(&ctx, 0);
    make_ptt_signature(signature, UINT64_C(0x4142434445464748), 0x80, 0, 123, 1000);
    ev = raw_ptt_event(0, 1000, 123, signature, first_m, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_end_call_at(0, 9999, 999, first_m + 0.1);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (!ctx.slots[0].ptt_signature_valid) {
        DSD_FPRINTF(stderr, "FAIL: Rejected stale boundary invalidated the PTT marker\n");
        return 1;
    }
    ev = raw_ptt_event(0, 1000, 123, signature, first_m + 0.2, 1);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (dsd_call_state_get(&g_state, 0U, &call) <= 0 || call.epoch != 1U) {
        DSD_FPRINTF(stderr, "FAIL: Rejected stale boundary broke retransmission coalescing\n");
        return 1;
    }

    reset_test_state();
    start_tdma_fixture(&ctx, 0);
    ctx.slots[0].svc_bits = P25_SM_SVC_UNKNOWN;
    make_ptt_signature(signature, UINT64_C(0x5152535455565758), 0x80, 0, 123, 1000);
    ev = raw_ptt_event(0, 1000, 123, signature, first_m, 0);
    ev.svc_bits = P25_SM_SVC_UNKNOWN;
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    p25_sm_event_t reassignment = p25_sm_ev_group_grant(0x1234, 851500000, 2000, 456, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &reassignment);
    if (ctx.slots[0].target_id != 2000 || ctx.slots[0].ptt_signature_valid) {
        DSD_FPRINTF(stderr, "FAIL: Accepted call reassignment did not invalidate the PTT marker\n");
        return 1;
    }
    make_ptt_signature(signature, UINT64_C(0x5152535455565758), 0x80, 0, 456, 2000);
    ev = raw_ptt_event(0, 2000, 456, signature, first_m + 0.1, 1);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (dsd_call_state_get(&g_state, 0U, &call) <= 0 || call.phase != DSD_CALL_PHASE_ACTIVE || call.epoch != 2U) {
        DSD_FPRINTF(stderr, "FAIL: Reassignment suppressed an immediate replacement-call PTT\n");
        return 1;
    }
    return 0;
}

static int
test_raw_ptt_markers_are_slot_local(void) {
    reset_test_state();
    p25_sm_ctx_t ctx;
    start_tdma_fixture(&ctx, 0);
    p25_sm_event_t grant = p25_sm_ev_group_grant(0x1235, 851500000, 2000, 456, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &grant);

    uint8_t signature[P25_SM_PTT_SIGNATURE_BYTES];
    make_ptt_signature(signature, UINT64_C(0x3132333435363738), 0x80, 0, 123, 1000);
    const double first_m = dsd_decode_now_mono_s() - 10.0;
    p25_sm_event_t ev = raw_ptt_event(0, 1000, 123, signature, first_m, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    ev = raw_ptt_event(1, 2000, 456, signature, first_m + 0.1, 1);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    const double slot0_start_m = ctx.slots[0].last_start_m;
    const double slot1_start_m = ctx.slots[1].last_start_m;

    ev = raw_ptt_event(0, 1000, 123, signature, first_m + 0.2, 1);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (!ctx.slots[0].ptt_signature_valid || !ctx.slots[1].ptt_signature_valid
        || fabs(ctx.slots[0].last_start_m - slot0_start_m) > 1.0e-9
        || fabs(ctx.slots[1].last_start_m - slot1_start_m) > 1.0e-9
        || fabs(ctx.slots[0].ptt_last_seen_m - (first_m + 0.2)) > 1.0e-9
        || fabs(ctx.slots[1].ptt_last_seen_m - (first_m + 0.1)) > 1.0e-9) {
        DSD_FPRINTF(stderr, "FAIL: Identical PTT markers leaked across TDMA slots\n");
        return 1;
    }
    return 0;
}

static int g_conventional_holds;

static void
observe_conventional_activity(const dsd_opts* opts, const dsd_state* state, int protocol, int slot, uint32_t target,
                              uint32_t source, int is_private, int encrypted, int data_call, int source_zero_checked) {
    (void)protocol;
    (void)slot;
    dsd_tg_policy_decision decision;
    const int rc =
        is_private ? dsd_tg_policy_evaluate_private_call(opts, state, source, target, encrypted, data_call, &decision)
                   : dsd_tg_policy_evaluate_group_call(opts, state, target, source, encrypted, data_call, &decision);
    if (rc == 0 && source_zero_checked && source == 0U) {
        (void)dsd_tg_policy_apply_checked_zero_source(state, &decision);
    }
    if (rc == 0 && decision.tune_allowed) {
        g_conventional_holds++;
    }
}

static void
conventional_ptt_payload(int payload[180], int facch, int encrypted) {
    uint8_t mac[23] = {0x20, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0x80, 0x12,
                       0x34, 0,    0,    123,  3,    0xE8, 0,    0,    0,    0,    0};
    mac[10] = encrypted ? 0xAA : 0x80;
    for (int i = 0; i < 180; i++) {
        payload[i] = (mac[i / 8] >> (7 - i % 8)) & 1;
    }
    /* CRC12 for the fixed MAC above: SACCH has 168 data bits, FACCH 144. */
    static const uint16_t crc[2][2] = {{0x84B, 0xD0D}, {0x1F8, 0x5A8}};
    const int data_bits = facch ? 144 : 168;
    for (int i = 0; i < 12; i++) {
        payload[data_bits + i] = (crc[facch][encrypted] >> (11 - i)) & 1;
    }
}

// The PTT retransmission window (1 s) measures from the observation time the real XCCH MAC_PTT
// handler stamps from the decode clock. A conventional FACCH MAC_PTT copy 0.9 s after the first is
// a retransmission of the running call; the next copy, 1.1 s after that one, opens a new epoch.
static int
test_conventional_ptt_window_runs_on_the_decode_clock(void) {
    reset_test_state();
    g_opts.trunk_enable = 0;
    g_state.p25_cc_freq = 0;
    g_state.synctype = g_state.lastsynctype = DSD_SYNC_P25P2_POS;
    g_state.currentslot = 1; // FACCH carries its own slot: slot 2.
    dsd_decode_clock_use_test(P25_TEST_DECODE_T0_NS);
    p25_sm_init_ctx(p25_sm_get_ctx(), &g_opts, &g_state);
    p25_crypto_reset_slot(&g_state, 1);
    int payload[180];
    conventional_ptt_payload(payload, 1, 0);

    int fail = 0;
    dsd_call_snapshot call = {0};
    process_FACCH_MAC_PDU(&g_opts, &g_state, payload);
    if (dsd_call_state_get(&g_state, 1U, &call) <= 0 || call.phase != DSD_CALL_PHASE_ACTIVE) {
        DSD_FPRINTF(stderr, "FAIL: Conventional FACCH MAC_PTT did not open a call\n");
        fail = 1;
    }
    const uint64_t first_epoch = call.epoch;

    decode_clock_at_ms(900U);
    process_FACCH_MAC_PDU(&g_opts, &g_state, payload);
    if (dsd_call_state_get(&g_state, 1U, &call) <= 0 || call.epoch != first_epoch) {
        DSD_FPRINTF(stderr, "FAIL: MAC_PTT copy 0.9 s after the first was not a retransmission\n");
        fail = 1;
    }

    decode_clock_at_ms(2000U);
    process_FACCH_MAC_PDU(&g_opts, &g_state, payload);
    if (dsd_call_state_get(&g_state, 1U, &call) <= 0 || call.phase != DSD_CALL_PHASE_ACTIVE
        || call.epoch == first_epoch) {
        DSD_FPRINTF(stderr, "FAIL: MAC_PTT copy 1.1 s after the last one did not open a new epoch\n");
        fail = 1;
    }
    dsd_decode_clock_use_system();
    return fail;
}

// FACCH MAC_END_PTT (for the current slot) naming @p tg / @p src, with a valid CRC-12.
static void
facch_end_payload(int payload[180], int tg, int src) {
    uint8_t mac[23] = {0};
    mac[0] = 0x40; // opcode 2: MAC_END_PTT
    mac[13] = (uint8_t)((src >> 16) & 0xFF);
    mac[14] = (uint8_t)((src >> 8) & 0xFF);
    mac[15] = (uint8_t)(src & 0xFF);
    mac[16] = (uint8_t)((tg >> 8) & 0xFF);
    mac[17] = (uint8_t)(tg & 0xFF);
    for (int i = 0; i < 180; i++) {
        payload[i] = (mac[i / 8] >> (7 - i % 8)) & 1;
    }
    for (int crc = 0; crc < 4096; crc++) {
        for (int i = 0; i < 12; i++) {
            payload[144 + i] = (crc >> (11 - i)) & 1;
        }
        if (crc12_xb_bridge(payload, 144) == 0) {
            return;
        }
    }
}

// Two matching FACCH MAC_END_PTT copies inside 1 s release a fully inactive TDMA carrier; a copy
// arriving later is a stale repeat. Both copies go through the real XCCH handler, which stamps
// each END from the decode clock, and the handler's own line reports the outcome.
static int
run_facch_second_end(uint64_t second_end_ms, const char* expect_line, int expect_release) {
    reset_test_state();
    g_state.trunk_chan_map[0x1234] = 851500000;
    g_state.p25_chan_tdma_explicit[1] = 2;
    g_state.synctype = g_state.lastsynctype = DSD_SYNC_P25P2_POS;
    g_state.currentslot = 0;
    dsd_decode_clock_use_test(P25_TEST_DECODE_T0_NS);
    p25_sm_ctx_t* ctx = p25_sm_get_ctx();
    p25_sm_init_ctx(ctx, &g_opts, &g_state);
    p25_sm_event_t ev = p25_sm_ev_group_grant(0x1234, 851500000, 1000, 123, 0);
    p25_sm_event(ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_ptt_call(0, 1000, 0, 123, 1, 0);
    p25_sm_event(ctx, &g_opts, &g_state, &ev);
    int payload[180];
    facch_end_payload(payload, 1000, 123);

    char out[8192];
    dsd_test_capture_stderr cap;
    if (dsd_test_capture_stderr_begin(&cap, "p25_facch_double_end") != 0) {
        dsd_decode_clock_use_system();
        return 1;
    }
    decode_clock_at_ms(10U);
    process_FACCH_MAC_PDU(&g_opts, &g_state, payload);
    const int tuned_after_first = ctx->state == P25_SM_TUNED && g_return_requests == 0;
    decode_clock_at_ms(10U + second_end_ms);
    process_FACCH_MAC_PDU(&g_opts, &g_state, payload);
    (void)dsd_test_capture_stderr_end(&cap);
    const int read_ok = dsd_test_capture_stderr_read(&cap, out, sizeof(out)) == 0;
    dsd_decode_clock_use_system();

    if (!read_ok || !tuned_after_first) {
        DSD_FPRINTF(stderr, "FAIL: First FACCH END was not applied on a tuned carrier\n");
        return 1;
    }
    const int released = ctx->state == P25_SM_ON_CC && g_return_requests == 1;
    if (strstr(out, expect_line) == NULL || released != expect_release
        || (!expect_release && (ctx->state != P25_SM_TUNED || g_return_requests != 0))) {
        DSD_FPRINTF(stderr, "FAIL: Second FACCH END %llu ms later: want \"%s\" and release=%d, got release=%d\n",
                    (unsigned long long)second_end_ms, expect_line, expect_release, released);
        return 1;
    }
    return 0;
}

static int
test_tdma_facch_double_end_window_runs_on_the_decode_clock(void) {
    int fail = 0;
    fail |= run_facch_second_end(500U, "(channel release)", 1);
    fail |= run_facch_second_end(1500U, "(stale/repeated)", 0);
    return fail;
}

// Slot 1's call is closed by MAC_IDLE, slot 0's first FACCH END ends its live transmission, and a source-less update
// names slot 1's talkgroup again, the three @p step_ms apart (0: at one clock reading). Slot 0's second END, 60 ms
// later, must keep the carrier: slot 1 awaits its call's voice. 0 when it does.
static int
run_companion_grant_after_its_stop(uint64_t step_ms) {
    reset_test_state();
    g_state.trunk_chan_map[0x1234] = 851500000;
    g_state.trunk_chan_map[0x1235] = 851500000;
    g_state.p25_chan_tdma_explicit[1] = 2;
    g_state.synctype = g_state.lastsynctype = DSD_SYNC_P25P2_POS;
    decode_clock_at_ms(0U);
    p25_sm_ctx_t* ctx = p25_sm_get_ctx();
    p25_sm_init_ctx(ctx, &g_opts, &g_state);
    p25_sm_event_t ev = p25_sm_ev_group_grant(0x1234, 851500000, 1000, 123, 0);
    p25_sm_event(ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_ptt_call(0, 1000, 0, 123, 1, 0);
    p25_sm_event(ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_group_grant(0x1235, 851500000, 2000, 456, 0);
    p25_sm_event(ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_ptt_call(1, 2000, 0, 456, 1, 0);
    p25_sm_event(ctx, &g_opts, &g_state, &ev);

    decode_clock_at_ms(100U);
    ev = p25_sm_ev_idle(1);
    p25_sm_event(ctx, &g_opts, &g_state, &ev);
    decode_clock_at_ms(100U + step_ms);
    ev = p25_sm_ev_facch_end_call_at(0, 1000, 0xFFFFFF, dsd_decode_now_mono_s());
    p25_sm_event(ctx, &g_opts, &g_state, &ev);
    const uint32_t seq_before = ctx->slots[1].grant_seq;
    decode_clock_at_ms(100U + (2U * step_ms));
    ev = p25_sm_ev_group_grant_update(0x1235, 851500000, 2000, 0, P25_SM_SVC_UNKNOWN);
    p25_sm_event(ctx, &g_opts, &g_state, &ev);
    const int awaited = ctx->slots[1].grant_active && ctx->slots[1].grant_seq != seq_before
                        && ctx->slots[1].acquire_ended == 0 && !ctx->slots[1].voice_active;
    decode_clock_at_ms(160U);
    ev = p25_sm_ev_facch_end_call_at(0, 1000, 0xFFFFFF, dsd_decode_now_mono_s());
    p25_sm_event(ctx, &g_opts, &g_state, &ev);

    if (!awaited) {
        DSD_FPRINTF(stderr, "FAIL: The update %llu ms after slot 1's stop was not accepted as a new wait for voice\n",
                    (unsigned long long)step_ms);
        return 1;
    }
    if (ctx->state != P25_SM_TUNED || g_return_requests != 0 || !ctx->slots[1].grant_active) {
        DSD_FPRINTF(
            stderr,
            "FAIL: An update %llu ms after slot 1's stop: slot 0's END pair released the carrier slot 1 awaits\n",
            (unsigned long long)step_ms);
        return 1;
    }
    return 0;
}

// A grant accepted at the clock reading of the stop before it awaits voice as one accepted later does: the readings
// cannot order the two (the receiver decodes bursts in batches), the wait's own flag does (issue #747).
static int
test_tdma_companion_grant_at_its_stop_reading_keeps_the_carrier(void) {
    int fail = 0;
    fail |= run_companion_grant_after_its_stop(0U);
    fail |= run_companion_grant_after_its_stop(1U);
    return fail;
}

// A conventional FACCH call fades (the engine's no-carrier end) and the vocoder's identity-less
// media mark re-enters the slot. Neither passes an observation time, so the call store stamps both
// and decides whether the re-entry is the faded call coming back. The MAC_END_PTT that follows
// prints the identities that decision left on the slot, which must be the decode clock's verdict:
// the faded call's 0.25 s after the fade, the unnamed re-entry's 2 s after it, however little real
// time passed in between.
static int
run_identityless_reentry_mac_end(uint64_t reentry_gap_ms, const char* expect_line) {
    reset_test_state();
    g_opts.trunk_enable = 0;
    g_state.p25_cc_freq = 0;
    g_state.synctype = g_state.lastsynctype = DSD_SYNC_P25P2_POS;
    g_state.currentslot = 1; // FACCH carries its own slot: slot 2.
    dsd_decode_clock_use_test(P25_TEST_DECODE_T0_NS);
    p25_sm_init_ctx(p25_sm_get_ctx(), &g_opts, &g_state);
    p25_crypto_reset_slot(&g_state, 1);
    int payload[180];
    conventional_ptt_payload(payload, 1, 0);
    process_FACCH_MAC_PDU(&g_opts, &g_state, payload);

    decode_clock_at_ms(1000U);
    (void)dsd_call_state_end_ex(&g_state, 1U, 0.0, DSD_CALL_END_SYNC_LOSS);
    decode_clock_at_ms(1000U + reentry_gap_ms);
    const dsd_call_observation reentry = {
        .protocol = DSD_SYNC_P25P2_POS,
        .slot = 1U,
        .kind = DSD_CALL_KIND_VOICE,
    };
    (void)dsd_call_state_observe(&g_state, &reentry, DSD_CALL_BOUNDARY_BEGIN);

    facch_end_payload(payload, 1000, 0xFFFFFF);
    char out[8192];
    dsd_test_capture_stderr cap;
    if (dsd_test_capture_stderr_begin(&cap, "p25_reentry_mac_end") != 0) {
        dsd_decode_clock_use_system();
        return 1;
    }
    decode_clock_at_ms(1000U + reentry_gap_ms + 250U);
    process_FACCH_MAC_PDU(&g_opts, &g_state, payload);
    (void)dsd_test_capture_stderr_end(&cap);
    const int read_ok = dsd_test_capture_stderr_read(&cap, out, sizeof(out)) == 0;
    dsd_decode_clock_use_system();

    if (!read_ok || strstr(out, expect_line) == NULL) {
        DSD_FPRINTF(stderr, "FAIL: MAC_END %llu ms after an identity-less re-entry: want \"%s\" in \"%s\"\n",
                    (unsigned long long)reentry_gap_ms, expect_line, read_ok ? out : "");
        return 1;
    }
    return 0;
}

static int
test_identityless_reentry_mac_end_identities_run_on_the_decode_clock(void) {
    int fail = 0;
    fail |= run_identityless_reentry_mac_end(250U, "VCH 2 - TG 1000 SRC 123 ");
    fail |= run_identityless_reentry_mac_end(2000U, "VCH 2 - TG 0 SRC 0 ");
    return fail;
}

static int
test_conventional_voice_start_encryption_policy(void) {
    int fail = 0;
    dsd_trunk_scan_hooks_set(&(dsd_trunk_scan_hooks){.p25_conventional_activity = observe_conventional_activity});
    for (int encrypted = 0; encrypted <= 1; encrypted++) {
        reset_test_state();
        g_opts.trunk_enable = 0;
        g_state.synctype = g_state.lastsynctype = DSD_SYNC_P25P1_POS;
        p25_sm_init_ctx(p25_sm_get_ctx(), &g_opts, &g_state);
        p25_crypto_reset_slot(&g_state, 0);
        g_conventional_holds = 0;
        if (!p25_sm_emit_active_call(&g_opts, &g_state, 0, 1000, 0, 123, 1, encrypted ? 0x40 : 0)
            || g_conventional_holds != (encrypted ? 0 : 1)) {
            DSD_FPRINTF(stderr, "FAIL: Late-join Phase 1 service encryption bypassed conventional hold policy\n");
            fail = 1;
        }
    }

    static const struct {
        int encrypted;
        int has_key;
        int follow;
        int holds;
    } cases[] = {{0, 0, 0, 1}, {1, 0, 0, 0}, {1, 1, 0, 1}, {1, 0, 1, 1}};

    for (int facch = 0; facch <= 1; facch++) {
        for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
            reset_test_state();
            g_opts.trunk_enable = 0;
            g_opts.trunk_tune_enc_calls = cases[i].follow;
            g_state.synctype = g_state.lastsynctype = DSD_SYNC_P25P2_POS;
            g_state.currentslot = facch ? 1 : 0; /* Both transports describe slot 2. */
            p25_sm_init_ctx(p25_sm_get_ctx(), &g_opts, &g_state);
            p25_crypto_reset_slot(&g_state, 1);
            g_state.RR = cases[i].has_key ? UINT64_C(0x123456789A) : 0U;
            int payload[180];
            conventional_ptt_payload(payload, facch, cases[i].encrypted);
            g_conventional_holds = 0;
            if (facch) {
                process_FACCH_MAC_PDU(&g_opts, &g_state, payload);
            } else {
                process_SACCH_MAC_PDU(&g_opts, &g_state, payload);
            }
            if (g_state.p25_crypto_state[1] == DSD_P25_CRYPTO_UNKNOWN || g_conventional_holds != cases[i].holds) {
                DSD_FPRINTF(stderr, "FAIL: %s PTT case %zu refreshed %d holds, expected %d\n",
                            facch ? "FACCH" : "SACCH", i, g_conventional_holds, cases[i].holds);
                fail = 1;
            }
        }
        /* An unidentified PTT after a missed END must not refresh the retained call. */
        int payload[180];
        conventional_ptt_payload(payload, facch, 0);
        for (int i = 128; i < 144; i++) {
            payload[i] = 0;
        }
        const uint16_t crc = facch ? 0x30E : 0x8F5;
        const int data_bits = facch ? 144 : 168;
        for (int i = 0; i < 12; i++) {
            payload[data_bits + i] = (crc >> (11 - i)) & 1;
        }
        g_conventional_holds = 0;
        if (facch) {
            process_FACCH_MAC_PDU(&g_opts, &g_state, payload);
        } else {
            process_SACCH_MAC_PDU(&g_opts, &g_state, payload);
        }
        if (g_state.p25_crypto_state[1] != DSD_P25_CRYPTO_CLEAR || g_conventional_holds != 0) {
            DSD_FPRINTF(stderr, "FAIL: Unidentified PTT refreshed a retained conventional call\n");
            fail = 1;
        }
    }
    dsd_trunk_scan_hooks_set(NULL);
    return fail;
}

static int
test_conventional_raw_ptt_retransmissions_coalesce(void) {
    reset_test_state();
    g_opts.trunk_enable = 0;
    g_state.p25_cc_freq = 0;
    g_state.synctype = DSD_SYNC_P25P2_POS;
    g_state.lastsynctype = DSD_SYNC_P25P2_POS;
    p25_sm_ctx_t* ctx = p25_sm_get_ctx();
    p25_sm_init_ctx(ctx, &g_opts, &g_state);

    uint8_t signature[P25_SM_PTT_SIGNATURE_BYTES];
    make_ptt_signature(signature, UINT64_C(0x6162636465666768), 0x80, 0, 123, 1000);
    const double first_m = dsd_decode_now_mono_s() - 10.0;
    if (!p25_sm_emit_ptt_call_metadata(&g_opts, &g_state, 0, 1000, 0, 123, 1, P25_SM_SVC_UNKNOWN, signature, first_m,
                                       0)) {
        return 1;
    }
    dsd_call_snapshot call;
    if (dsd_call_state_get(&g_state, 0U, &call) <= 0 || call.phase != DSD_CALL_PHASE_ACTIVE || call.epoch != 1U
        || !ctx->slots[0].ptt_signature_valid) {
        DSD_FPRINTF(stderr, "FAIL: Conventional raw PTT did not start its first Phase 2 epoch\n");
        return 1;
    }

    if (!p25_sm_emit_ptt_call_metadata(&g_opts, &g_state, 0, 1000, 0, 123, 1, P25_SM_SVC_UNKNOWN, signature,
                                       first_m + 0.5, 1)
        || dsd_call_state_get(&g_state, 0U, &call) <= 0 || call.epoch != 1U
        || fabs(ctx->slots[0].ptt_last_seen_m - (first_m + 0.5)) > 1.0e-9) {
        DSD_FPRINTF(stderr, "FAIL: Conventional identical raw PTT rotated the active Phase 2 epoch\n");
        return 1;
    }

    if (!p25_sm_emit_end_call_at(&g_opts, &g_state, 0, 1000, 123, first_m + 0.6) || ctx->slots[0].ptt_signature_valid
        || !p25_sm_emit_ptt_call_metadata(&g_opts, &g_state, 0, 1000, 0, 123, 1, P25_SM_SVC_UNKNOWN, signature,
                                          first_m + 0.7, 0)
        || dsd_call_state_get(&g_state, 0U, &call) <= 0 || call.phase != DSD_CALL_PHASE_ACTIVE || call.epoch != 2U) {
        DSD_FPRINTF(stderr, "FAIL: Conventional Phase 2 END did not delimit the raw PTT epochs\n");
        return 1;
    }
    return 0;
}

static int
test_trunked_late_voice_is_rejected_after_encryption_lockout(void) {
    static Event_History_I event_history[2];
    reset_test_state();
    DSD_MEMSET(event_history, 0, sizeof(event_history));
    init_event_history(&event_history[0], 0, 255);
    init_event_history(&event_history[1], 0, 255);
    g_state.event_history_s = event_history;
    g_opts.trunk_tune_enc_calls = 0;
    g_state.trunk_chan_map[0x1234] = 851500000;
    g_state.p25_chan_tdma_explicit[1] = 2;

    p25_sm_ctx_t* ctx = p25_sm_get_ctx();
    p25_sm_init_ctx(ctx, &g_opts, &g_state);
    p25_sm_event_t ev = p25_sm_ev_group_grant(0x1234, 851500000, 20601, 618620, 0);
    p25_sm_event(ctx, &g_opts, &g_state, &ev);

    uint8_t signature[P25_SM_PTT_SIGNATURE_BYTES];
    const uint64_t mi = UINT64_C(0xE83FF2906EA8F0D1);
    const double first_m = dsd_decode_now_mono_s();
    make_ptt_signature(signature, mi, 0x84, 0x026C, 618620, 20601);
    if (!p25_sm_emit_ptt_call_metadata(&g_opts, &g_state, 0, 20601, 0, 618620, 1, P25_SM_SVC_UNKNOWN, signature,
                                       first_m, 0)
        || p25_crypto_resolve(&g_opts, &g_state, DSD_P25_CRYPTO_PHASE2, 0, 0x84, 0x026C, mi, 20601)
               != DSD_P25_CRYPTO_BLOCKED) {
        DSD_FPRINTF(stderr, "FAIL: Late encrypted PTT fixture did not reach lockout\n");
        return 1;
    }

    dsd_call_snapshot locked_call = {0};
    if (ctx->state != P25_SM_ON_CC || g_opts.trunk_is_tuned != 0 || g_return_requests != 1
        || dsd_call_state_get(&g_state, 0U, &locked_call) <= 0 || locked_call.phase != DSD_CALL_PHASE_ENDED
        || locked_call.ota_target_id != 20601U || locked_call.ota_source_id != 618620U || ctx->slots[0].grant_active
        || ctx->slots[0].voice_active || ctx->slots[0].ptt_signature_valid || g_state.payload_algid != 0
        || g_state.payload_keyid != 0 || g_state.payload_miP != 0U
        || g_state.p25_crypto_state[0] != DSD_P25_CRYPTO_UNKNOWN || g_state.p25_p2_audio_allowed[0] != 0) {
        DSD_FPRINTF(stderr, "FAIL: Encryption lockout did not leave an ended call on the control channel\n");
        return 1;
    }

    const uint64_t history_revision = event_history[0].revision;
    if (p25_sm_emit_ptt_call_metadata(&g_opts, &g_state, 0, 20601, 0, 618620, 1, P25_SM_SVC_UNKNOWN, signature,
                                      first_m + 0.1, 1)
            != 0
        || p25_sm_emit_active_call(&g_opts, &g_state, 0, 20601, 0, 618620, 1, 0x40) != 0) {
        DSD_FPRINTF(stderr, "FAIL: Late trunked voice was accepted without a traffic assignment\n");
        return 1;
    }

    dsd_call_snapshot after_late_voice = {0};
    if (dsd_call_state_get(&g_state, 0U, &after_late_voice) <= 0 || after_late_voice.revision != locked_call.revision
        || after_late_voice.epoch != locked_call.epoch || after_late_voice.phase != DSD_CALL_PHASE_ENDED
        || after_late_voice.crypto != locked_call.crypto || after_late_voice.algid != locked_call.algid
        || after_late_voice.kid != locked_call.kid || after_late_voice.mi != locked_call.mi
        || event_history[0].revision != history_revision || ctx->state != P25_SM_ON_CC || g_opts.trunk_is_tuned != 0
        || g_return_requests != 1 || ctx->slots[0].grant_active || ctx->slots[0].voice_active
        || ctx->slots[0].ptt_signature_valid || g_state.payload_algid != 0 || g_state.payload_keyid != 0
        || g_state.payload_miP != 0U || g_state.p25_crypto_state[0] != DSD_P25_CRYPTO_UNKNOWN
        || g_state.p25_p2_audio_allowed[0] != 0) {
        DSD_FPRINTF(stderr, "FAIL: Late trunked voice reopened or mutated the locked-out call\n");
        return 1;
    }
    return 0;
}

static int
test_source_less_identity_change_does_not_inherit_rid(void) {
    const struct {
        int tg;
        int dst;
        int is_group;
    } cases[] = {
        {2000, 0, 1},
        {0, 0x0ABCDE, 0},
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        reset_test_state();
        g_opts.trunk_tune_private_calls = 1;
        g_state.trunk_chan_map[0x1234] = 851500000;
        g_state.p25_chan_tdma_explicit[1] = 2;

        p25_sm_ctx_t ctx;
        p25_sm_init_ctx(&ctx, &g_opts, &g_state);
        p25_sm_event_t ev = p25_sm_ev_group_grant(0x1234, 851500000, 1000, 123, 0);
        p25_sm_event(&ctx, &g_opts, &g_state, &ev);
        ev = p25_sm_ev_active_call(0, 1000, 0, 123, 1, 0);
        p25_sm_event(&ctx, &g_opts, &g_state, &ev);

        ev = p25_sm_ev_active_call(0, cases[i].tg, cases[i].dst, 0, cases[i].is_group, 0);
        p25_sm_event(&ctx, &g_opts, &g_state, &ev);
        const int target = cases[i].is_group ? cases[i].tg : cases[i].dst;
        const dsd_call_kind kind = cases[i].is_group ? DSD_CALL_KIND_GROUP_VOICE : DSD_CALL_KIND_PRIVATE_VOICE;
        if (!ctx.slots[0].voice_active || ctx.slots[0].target_id != target || ctx.slots[0].is_group != cases[i].is_group
            || ctx.slots[0].src != 0 || !canonical_call_is(0U, DSD_CALL_PHASE_ACTIVE, kind, (uint64_t)target, 0U)) {
            DSD_FPRINTF(stderr, "FAIL: Source-less changed identity case %zu inherited the preceding RID\n", i);
            return 1;
        }

        ev = p25_sm_ev_end_call_at(0, cases[i].tg, 456, ctx.slots[0].last_start_m + 0.001);
        p25_sm_event(&ctx, &g_opts, &g_state, &ev);
        if (ctx.slots[0].voice_active || ctx.slots[0].last_end_m <= 0.0 || ctx.slots[0].last_end_src != 456) {
            DSD_FPRINTF(stderr, "FAIL: END for source-less changed identity case %zu was rejected as stale\n", i);
            return 1;
        }
    }
    return 0;
}

static int
test_p2_resolved_crypto_survives_pending_active(void) {
    const struct {
        int svc_bits;
        int algid;
        int keyid;
        uint64_t mi;
        dsd_p25_crypto_state expected;
    } cases[] = {
        {P25_SM_SVC_UNKNOWN, 0x80, 0x1234, UINT64_C(0x0102030405060708), DSD_P25_CRYPTO_CLEAR},
        {0x40, 0x81, 0x5678, UINT64_C(0x1112131415161718), DSD_P25_CRYPTO_DECRYPTABLE},
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        reset_test_state();
        g_opts.trunk_tune_enc_calls = 0;
        g_state.trunk_chan_map[0x1234] = 851500000;
        g_state.p25_chan_tdma_explicit[1] = 2;
        g_state.R = UINT64_C(0x0123456789ABCDEF);

        p25_sm_ctx_t ctx;
        p25_sm_init_ctx(&ctx, &g_opts, &g_state);
        p25_sm_event_t ev = p25_sm_ev_group_grant(0x1234, 851500000, 1000, 123, cases[i].svc_bits);
        p25_sm_event(&ctx, &g_opts, &g_state, &ev);
        ev = p25_sm_ev_ptt_call(0, 1000, 0, 123, 1, cases[i].svc_bits);
        p25_sm_event(&ctx, &g_opts, &g_state, &ev);
        if (!ctx.vc_is_tdma || ctx.slots[0].voice_active || ctx.slots[0].last_start_m <= 0.0
            || g_state.p25_crypto_state[0] != DSD_P25_CRYPTO_ENCRYPTED_PENDING) {
            DSD_FPRINTF(stderr, "FAIL: Phase 2 pending classification did not retain its started epoch\n");
            return 1;
        }

        if (p25_crypto_resolve(NULL, &g_state, DSD_P25_CRYPTO_PHASE2, 0, cases[i].algid, cases[i].keyid, cases[i].mi,
                               1000)
            != cases[i].expected) {
            DSD_FPRINTF(stderr, "FAIL: Synthetic Phase 2 metadata did not resolve authoritatively\n");
            return 1;
        }

        ev = p25_sm_ev_active(0);
        p25_sm_event(&ctx, &g_opts, &g_state, &ev);
        if (!ctx.slots[0].voice_active || g_state.p25_crypto_state[0] != cases[i].expected
            || g_state.payload_algid != cases[i].algid || g_state.payload_keyid != cases[i].keyid
            || g_state.payload_miP != cases[i].mi) {
            DSD_FPRINTF(stderr, "FAIL: Phase 2 ACTIVE restarted resolved same-epoch crypto classification\n");
            return 1;
        }
    }
    return 0;
}

static int
test_pending_crypto_uses_classification_deadline(void) {
    reset_test_state();
    g_opts.trunk_tune_enc_calls = 0;
    g_state.trunk_chan_map[0x1234] = 851500000;
    g_state.p25_chan_tdma_explicit[1] = 2;

    p25_sm_ctx_t ctx;
    p25_sm_init_ctx(&ctx, &g_opts, &g_state);
    ctx.config.hangtime_s = 0.0;
    ctx.config.grant_timeout_s = 1.0;

    p25_sm_event_t ev = p25_sm_ev_group_grant(0x1234, 851500000, 1000, 123, P25_SM_SVC_UNKNOWN);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_ptt_call(0, 1000, 0, 123, 1, P25_SM_SVC_UNKNOWN);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (g_state.p25_crypto_state[0] != DSD_P25_CRYPTO_ENCRYPTED_PENDING || ctx.slots[0].voice_active
        || ctx.slots[0].crypto_attempt_m <= 0.0 || p25_sm_hangtime_started_m(&ctx) > 0.0) {
        DSD_FPRINTF(stderr, "FAIL: Pending crypto did not retain its classification-only deadline\n");
        return 1;
    }

    const double classification_started_m = ctx.slots[0].crypto_attempt_m;
    const double tune_started_m = ctx.t_tune_m;
    ev = p25_sm_ev_group_grant(0x1234, 851500000, 1000, 123, P25_SM_SVC_UNKNOWN);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (fabs(ctx.slots[0].crypto_attempt_m - classification_started_m) > 1.0e-9
        || fabs(ctx.t_tune_m - tune_started_m) > 1.0e-9 || ctx.slots[0].last_start_m <= ctx.slots[0].last_stop_m) {
        DSD_FPRINTF(stderr, "FAIL: Repeated assignment restarted the pending classification epoch\n");
        return 1;
    }

    p25_sm_tick_ctx(&ctx, &g_opts, &g_state);
    if (ctx.state != P25_SM_TUNED || g_return_requests != 0 || !ctx.slots[0].grant_active) {
        DSD_FPRINTF(stderr, "FAIL: Zero hangtime released pending crypto before classification timeout\n");
        return 1;
    }

    ctx.slots[0].crypto_attempt_m = dsd_decode_now_mono_s() - ctx.config.grant_timeout_s - 0.1;
    p25_sm_tick_ctx(&ctx, &g_opts, &g_state);
    if (ctx.state != P25_SM_ON_CC || g_return_requests != 1) {
        DSD_FPRINTF(stderr, "FAIL: Pending crypto did not release on its classification timeout\n");
        return 1;
    }
    return 0;
}

static int
test_p1_hdu_crypto_survives_identity_refinement(void) {
    const struct {
        int svc_bits;
        int algid;
        int keyid;
        uint64_t mi;
        dsd_p25_crypto_state expected;
    } cases[] = {
        {0x00, 0x80, 0x1234, UINT64_C(0x0102030405060708), DSD_P25_CRYPTO_CLEAR},
        {0x40, 0x81, 0x5678, UINT64_C(0x1112131415161718), DSD_P25_CRYPTO_DECRYPTABLE},
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        reset_test_state();
        g_state.trunk_chan_map[0x1234] = 851500000;
        g_state.R = UINT64_C(0x0123456789ABCDEF);

        p25_sm_ctx_t ctx;
        p25_sm_init_ctx(&ctx, &g_opts, &g_state);
        p25_sm_event_t ev = p25_sm_ev_group_grant(0x1234, 851500000, 1000, 0, P25_SM_SVC_UNKNOWN);
        p25_sm_event(&ctx, &g_opts, &g_state, &ev);
        if (ctx.vc_is_tdma || g_state.p25_crypto_state[0] != DSD_P25_CRYPTO_ENCRYPTED_PENDING) {
            DSD_FPRINTF(stderr, "FAIL: Phase 1 HDU preservation setup did not start pending\n");
            return 1;
        }

        if (p25_crypto_resolve(NULL, &g_state, DSD_P25_CRYPTO_PHASE1, 0, cases[i].algid, cases[i].keyid, cases[i].mi,
                               1000)
            != cases[i].expected) {
            DSD_FPRINTF(stderr, "FAIL: Synthetic HDU metadata did not resolve authoritatively\n");
            return 1;
        }

        ev = p25_sm_ev_active(0);
        p25_sm_event(&ctx, &g_opts, &g_state, &ev);
        if (!ctx.slots[0].voice_active || g_state.p25_crypto_state[0] != cases[i].expected
            || g_state.payload_algid != cases[i].algid || g_state.payload_keyid != cases[i].keyid
            || g_state.payload_miP != cases[i].mi || ctx.slots[0].crypto_attempt_m > 0.0) {
            DSD_FPRINTF(stderr, "FAIL: First Phase 1 ACTIVE discarded authoritative HDU crypto metadata\n");
            return 1;
        }

        ev = p25_sm_ev_active_call(0, 1000, 0, 123, 1, cases[i].svc_bits);
        p25_sm_event(&ctx, &g_opts, &g_state, &ev);
        if (!ctx.slots[0].voice_active || ctx.slots[0].src != 123 || ctx.slots[0].svc_bits != cases[i].svc_bits
            || g_state.p25_crypto_state[0] != cases[i].expected || g_state.payload_algid != cases[i].algid
            || g_state.payload_keyid != cases[i].keyid || g_state.payload_miP != cases[i].mi
            || ctx.slots[0].crypto_attempt_m > 0.0) {
            DSD_FPRINTF(stderr, "FAIL: Phase 1 identity LCW discarded authoritative HDU crypto metadata\n");
            return 1;
        }
    }
    return 0;
}

static int
test_p1_fresh_hdu_survives_missed_terminator(void) {
    reset_test_state();
    g_state.trunk_chan_map[0x1234] = 851500000;
    g_state.R = UINT64_C(0x0123456789ABCDEF);

    p25_sm_ctx_t ctx;
    p25_sm_init_ctx(&ctx, &g_opts, &g_state);
    p25_sm_event_t ev = p25_sm_ev_group_grant(0x1234, 851500000, 1000, 123, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_active_call(0, 1000, 0, 123, 1, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);

    const int algid = 0x81;
    const int keyid = 0x5678;
    const uint64_t mi = UINT64_C(0x1112131415161718);
    if (!canonical_call_set_service(0U, 0x80)) {
        DSD_FPRINTF(stderr, "FAIL: Could not seed stale emergency metadata on the canonical call\n");
        return 1;
    }
    g_state.p25_p1_identity_pending = 1;
    g_state.p25_p1_hdu_crypto_fresh = 1;
    if (p25_crypto_resolve(NULL, &g_state, DSD_P25_CRYPTO_PHASE1, 0, algid, keyid, mi, 2000)
        != DSD_P25_CRYPTO_DECRYPTABLE) {
        DSD_FPRINTF(stderr, "FAIL: Missed-terminator HDU fixture did not resolve decryptable\n");
        return 1;
    }

    ev = p25_sm_ev_active_call(0, 2000, 0, 456, 1, 0x40);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    dsd_call_snapshot call;
    if (ctx.state != P25_SM_TUNED || !ctx.slots[0].voice_active || ctx.slots[0].ota_tg != 2000
        || ctx.slots[0].src != 456 || g_state.p25_crypto_state[0] != DSD_P25_CRYPTO_DECRYPTABLE
        || g_state.payload_algid != algid || g_state.payload_keyid != keyid || g_state.payload_miP != mi
        || !p25_crypto_audio_permitted(&g_opts, &g_state, 0) || g_state.p25_p1_hdu_crypto_fresh
        || dsd_call_state_get(&g_state, 0U, &call) <= 0 || call.phase != DSD_CALL_PHASE_ACTIVE || call.emergency) {
        DSD_FPRINTF(stderr, "FAIL: Identity change after missed terminator discarded fresh HDU crypto\n");
        return 1;
    }

    ev = p25_sm_ev_active_call(0, 3000, 0, 789, 1, P25_SM_SVC_UNKNOWN);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (ctx.slots[0].ota_tg != 3000 || ctx.slots[0].src != 789 || ctx.slots[0].voice_active
        || g_state.p25_crypto_state[0] != DSD_P25_CRYPTO_ENCRYPTED_PENDING || g_state.payload_algid != 0
        || ctx.slots[0].crypto_attempt_m <= 0.0) {
        DSD_FPRINTF(stderr, "FAIL: Consumed HDU freshness leaked crypto into a later epoch\n");
        return 1;
    }
    return 0;
}

static int
test_p1_retained_hdu_waits_for_identity(void) {
    reset_test_state();
    g_opts.trunk_use_allow_list = 1;
    g_state.trunk_chan_map[0x1234] = 851500000;
    g_state.R = UINT64_C(0x0123456789ABCDEF);
    if (seed_exact(1000, "A", "ALLOWED") != 0 || seed_exact(1001, "A", "FOLLOWUP") != 0) {
        DSD_FPRINTF(stderr, "FAIL: Could not seed retained Phase 1 policy case\n");
        return 1;
    }

    p25_sm_ctx_t ctx;
    p25_sm_init_ctx(&ctx, &g_opts, &g_state);
    p25_sm_event_t ev = p25_sm_ev_group_grant(0x1234, 851500000, 1000, 123, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_active_call(0, 1000, 0, 123, 1, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_end(0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);

    const int algid = 0x81;
    const int keyid = 0x5678;
    const uint64_t mi = UINT64_C(0x1112131415161718);
    if (!g_state.p25_p1_identity_pending
        || p25_crypto_resolve(NULL, &g_state, DSD_P25_CRYPTO_PHASE1, 0, algid, keyid, mi, 1000)
               != DSD_P25_CRYPTO_DECRYPTABLE) {
        DSD_FPRINTF(stderr, "FAIL: Retained Phase 1 HDU did not resolve decryptable\n");
        return 1;
    }

    ev = p25_sm_ev_active(0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (ctx.slots[0].voice_active || !g_state.p25_p1_identity_pending
        || g_state.p25_crypto_state[0] != DSD_P25_CRYPTO_DECRYPTABLE || g_state.payload_algid != algid
        || g_state.payload_keyid != keyid || g_state.payload_miP != mi || g_state.p25_p2_audio_allowed[0] != 0
        || ctx.slots[0].crypto_attempt_m > 0.0 || p25_crypto_audio_permitted(&g_opts, &g_state, 0)) {
        DSD_FPRINTF(stderr, "FAIL: Retained Phase 1 follow-up discarded HDU crypto or opened before identity\n");
        return 1;
    }

    ev = p25_sm_ev_active_call(0, 1001, 0, 456, 1, 0x40);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (ctx.state != P25_SM_TUNED || g_return_requests != 0 || !ctx.slots[0].voice_active
        || g_state.p25_p1_identity_pending || ctx.slots[0].ota_tg != 1001 || ctx.slots[0].src != 456
        || g_state.p25_crypto_state[0] != DSD_P25_CRYPTO_DECRYPTABLE || g_state.payload_algid != algid
        || g_state.payload_keyid != keyid || g_state.payload_miP != mi || !g_state.p25_p2_audio_allowed[0]
        || !p25_crypto_audio_permitted(&g_opts, &g_state, 0)) {
        DSD_FPRINTF(stderr, "FAIL: Accepted Phase 1 identity did not apply the retained HDU tuple\n");
        return 1;
    }
    return 0;
}

static int
test_p1_retained_hdu_defers_lockout_attribution(void) {
    reset_test_state();
    g_opts.trunk_tune_enc_calls = 0;
    g_state.trunk_chan_map[0x1234] = 851500000;

    p25_sm_ctx_t ctx;
    p25_sm_init_ctx(&ctx, &g_opts, &g_state);
    p25_sm_event_t ev = p25_sm_ev_group_grant(0x1234, 851500000, 1000, 123, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_active_call(0, 1000, 0, 123, 1, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_end(0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);

    const int algid = 0x84;
    const int keyid = 0x1234;
    const uint64_t mi = UINT64_C(0x2122232425262728);
    if (!g_state.p25_p1_identity_pending
        || p25_crypto_resolve(NULL, &g_state, DSD_P25_CRYPTO_PHASE1, 0, algid, keyid, mi, 1000)
               != DSD_P25_CRYPTO_BLOCKED) {
        DSD_FPRINTF(stderr, "FAIL: Retained Phase 1 blocked HDU setup failed\n");
        return 1;
    }

    ev = p25_sm_ev_enc(0, algid, keyid, 1000);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (ctx.state != P25_SM_TUNED || !ctx.slots[0].grant_active || g_return_requests != 0
        || encrypted_call_cache_has(1000U, 1) || g_state.payload_algid != algid || g_state.payload_keyid != keyid
        || g_state.payload_miP != mi) {
        DSD_FPRINTF(stderr, "FAIL: Anonymous Phase 1 HDU lockout was attributed to the preceding target\n");
        return 1;
    }

    ev = p25_sm_ev_active_call(0, 2000, 0, 456, 1, 0x40);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (ctx.state != P25_SM_ON_CC || g_return_requests != 1 || g_state.p25_p1_identity_pending
        || encrypted_call_cache_has(1000U, 1) || !encrypted_call_cache_has(2000U, 1)) {
        DSD_FPRINTF(stderr, "FAIL: Deferred Phase 1 HDU lockout was not attributed to the accepted identity\n");
        return 1;
    }
    return 0;
}

static int
setup_p1_retained_clear_conflict(p25_sm_ctx_t* ctx, int follow_encrypted) {
    reset_test_state();
    g_opts.trunk_tune_enc_calls = follow_encrypted;
    g_state.trunk_chan_map[0x1234] = 851500000;

    // The cases using this fixture run on the test decode clock, which moves on between frames: the TDU's end and
    // the next transmission's start are ordered by their stamps (issue #747).
    p25_sm_init_ctx(ctx, &g_opts, &g_state);
    p25_sm_event_t ev = p25_sm_ev_group_grant(0x1234, 851500000, 3069, 0, P25_SM_SVC_UNKNOWN);
    p25_sm_event(ctx, &g_opts, &g_state, &ev);
    decode_clock_step();
    ev = p25_sm_ev_active_call(0, 3069, 0, 4009646, 1, 0x04);
    p25_sm_event(ctx, &g_opts, &g_state, &ev);
    decode_clock_step();
    ev = p25_sm_ev_tdu();
    p25_sm_event(ctx, &g_opts, &g_state, &ev);
    decode_clock_step();

    if (!g_state.p25_p1_identity_pending
        || p25_crypto_resolve(NULL, &g_state, DSD_P25_CRYPTO_PHASE1, 0, 0xA0, 0x0064, UINT64_C(0x0102030405060708),
                              3069)
               != DSD_P25_CRYPTO_BLOCKED) {
        DSD_FPRINTF(stderr, "FAIL: Clear-conflict fixture did not retain blocked HDU metadata\n");
        return 1;
    }

    ev = p25_sm_ev_enc(0, 0xA0, 0x0064, 3069);
    p25_sm_event(ctx, &g_opts, &g_state, &ev);
    if (ctx->state != P25_SM_TUNED || g_return_requests != 0 || encrypted_call_cache_has(3069U, 1)) {
        DSD_FPRINTF(stderr, "FAIL: Anonymous conflicting HDU was not deferred\n");
        return 1;
    }

    decode_clock_step();
    ev = p25_sm_ev_active_call(0, 3069, 0, 4009646, 1, 0x04);
    p25_sm_event(ctx, &g_opts, &g_state, &ev);
    if (ctx->state != P25_SM_TUNED || !ctx->slots[0].grant_active || g_return_requests != 0
        || encrypted_call_cache_has(3069U, 1) || !g_state.p25_p1_crypto_conflict.active
        || g_state.p25_crypto_state[0] != DSD_P25_CRYPTO_ENCRYPTED_PENDING || ctx->slots[0].crypto_attempt_m <= 0.0
        || p25_crypto_audio_permitted(&g_opts, &g_state, 0)) {
        DSD_FPRINTF(stderr, "FAIL: Clear LCW did not quarantine conflicting retained HDU metadata\n");
        return 1;
    }
    return 0;
}

static int
test_p1_clear_identity_quarantines_conflicting_hdu(void) {
    p25_sm_ctx_t ctx;
    if (setup_p1_retained_clear_conflict(&ctx, 0) != 0) {
        return 1;
    }

    decode_clock_step();
    p25_sm_event_t ev = p25_sm_ev_active_call(0, 3069, 0, 4009646, 1, 0x04);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (!g_state.p25_p1_crypto_conflict.active || g_state.p25_crypto_state[0] != DSD_P25_CRYPTO_ENCRYPTED_PENDING
        || g_return_requests != 0 || encrypted_call_cache_has(3069U, 1)) {
        DSD_FPRINTF(stderr, "FAIL: Repeated clear LCW incorrectly corroborated crypto metadata\n");
        return 1;
    }

    if (p25_crypto_resolve(NULL, &g_state, DSD_P25_CRYPTO_PHASE1, 0, 0x80, 0, UINT64_C(0x1112131415161718), 3069)
        != DSD_P25_CRYPTO_CLEAR) {
        DSD_FPRINTF(stderr, "FAIL: Definitive clear metadata did not resolve quarantined conflict\n");
        return 1;
    }
    decode_clock_step();
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (ctx.state != P25_SM_TUNED || !ctx.slots[0].voice_active || g_state.p25_p1_crypto_conflict.active
        || g_state.p25_crypto_state[0] != DSD_P25_CRYPTO_CLEAR || g_return_requests != 0
        || encrypted_call_cache_has(3069U, 1) || !p25_crypto_audio_permitted(&g_opts, &g_state, 0)) {
        DSD_FPRINTF(stderr, "FAIL: Clear metadata did not restore quarantined Phase 1 call\n");
        return 1;
    }

    if (setup_p1_retained_clear_conflict(&ctx, 0) != 0) {
        return 1;
    }
    if (p25_crypto_resolve(NULL, &g_state, DSD_P25_CRYPTO_PHASE1, 0, 0xA0, 0x0064, UINT64_C(0x2122232425262728), 3069)
        != DSD_P25_CRYPTO_BLOCKED) {
        DSD_FPRINTF(stderr, "FAIL: Matching second tuple did not confirm encryption\n");
        return 1;
    }
    decode_clock_step();
    ev = p25_sm_ev_enc(0, 0xA0, 0x0064, 3069);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (ctx.state != P25_SM_ON_CC || g_return_requests != 1 || g_state.p25_p1_crypto_conflict.active
        || !encrypted_call_cache_has(3069U, 1)) {
        DSD_FPRINTF(stderr, "FAIL: Corroborated Phase 1 encryption did not retain lockout behavior\n");
        return 1;
    }

    if (setup_p1_retained_clear_conflict(&ctx, 0) != 0) {
        return 1;
    }
    // An unconfirmed conflict expiring under encryption lockout resumes the
    // presumed-clear call exactly like encrypted-follow mode: the tuple never
    // corroborated against explicit-clear service options, so releasing the
    // channel would drop clear voice over a single unrepeated observation.
    ctx.slots[0].crypto_attempt_m = dsd_decode_now_mono_s() - ctx.config.grant_timeout_s - 0.1;
    p25_sm_tick_ctx(&ctx, &g_opts, &g_state);
    if (ctx.state != P25_SM_TUNED || g_return_requests != 0 || encrypted_call_cache_has(3069U, 1)
        || g_state.p25_p1_crypto_conflict.active || g_state.p25_crypto_state[0] != DSD_P25_CRYPTO_CLEAR
        || !p25_crypto_audio_permitted(&g_opts, &g_state, 0)) {
        DSD_FPRINTF(stderr, "FAIL: Unconfirmed lockout conflict timeout did not resume the presumed-clear call\n");
        return 1;
    }
    return 0;
}

static int
test_p1_follow_mode_expires_clear_conflict(void) {
    p25_sm_ctx_t ctx;
    if (setup_p1_retained_clear_conflict(&ctx, 1) != 0) {
        return 1;
    }

    ctx.slots[0].crypto_attempt_m = dsd_decode_now_mono_s() - ctx.config.grant_timeout_s - 0.1;
    p25_sm_tick_ctx(&ctx, &g_opts, &g_state);
    if (ctx.state != P25_SM_TUNED || g_return_requests != 0 || !ctx.slots[0].grant_active || !ctx.slots[0].voice_active
        || ctx.slots[0].crypto_attempt_m > 0.0 || g_state.p25_p1_crypto_conflict.active
        || g_state.p25_crypto_state[0] != DSD_P25_CRYPTO_CLEAR || g_state.payload_algid != 0
        || g_state.payload_keyid != 0 || !p25_crypto_audio_permitted(&g_opts, &g_state, 0)) {
        DSD_FPRINTF(stderr, "FAIL: Encrypted-follow mode did not expire and release a clear conflict\n");
        return 1;
    }
    return 0;
}

static int
test_p1_follow_mode_does_not_clear_conflict_after_encrypted_lcw(void) {
    p25_sm_ctx_t ctx;
    if (setup_p1_retained_clear_conflict(&ctx, 1) != 0) {
        return 1;
    }

    decode_clock_step();
    p25_sm_event_t ev = p25_sm_ev_active_call(0, 3069, 0, 4009646, 1, 0x44);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (ctx.slots[0].svc_bits != 0x44 || g_state.dmr_so != 0x44 || !canonical_call_has_service(0U, 0x44, 0U, 4U)
        || !g_state.p25_p1_crypto_conflict.active || g_state.p25_crypto_state[0] != DSD_P25_CRYPTO_ENCRYPTED_PENDING) {
        DSD_FPRINTF(stderr, "FAIL: Encrypted LCW did not replace the clear conflict service options\n");
        return 1;
    }

    ctx.slots[0].crypto_attempt_m = dsd_decode_now_mono_s() - ctx.config.grant_timeout_s - 0.1;
    p25_sm_tick_ctx(&ctx, &g_opts, &g_state);
    if (ctx.state != P25_SM_TUNED || g_return_requests != 0 || !ctx.slots[0].grant_active
        || !g_state.p25_p1_crypto_conflict.active || g_state.p25_crypto_state[0] != DSD_P25_CRYPTO_ENCRYPTED_PENDING
        || g_state.payload_algid != 0xA0 || g_state.payload_keyid != 0x0064
        || p25_crypto_audio_permitted(&g_opts, &g_state, 0)) {
        DSD_FPRINTF(stderr, "FAIL: Conflict timeout reopened explicitly encrypted Phase 1 service as clear\n");
        return 1;
    }
    return 0;
}

static int
test_p1_clear_conflict_restarts_deadline(void) {
    reset_test_state();
    g_opts.trunk_tune_enc_calls = 0;
    g_state.trunk_chan_map[0x1234] = 851500000;

    p25_sm_ctx_t* ctx = p25_sm_get_ctx();
    p25_sm_init_ctx(ctx, &g_opts, &g_state);
    p25_sm_event_t ev = p25_sm_ev_group_grant(0x1234, 851500000, 3069, 4009646, 0x04);
    p25_sm_event(ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_active_call(0, 3069, 0, 4009646, 1, 0x04);
    p25_sm_event(ctx, &g_opts, &g_state, &ev);
    g_state.dmr_so = 0x04;

    if (p25_crypto_resolve(&g_opts, &g_state, DSD_P25_CRYPTO_PHASE1, 0, 0xA0, 0x0064, UINT64_C(0x0102030405060708),
                           3069)
            != DSD_P25_CRYPTO_ENCRYPTED_PENDING
        || ctx->slots[0].crypto_attempt_m <= 0.0) {
        DSD_FPRINTF(stderr, "FAIL: Initial clear conflict did not start a classification deadline\n");
        return 1;
    }
    if (p25_crypto_resolve(NULL, &g_state, DSD_P25_CRYPTO_PHASE1, 0, 0x80, 0, UINT64_C(0x1112131415161718), 3069)
        != DSD_P25_CRYPTO_CLEAR) {
        DSD_FPRINTF(stderr, "FAIL: Clear recovery did not retire the initial conflict epoch\n");
        return 1;
    }

    const double stale_deadline_m = dsd_decode_now_mono_s() - ctx->config.grant_timeout_s - 0.1;
    ctx->slots[0].crypto_attempt_m = stale_deadline_m;
    if (p25_crypto_resolve(&g_opts, &g_state, DSD_P25_CRYPTO_PHASE1, 0, 0xA0, 0x0064, UINT64_C(0x2122232425262728),
                           3069)
            != DSD_P25_CRYPTO_ENCRYPTED_PENDING
        || ctx->slots[0].crypto_attempt_m <= stale_deadline_m + ctx->config.grant_timeout_s) {
        DSD_FPRINTF(stderr, "FAIL: Fresh clear conflict reused the preceding epoch deadline\n");
        return 1;
    }
    p25_sm_tick_ctx(ctx, &g_opts, &g_state);
    if (ctx->state != P25_SM_TUNED || g_return_requests != 0 || !g_state.p25_p1_crypto_conflict.active) {
        DSD_FPRINTF(stderr, "FAIL: Fresh clear conflict expired immediately after clear recovery\n");
        return 1;
    }
    return 0;
}

static int
test_p1_grant_hdu_conflict_survives_first_active(void) {
    reset_test_state();
    g_opts.trunk_tune_enc_calls = 0;
    g_state.trunk_chan_map[0x1234] = 851500000;

    p25_sm_ctx_t* ctx = p25_sm_get_ctx();
    p25_sm_init_ctx(ctx, &g_opts, &g_state);
    p25_sm_event_t ev = p25_sm_ev_group_grant(0x1234, 851500000, 3069, 4009646, 0x04);
    p25_sm_event(ctx, &g_opts, &g_state, &ev);
    if (ctx->state != P25_SM_TUNED || ctx->slots[0].svc_bits != 0x04 || g_state.dmr_so != 0x04
        || g_state.p25_crypto_state[0] != DSD_P25_CRYPTO_CLEAR) {
        DSD_FPRINTF(stderr, "FAIL: Clear Phase 1 grant did not retain service options for HDU reconciliation\n");
        return 1;
    }

    const int algid = 0xA0;
    const int keyid = 0x0064;
    const uint64_t mi = UINT64_C(0x0102030405060708);
    g_state.p25_p1_hdu_crypto_fresh = 1;
    if (!canonical_call_begin_p1(3069U, 4009646U, 0x04U)
        || p25_crypto_resolve(&g_opts, &g_state, DSD_P25_CRYPTO_PHASE1, 0, algid, keyid, mi, 3069)
               != DSD_P25_CRYPTO_ENCRYPTED_PENDING
        || !g_state.p25_p1_crypto_conflict.active || ctx->slots[0].crypto_attempt_m <= 0.0) {
        DSD_FPRINTF(stderr, "FAIL: Conflicting HDU did not enter Phase 1 quarantine after a clear grant\n");
        return 1;
    }

    ev = p25_sm_ev_active(0);
    p25_sm_event(ctx, &g_opts, &g_state, &ev);
    if (ctx->state != P25_SM_TUNED || ctx->slots[0].voice_active || !ctx->slots[0].grant_active
        || !g_state.p25_p1_crypto_conflict.active || !g_state.p25_p1_hdu_crypto_fresh
        || g_state.p25_crypto_state[0] != DSD_P25_CRYPTO_ENCRYPTED_PENDING || g_state.payload_algid != algid
        || g_state.payload_keyid != keyid || g_state.payload_miP != mi
        || p25_crypto_audio_permitted(&g_opts, &g_state, 0) || g_return_requests != 0
        || encrypted_call_cache_has(3069U, 1)) {
        DSD_FPRINTF(stderr, "FAIL: First anonymous ACTIVE discarded the quarantined HDU tuple\n");
        return 1;
    }

    if (p25_crypto_resolve(NULL, &g_state, DSD_P25_CRYPTO_PHASE1, 0, algid, keyid, UINT64_C(0x1112131415161718), 3069)
            != DSD_P25_CRYPTO_BLOCKED
        || g_state.p25_p1_crypto_conflict.active) {
        DSD_FPRINTF(stderr, "FAIL: Preserved HDU tuple did not await matching corroboration\n");
        return 1;
    }
    return 0;
}

static int
test_p1_follow_mode_preserves_grant_conflict_deadline(void) {
    reset_test_state();
    g_opts.trunk_tune_enc_calls = 1;
    g_state.trunk_chan_map[0x1234] = 851500000;

    p25_sm_ctx_t* ctx = p25_sm_get_ctx();
    p25_sm_init_ctx(ctx, &g_opts, &g_state);
    p25_sm_event_t ev = p25_sm_ev_group_grant(0x1234, 851500000, 3069, 4009646, 0x04);
    p25_sm_event(ctx, &g_opts, &g_state, &ev);

    g_state.p25_p1_hdu_crypto_fresh = 1;
    if (!canonical_call_begin_p1(3069U, 4009646U, 0x04U)
        || p25_crypto_resolve(&g_opts, &g_state, DSD_P25_CRYPTO_PHASE1, 0, 0xA0, 0x0064, UINT64_C(0x0102030405060708),
                              3069)
               != DSD_P25_CRYPTO_ENCRYPTED_PENDING
        || !g_state.p25_p1_crypto_conflict.active || ctx->slots[0].crypto_attempt_m <= 0.0) {
        DSD_FPRINTF(stderr, "FAIL: Encrypted-follow fixture did not start the grant conflict deadline\n");
        return 1;
    }
    const double started_m = ctx->slots[0].crypto_attempt_m;

    ev = p25_sm_ev_active(0);
    p25_sm_event(ctx, &g_opts, &g_state, &ev);
    if (ctx->state != P25_SM_TUNED || !ctx->slots[0].voice_active || !ctx->slots[0].grant_active
        || !g_state.p25_p1_crypto_conflict.active || fabs(ctx->slots[0].crypto_attempt_m - started_m) > 1.0e-9
        || g_state.p25_crypto_state[0] != DSD_P25_CRYPTO_ENCRYPTED_PENDING
        || p25_crypto_audio_permitted(&g_opts, &g_state, 0) || g_return_requests != 0) {
        DSD_FPRINTF(stderr, "FAIL: First ACTIVE lost the encrypted-follow grant conflict deadline\n");
        return 1;
    }

    ctx->slots[0].crypto_attempt_m = dsd_decode_now_mono_s() - ctx->config.grant_timeout_s - 0.1;
    p25_sm_tick_ctx(ctx, &g_opts, &g_state);
    if (ctx->state != P25_SM_TUNED || !ctx->slots[0].voice_active || !ctx->slots[0].grant_active
        || g_state.p25_p1_crypto_conflict.active || ctx->slots[0].crypto_attempt_m > 0.0
        || g_state.p25_crypto_state[0] != DSD_P25_CRYPTO_CLEAR || !p25_crypto_audio_permitted(&g_opts, &g_state, 0)
        || g_return_requests != 0) {
        DSD_FPRINTF(stderr, "FAIL: Encrypted-follow grant conflict did not recover as clear at its deadline\n");
        return 1;
    }
    return 0;
}

static int
test_p1_pending_identity_restarts_crypto_without_hdu(void) {
    reset_test_state();
    g_state.trunk_chan_map[0x1234] = 851500000;

    p25_sm_ctx_t ctx;
    p25_sm_init_ctx(&ctx, &g_opts, &g_state);
    p25_sm_event_t ev = p25_sm_ev_group_grant(0x1234, 851500000, 1000, 123, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_active_call(0, 1000, 0, 123, 1, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_tdu();
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);

    if (!g_state.p25_p1_identity_pending || g_state.p25_crypto_state[0] != DSD_P25_CRYPTO_UNKNOWN) {
        DSD_FPRINTF(stderr, "FAIL: Phase 1 TDU did not arm an unknown follow-up identity\n");
        return 1;
    }

    decode_clock_step();
    ev = p25_sm_ev_active(0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (ctx.slots[0].voice_active || !g_state.p25_p1_identity_pending
        || ctx.slots[0].last_start_m <= ctx.slots[0].last_stop_m
        || g_state.p25_crypto_state[0] != DSD_P25_CRYPTO_UNKNOWN) {
        DSD_FPRINTF(stderr, "FAIL: Anonymous Phase 1 follow-up did not remain muted pending identity\n");
        return 1;
    }

    ev = p25_sm_ev_active_call(0, 1000, 0, 123, 1, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (!ctx.slots[0].voice_active || g_state.p25_p1_identity_pending
        || g_state.p25_crypto_state[0] != DSD_P25_CRYPTO_CLEAR || !p25_crypto_audio_permitted(&g_opts, &g_state, 0)) {
        DSD_FPRINTF(stderr, "FAIL: Resolved Phase 1 identity did not restart clear crypto classification\n");
        return 1;
    }
    return 0;
}

static int
test_identified_followup_without_service_restarts_crypto_pending(void) {
    reset_test_state();
    g_state.trunk_chan_map[0x1234] = 851500000;
    g_state.p25_chan_tdma_explicit[1] = 2;

    p25_sm_ctx_t ctx;
    p25_sm_init_ctx(&ctx, &g_opts, &g_state);
    p25_sm_event_t ev = p25_sm_ev_group_grant(0x1234, 851500000, 1000, 123, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_active_call(0, 1000, 0, 123, 1, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_end(0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);

    ev = p25_sm_ev_active_call(0, 1001, 0, 456, 1, P25_SM_SVC_UNKNOWN);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (ctx.slots[0].ota_tg != 1001 || ctx.slots[0].src != 456 || ctx.slots[0].svc_bits != P25_SM_SVC_UNKNOWN
        || ctx.slots[0].voice_active || g_state.p25_crypto_state[0] != DSD_P25_CRYPTO_ENCRYPTED_PENDING
        || g_state.p25_p2_audio_allowed[0] != 0 || ctx.slots[0].crypto_attempt_m <= 0.0) {
        DSD_FPRINTF(stderr, "FAIL: Identified follow-up inherited completed-epoch service options\n");
        return 1;
    }
    return 0;
}

static int
test_missed_end_identity_change_without_service_restarts_crypto_pending(void) {
    const struct {
        int tg;
        int src;
    } cases[] = {
        {1001, 123},
        {1000, 456},
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        reset_test_state();
        g_state.trunk_chan_map[0x1234] = 851500000;
        g_state.p25_chan_tdma_explicit[1] = 2;

        p25_sm_ctx_t ctx;
        p25_sm_init_ctx(&ctx, &g_opts, &g_state);
        p25_sm_event_t ev = p25_sm_ev_group_grant(0x1234, 851500000, 1000, 123, 0);
        p25_sm_event(&ctx, &g_opts, &g_state, &ev);
        ev = p25_sm_ev_active_call(0, 1000, 0, 123, 1, 0);
        p25_sm_event(&ctx, &g_opts, &g_state, &ev);
        if (!ctx.slots[0].voice_active || g_state.p25_crypto_state[0] != DSD_P25_CRYPTO_CLEAR) {
            DSD_FPRINTF(stderr, "FAIL: Missed-END service fixture did not begin clear\n");
            return 1;
        }

        ev = p25_sm_ev_active_call(0, cases[i].tg, 0, cases[i].src, 1, P25_SM_SVC_UNKNOWN);
        p25_sm_event(&ctx, &g_opts, &g_state, &ev);
        if (ctx.slots[0].ota_tg != cases[i].tg || ctx.slots[0].src != cases[i].src
            || ctx.slots[0].svc_bits != P25_SM_SVC_UNKNOWN || ctx.slots[0].voice_active
            || g_state.p25_crypto_state[0] != DSD_P25_CRYPTO_ENCRYPTED_PENDING || g_state.p25_p2_audio_allowed[0] != 0
            || ctx.slots[0].crypto_attempt_m <= 0.0) {
            DSD_FPRINTF(stderr, "FAIL: Missed-END identity change case %zu inherited preceding service options\n", i);
            return 1;
        }
    }
    return 0;
}

static int
test_conventional_end_is_follower_noop(void) {
    reset_test_state();
    g_opts.trunk_enable = 0;
    g_state.p25_cc_freq = 0;
    p25_sm_ctx_t* ctx = p25_sm_get_ctx();
    p25_sm_init_ctx(ctx, &g_opts, &g_state);
    const double now_m = dsd_decode_now_mono_s();
    dsd_call_snapshot call;

    if (!p25_sm_emit_ptt_call(&g_opts, &g_state, 0, 1000, 0, 123, 1, 0) || dsd_call_state_get(&g_state, 0U, &call) <= 0
        || call.phase != DSD_CALL_PHASE_ACTIVE) {
        DSD_FPRINTF(stderr, "FAIL: Conventional SACCH fixture did not publish an active canonical call\n");
        return 1;
    }
    if (!p25_sm_emit_end_call_at(&g_opts, &g_state, 0, 1000, 123, now_m)) {
        DSD_FPRINTF(stderr, "FAIL: Conventional SACCH END was rejected by the trunk follower\n");
        return 1;
    }
    if (dsd_call_state_get(&g_state, 0U, &call) <= 0 || call.phase != DSD_CALL_PHASE_ENDED) {
        DSD_FPRINTF(stderr, "FAIL: Conventional SACCH END did not finalize the canonical call\n");
        return 1;
    }
    if (!p25_sm_emit_ptt_call(&g_opts, &g_state, 1, 2000, 0, 456, 1, 0) || dsd_call_state_get(&g_state, 1U, &call) <= 0
        || call.phase != DSD_CALL_PHASE_ACTIVE) {
        DSD_FPRINTF(stderr, "FAIL: Conventional FACCH fixture did not publish an active canonical call\n");
        return 1;
    }
    if (p25_sm_emit_facch_end_call_at(&g_opts, &g_state, 1, 2000, 456, now_m) != P25_SM_END_APPLIED) {
        DSD_FPRINTF(stderr, "FAIL: Conventional FACCH END was rejected by the trunk follower\n");
        return 1;
    }
    if (dsd_call_state_get(&g_state, 1U, &call) <= 0 || call.phase != DSD_CALL_PHASE_ENDED) {
        DSD_FPRINTF(stderr, "FAIL: Conventional FACCH END did not finalize the canonical call\n");
        return 1;
    }
    if (ctx->state != P25_SM_IDLE || g_return_requests != 0) {
        DSD_FPRINTF(stderr, "FAIL: Conventional END follower no-op changed trunk state\n");
        return 1;
    }
    return 0;
}

static int
conventional_slot_ended_with_reason(uint8_t slot, dsd_call_end_reason want_reason, const char* label) {
    dsd_call_snapshot call;
    if (dsd_call_state_get(&g_state, slot, &call) <= 0 || call.phase != DSD_CALL_PHASE_ENDED
        || call.end_reason != (uint8_t)want_reason) {
        DSD_FPRINTF(stderr, "FAIL: Conventional %s end did not record end reason %d\n", label, (int)want_reason);
        return 1;
    }
    return 0;
}

// Regression: outside P25_SM_TUNED, the emit wrappers finish the canonical call through a
// fallback that used to hardcode DSD_CALL_END_EXPLICIT. Decoded OTA end signaling
// (MAC_END_PTT, FACCH end, TDU, LCW termination, MAC Release) must end the epoch with
// DSD_CALL_END_TERMINATOR so the event layer keeps audible identity-less receptions, while
// inactivity-driven idle/hangtime ends stay EXPLICIT.
static int
test_conventional_ota_end_reasons_are_terminator(void) {
    reset_test_state();
    g_opts.trunk_enable = 0;
    g_state.p25_cc_freq = 0;
    p25_sm_ctx_t* ctx = p25_sm_get_ctx();
    p25_sm_init_ctx(ctx, &g_opts, &g_state);
    const double now_m = dsd_decode_now_mono_s();

    if (!p25_sm_emit_ptt_call(&g_opts, &g_state, 0, 1000, 0, 123, 1, 0)
        || !p25_sm_emit_end_call_at(&g_opts, &g_state, 0, 1000, 123, now_m)
        || conventional_slot_ended_with_reason(0U, DSD_CALL_END_TERMINATOR, "MAC_END_PTT")) {
        return 1;
    }

    if (!p25_sm_emit_ptt_call(&g_opts, &g_state, 1, 1500, 0, 321, 1, 0)
        || p25_sm_emit_facch_end_call_at(&g_opts, &g_state, 1, 1500, 321, now_m) != P25_SM_END_APPLIED
        || conventional_slot_ended_with_reason(1U, DSD_CALL_END_TERMINATOR, "FACCH")) {
        return 1;
    }

    if (!p25_sm_emit_ptt_call(&g_opts, &g_state, 0, 2000, 0, 456, 1, 0)) {
        return 1;
    }
    p25_sm_emit_tdu(&g_opts, &g_state);
    if (conventional_slot_ended_with_reason(0U, DSD_CALL_END_TERMINATOR, "TDU")) {
        return 1;
    }

    if (!p25_sm_emit_ptt_call(&g_opts, &g_state, 0, 3000, 0, 789, 1, 0)) {
        return 1;
    }
    p25_sm_emit_end(&g_opts, &g_state, 0);
    if (conventional_slot_ended_with_reason(0U, DSD_CALL_END_TERMINATOR, "LCW termination")) {
        return 1;
    }

    if (!p25_sm_emit_ptt_call(&g_opts, &g_state, 0, 4000, 0, 111, 1, 0)) {
        return 1;
    }
    p25_sm_emit_mac_release(&g_opts, &g_state, 0, dsd_decode_now_mono_s());
    if (conventional_slot_ended_with_reason(0U, DSD_CALL_END_TERMINATOR, "MAC Release")) {
        return 1;
    }

    if (!p25_sm_emit_ptt_call(&g_opts, &g_state, 0, 5000, 0, 222, 1, 0)) {
        return 1;
    }
    p25_sm_emit_idle(&g_opts, &g_state, 0);
    if (conventional_slot_ended_with_reason(0U, DSD_CALL_END_EXPLICIT, "idle")) {
        return 1;
    }

    if (!p25_sm_emit_ptt_call(&g_opts, &g_state, 0, 6000, 0, 333, 1, 0)) {
        return 1;
    }
    p25_sm_emit_hangtime(&g_opts, &g_state, 0);
    if (conventional_slot_ended_with_reason(0U, DSD_CALL_END_EXPLICIT, "hangtime")) {
        return 1;
    }
    return 0;
}

static int
test_conventional_anonymous_activity_waits_for_identity(void) {
    reset_test_state();
    g_opts.trunk_enable = 0;
    g_state.p25_cc_freq = 0;
    p25_sm_ctx_t* ctx = p25_sm_get_ctx();
    p25_sm_init_ctx(ctx, &g_opts, &g_state);
    dsd_call_snapshot call;

    if (!p25_sm_emit_active_call(&g_opts, &g_state, 0, 1000, 0, 123, 1, 0x85)
        || dsd_call_state_get(&g_state, 0U, &call) <= 0 || call.phase != DSD_CALL_PHASE_ACTIVE) {
        DSD_FPRINTF(stderr, "FAIL: Conventional stale-identity fixture did not publish its first epoch\n");
        return 1;
    }
    const uint64_t first_epoch = call.epoch;

    p25_sm_emit_tdu(&g_opts, &g_state);
    if (dsd_call_state_get(&g_state, 0U, &call) <= 0 || call.phase != DSD_CALL_PHASE_ENDED
        || call.epoch != first_epoch) {
        DSD_FPRINTF(stderr, "FAIL: Conventional TDU did not finish the stale-identity fixture\n");
        return 1;
    }
    const uint64_t ended_revision = call.revision;

    if (!p25_sm_emit_active(&g_opts, &g_state, 0) || dsd_call_state_get(&g_state, 0U, &call) <= 0
        || call.phase != DSD_CALL_PHASE_ENDED || call.epoch != first_epoch || call.revision != ended_revision) {
        DSD_FPRINTF(stderr, "FAIL: Anonymous conventional activity reopened the completed canonical identity\n");
        return 1;
    }

    if (!p25_sm_emit_active_call(&g_opts, &g_state, 0, 2000, 0, 456, 1, 0x82)
        || dsd_call_state_get(&g_state, 0U, &call) <= 0 || call.phase != DSD_CALL_PHASE_ACTIVE
        || call.epoch != first_epoch + 1U || call.ota_target_id != 2000U || call.ota_source_id != 456U) {
        DSD_FPRINTF(stderr, "FAIL: Identified conventional follow-up did not open exactly one correct epoch\n");
        return 1;
    }
    return 0;
}

static int
test_conventional_anonymous_activity_preserves_service_options(void) {
    reset_test_state();
    g_opts.trunk_enable = 0;
    g_state.p25_cc_freq = 0;
    g_state.dmr_so = 0x85;
    p25_sm_ctx_t* ctx = p25_sm_get_ctx();
    p25_sm_init_ctx(ctx, &g_opts, &g_state);
    dsd_call_snapshot call;

    if (!p25_sm_emit_active_call(&g_opts, &g_state, 0, 1000, 0, 123, 1, 0x85)
        || !p25_sm_emit_active(&g_opts, &g_state, 0) || !p25_sm_emit_ptt(&g_opts, &g_state, 0)
        || dsd_call_state_get(&g_state, 0U, &call) <= 0 || call.phase != DSD_CALL_PHASE_ACTIVE || call.epoch != 1U
        || call.service_options != 0x85U || !call.emergency || call.priority != 5U) {
        DSD_FPRINTF(stderr, "FAIL: Anonymous conventional activity cleared service options or rotated the epoch\n");
        return 1;
    }
    return 0;
}

/* Issue #575: the conventional voice message carries no frequency, and with trunking off the receiver follows no
 * grant. The one frequency that names this call's carrier is what a grant update naming the call's own target wrote
 * to p25_vc_freq[] (every trunking-off writer of it is target-matched), so the call takes that. A DMR grant decoded
 * with trunking off leaves trunk_vc_freq[] behind for display; that names another channel, so the call never takes
 * it. */
static int
test_conventional_voice_takes_only_its_own_grant_frequency(void) {
    int fail = 0;
    static const char* const cases[3] = {"own grant update", "DMR leftover", "another call's grant update"};
    for (int which = 0; which < 3; which++) {
        reset_test_state();
        g_opts.trunk_enable = 0;
        g_state.p25_cc_freq = 0;
        g_state.synctype = g_state.lastsynctype = DSD_SYNC_P25P1_POS;
        p25_sm_init_ctx(p25_sm_get_ctx(), &g_opts, &g_state);
        p25_crypto_reset_slot(&g_state, 0);
        long want = 0;
        if (which == 0) {
            /* As a grant update naming this call's target leaves it. */
            g_state.p25_vc_freq[0] = 851012500L;
            g_state.p25_conventional_grant_freq[0] = 851012500L;
            g_state.p25_conventional_grant_target[0] = 1000U;
            want = 851012500L;
        } else if (which == 1) {
            g_state.trunk_vc_freq[0] = g_state.trunk_vc_freq[1] = 852012500L;
        } else {
            /* As a grant update naming another call, TG 2000, leaves them: not this call's frequency. */
            g_state.p25_vc_freq[0] = g_state.p25_vc_freq[1] = 851012500L;
            g_state.p25_conventional_grant_freq[0] = 851012500L;
            g_state.p25_conventional_grant_target[0] = 2000U;
        }
        dsd_call_snapshot call = {0};
        if (!p25_sm_emit_active_call(&g_opts, &g_state, 0, 1000, 0, 123, 1, 0)
            || dsd_call_state_get(&g_state, 0U, &call) <= 0 || call.phase != DSD_CALL_PHASE_ACTIVE
            || call.frequency_hz != want) {
            DSD_FPRINTF(stderr, "FAIL: Conventional call frequency %lld, expected %ld (%s)\n",
                        (long long)call.frequency_hz, want, cases[which]);
            fail = 1;
        }
        if (!p25_sm_emit_active(&g_opts, &g_state, 0) || dsd_call_state_get(&g_state, 0U, &call) <= 0
            || call.frequency_hz != want) {
            DSD_FPRINTF(stderr, "FAIL: Anonymous conventional activity frequency %lld, expected %ld (%s)\n",
                        (long long)call.frequency_hz, want, cases[which]);
            fail = 1;
        }
    }
    return fail;
}

static int
test_conventional_unknown_service_stays_unconfirmed(void) {
    reset_test_state();
    g_opts.trunk_enable = 0;
    g_state.p25_cc_freq = 0;
    p25_sm_ctx_t* ctx = p25_sm_get_ctx();
    p25_sm_init_ctx(ctx, &g_opts, &g_state);
    dsd_call_snapshot call;

    if (!p25_sm_emit_ptt_call(&g_opts, &g_state, 0, 1000, 0, 123, 1, P25_SM_SVC_UNKNOWN)
        || dsd_call_state_get(&g_state, 0U, &call) <= 0 || call.phase != DSD_CALL_PHASE_ACTIVE
        || call.has_service_metadata != 0U || call.service_options != 0U || call.emergency != 0U
        || call.priority != 0U) {
        DSD_FPRINTF(stderr, "FAIL: Conventional unknown service options were recorded as confirmed metadata\n");
        return 1;
    }

    reset_test_state();
    g_opts.trunk_enable = 0;
    g_state.p25_cc_freq = 0;
    ctx = p25_sm_get_ctx();
    p25_sm_init_ctx(ctx, &g_opts, &g_state);
    if (!p25_sm_emit_ptt_call(&g_opts, &g_state, 0, 1000, 0, 123, 1, 0x85)
        || dsd_call_state_get(&g_state, 0U, &call) <= 0 || call.has_service_metadata == 0U) {
        DSD_FPRINTF(stderr, "FAIL: Conventional stale-service fixture did not publish confirmed metadata\n");
        return 1;
    }
    const uint64_t first_epoch = call.epoch;
    if (!p25_sm_emit_ptt_call(&g_opts, &g_state, 0, 2000, 0, 456, 1, P25_SM_SVC_UNKNOWN)
        || dsd_call_state_get(&g_state, 0U, &call) <= 0 || call.phase != DSD_CALL_PHASE_ACTIVE
        || call.epoch != first_epoch + 1U || call.ota_target_id != 2000U || call.ota_source_id != 456U
        || call.has_service_metadata != 0U || call.service_options != 0U || call.emergency != 0U
        || call.priority != 0U) {
        DSD_FPRINTF(stderr, "FAIL: Conventional unknown BEGIN inherited service metadata from a prior epoch\n");
        return 1;
    }
    return 0;
}

// Test: END closes one transmission but retains the traffic allocation until
// its inactivity hang expires.
static int
test_end_clears_voice(void) {
    reset_test_state();
    g_state.trunk_chan_map[0x1234] = 851500000;

    p25_sm_ctx_t ctx;
    p25_sm_init_ctx(&ctx, &g_opts, &g_state);

    // Grant -> PTT -> END
    p25_sm_event_t ev = p25_sm_ev_group_grant(0x1234, 851500000, 1000, 123, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);

    ev = p25_sm_ev_ptt(0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);

    ev = p25_sm_ev_end(0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);

    if (ctx.state != P25_SM_TUNED || p25_sm_hangtime_started_m(&ctx) <= 0.0 || !ctx.slots[0].grant_active) {
        DSD_FPRINTF(stderr, "FAIL: Expected retained TUNED allocation after END, got %s\n",
                    p25_sm_state_name(ctx.state));
        return 1;
    }
    if (ctx.slots[0].voice_active != 0) {
        DSD_FPRINTF(stderr, "FAIL: Expected slot[0].voice_active=0 after END\n");
        return 1;
    }
    if (g_return_requests != 0) {
        DSD_FPRINTF(stderr, "FAIL: END requested a control-channel return\n");
        return 1;
    }

    expire_traffic_hang(&ctx);
    if (ctx.state != P25_SM_ON_CC || g_return_requests != 1) {
        DSD_FPRINTF(stderr, "FAIL: Hang expiry did not release exactly once\n");
        return 1;
    }
    return 0;
}

static int
test_tdma_boundaries_only_hang_after_last_assigned_voice(void) {
    reset_test_state();
    g_state.trunk_chan_map[0x1234] = 851500000;
    g_state.trunk_chan_map[0x1235] = 851500000;
    g_state.p25_chan_tdma_explicit[1] = 2;

    p25_sm_ctx_t ctx;
    p25_sm_init_ctx(&ctx, &g_opts, &g_state);
    p25_sm_event_t ev = p25_sm_ev_group_grant(0x1234, 851500000, 1000, 123, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);

    ev = p25_sm_ev_idle(1);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (ctx.vc_activity_seen || p25_sm_hangtime_started_m(&ctx) > 0.0 || !ctx.slots[0].grant_active) {
        DSD_FPRINTF(stderr, "FAIL: Unassigned companion IDLE manufactured traffic activity or hang\n");
        return 1;
    }

    const double stale_m = dsd_decode_now_mono_s() - ctx.config.grant_timeout_s - 0.1;
    ctx.t_tune_m = stale_m;
    ctx.slots[0].last_grant_m = stale_m;
    p25_sm_tick_ctx(&ctx, &g_opts, &g_state);
    if (ctx.state != P25_SM_ON_CC || g_return_requests != 1) {
        DSD_FPRINTF(stderr, "FAIL: Unassigned companion IDLE suppressed the grant timeout\n");
        return 1;
    }

    reset_test_state();
    g_state.trunk_chan_map[0x1234] = 851500000;
    g_state.trunk_chan_map[0x1235] = 851500000;
    g_state.p25_chan_tdma_explicit[1] = 2;
    p25_sm_init_ctx(&ctx, &g_opts, &g_state);
    ev = p25_sm_ev_group_grant(0x1234, 851500000, 1000, 123, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_group_grant(0x1235, 851500000, 2000, 456, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_ptt_call(0, 1000, 0, 123, 1, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_ptt_call(1, 2000, 0, 456, 1, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);

    ev = p25_sm_ev_hangtime(1);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (!ctx.slots[0].voice_active || ctx.slots[1].voice_active || p25_sm_hangtime_started_m(&ctx) > 0.0) {
        DSD_FPRINTF(stderr, "FAIL: Ending one assigned slot armed hang while its companion remained active\n");
        return 1;
    }

    ev = p25_sm_ev_end(0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (p25_sm_hangtime_started_m(&ctx) <= 0.0 || g_return_requests != 0) {
        DSD_FPRINTF(stderr, "FAIL: Last assigned voice transition did not arm traffic hang\n");
        return 1;
    }
    return 0;
}

static int
test_tdma_idle_ends_voice_with_newer_grant(void) {
    reset_test_state();
    g_state.trunk_chan_map[0x1234] = 851500000;
    g_state.p25_chan_tdma_explicit[1] = 2;

    p25_sm_ctx_t ctx;
    p25_sm_init_ctx(&ctx, &g_opts, &g_state);
    p25_sm_event_t ev = p25_sm_ev_group_grant(0x1234, 851500000, 1000, 123, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_ptt_call(0, 1000, 0, 123, 1, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);

    const double idle_observed_m = ctx.slots[0].last_grant_m;
    decode_clock_step();
    ev = p25_sm_ev_group_grant_update(0x1234, 851500000, 1000, 123, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    const double newer_grant_m = ctx.slots[0].last_grant_m;
    if (!ctx.slots[0].voice_active || newer_grant_m <= idle_observed_m) {
        DSD_FPRINTF(stderr, "FAIL: TDMA IDLE fixture did not retain active voice with a newer grant\n");
        return 1;
    }

    ev = p25_sm_ev_idle_at(0, idle_observed_m);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (ctx.slots[0].voice_active || !ctx.slots[0].grant_active || ctx.slots[0].target_id != 1000
        || ctx.slots[0].src != 123 || fabs(ctx.slots[0].last_grant_m - newer_grant_m) > 1.0e-9
        || p25_sm_hangtime_started_m(&ctx) <= 0.0 || g_state.p25_crypto_state[0] != DSD_P25_CRYPTO_CLEAR
        || g_state.p25_p2_audio_allowed[0]) {
        DSD_FPRINTF(stderr, "FAIL: TDMA IDLE did not end voice while preserving its newer grant\n");
        return 1;
    }

    dsd_tg_policy_call_route candidate_route = {2000U, 456U, 851500000L, 0x1234, 0, 0};
    dsd_tg_policy_decision candidate_decision = {0};
    candidate_decision.priority = 100;
    candidate_decision.tune_allowed = 1;
    candidate_decision.preempt_requested = 1;
    if (!dsd_tg_policy_should_preempt(&g_opts, &g_state, &candidate_route, &candidate_decision, newer_grant_m + 2.0)) {
        DSD_FPRINTF(stderr, "FAIL: TDMA IDLE discarded the newer grant's active policy route\n");
        return 1;
    }

    expire_traffic_hang(&ctx);
    if (ctx.state != P25_SM_ON_CC || g_return_requests != 1) {
        DSD_FPRINTF(stderr, "FAIL: Newer-grant TDMA IDLE did not release after hangtime\n");
        return 1;
    }
    return 0;
}

// An IDLE whose payload carries a grant for its own slot keeps that grant: the decoder observes the IDLE, dispatches the
// payload, then emits the IDLE. When the clock does not move meanwhile (an I/Q replay's window, a coarse clock), the
// grant shares the IDLE's clock reading, so the slot's grant sequence orders them, and an IDLE observed after a grant
// at that same reading still ends it (issue #747).
static int
test_tdma_idle_keeps_grant_its_payload_carries(void) {
    reset_test_state();
    g_state.trunk_chan_map[0x1234] = 851500000;
    g_state.p25_chan_tdma_explicit[1] = 2;

    p25_sm_ctx_t ctx;
    p25_sm_init_ctx(&ctx, &g_opts, &g_state);
    p25_sm_event_t ev = p25_sm_ev_group_grant(0x1234, 851500000, 1000, 123, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_ptt_call(0, 1000, 0, 123, 1, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    decode_clock_step();

    const double idle_observed_m = dsd_decode_now_mono_s();
    const uint32_t idle_grant_seq = ctx.slots[0].grant_seq;
    ev = p25_sm_ev_group_grant_update(0x1234, 851500000, 1000, 123, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (!ctx.slots[0].voice_active || ctx.slots[0].grant_seq == idle_grant_seq
        || fabs(ctx.slots[0].last_grant_m - idle_observed_m) > 1.0e-9) {
        DSD_FPRINTF(stderr, "FAIL: IDLE payload grant fixture did not stamp the grant at the IDLE's reading\n");
        return 1;
    }

    ev = p25_sm_ev_idle_observed(0, idle_observed_m, idle_grant_seq);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    dsd_tg_policy_call_route candidate_route = {2000U, 456U, 851500000L, 0x1234, 0, 0};
    dsd_tg_policy_decision candidate_decision = {0};
    candidate_decision.priority = 100;
    candidate_decision.tune_allowed = 1;
    candidate_decision.preempt_requested = 1;
    if (ctx.slots[0].voice_active || !ctx.slots[0].grant_active || ctx.slots[0].target_id != 1000
        || !dsd_tg_policy_should_preempt(&g_opts, &g_state, &candidate_route, &candidate_decision,
                                         idle_observed_m + 2.0)) {
        DSD_FPRINTF(stderr, "FAIL: TDMA IDLE dropped the grant its own payload carried\n");
        return 1;
    }

    ev = p25_sm_ev_ptt_call(0, 1000, 0, 123, 1, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_idle_observed(0, dsd_decode_now_mono_s(), ctx.slots[0].grant_seq);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (ctx.slots[0].voice_active
        || dsd_tg_policy_should_preempt(&g_opts, &g_state, &candidate_route, &candidate_decision,
                                        idle_observed_m + 2.0)) {
        DSD_FPRINTF(stderr, "FAIL: TDMA IDLE observed after a same-reading grant kept its policy route\n");
        return 1;
    }
    return 0;
}

static int
test_anonymous_followup_restarts_crypto_pending(void) {
    reset_test_state();
    g_state.trunk_chan_map[0x1234] = 851500000;
    g_state.p25_chan_tdma_explicit[1] = 2;

    p25_sm_ctx_t ctx;
    p25_sm_init_ctx(&ctx, &g_opts, &g_state);
    p25_sm_event_t ev = p25_sm_ev_group_grant(0x1234, 851500000, 1000, 123, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_ptt(0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (g_state.p25_crypto_state[0] != DSD_P25_CRYPTO_CLEAR || !ctx.slots[0].voice_active) {
        DSD_FPRINTF(stderr, "FAIL: Initial clear assignment did not enter clear voice\n");
        return 1;
    }

    ev = p25_sm_ev_end(0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    // Past the post-END retention tail: inside it an identity-less ACTIVE is
    // retention of the ended call and must not reopen (P25_P2_ACTIVE_PTT_EPOCH
    // covers that); after it, one that fails identity decode is the next
    // transmission and must not inherit the ended call's clear classification.
    ctx.slots[0].last_end_m = dsd_decode_now_mono_s() - 1.1;
    ev = p25_sm_ev_active(0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (g_state.p25_crypto_state[0] != DSD_P25_CRYPTO_ENCRYPTED_PENDING || ctx.slots[0].svc_bits != P25_SM_SVC_UNKNOWN
        || ctx.slots[0].voice_active || g_state.p25_p2_audio_allowed[0] != 0 || ctx.slots[0].crypto_attempt_m <= 0.0) {
        DSD_FPRINTF(stderr, "FAIL: Anonymous follow-up inherited stale clear crypto classification\n");
        return 1;
    }
    return 0;
}

static int
test_source_less_duplicate_grant_republishes_crypto(void) {
    reset_test_state();
    g_state.trunk_chan_map[0x1234] = 851500000;
    g_state.p25_chan_tdma_explicit[1] = 2;

    p25_sm_ctx_t ctx;
    p25_sm_init_ctx(&ctx, &g_opts, &g_state);
    p25_sm_event_t ev = p25_sm_ev_group_grant(0x1234, 851500000, 1000, 0, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_active_call(0, 1000, 0, 0, 1, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (!ctx.slots[0].voice_active || dsd_call_state_end(&g_state, 0U, 0.0) <= 0) {
        DSD_FPRINTF(stderr, "FAIL: Source-less crypto republish fixture did not retain stale activity\n");
        return 1;
    }

    g_state.payload_algid = 0x84;
    g_state.payload_keyid = 0x1234;
    g_state.payload_miP = UINT64_C(0x0102030405060708);
    g_state.p25_crypto_state[0] = DSD_P25_CRYPTO_BLOCKED;
    ev = p25_sm_ev_group_grant_update(0x1234, 851500000, 1000, 0, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);

    dsd_call_snapshot call;
    if (dsd_call_state_get(&g_state, 0U, &call) <= 0 || call.phase != DSD_CALL_PHASE_ENDED || call.algid != 0x84U
        || call.kid != 0x1234U || call.mi != UINT64_C(0x0102030405060708) || call.crypto != DSD_CALL_CRYPTO_ENCRYPTED
        || call.audio_permitted != 0U) {
        DSD_FPRINTF(stderr, "FAIL: Source-less duplicate grant dropped the crypto republish\n");
        return 1;
    }
    return 0;
}

static int
test_unassigned_companion_start_is_rejected(void) {
    reset_test_state();
    g_state.trunk_chan_map[0x1234] = 851500000;
    g_state.p25_chan_tdma_explicit[1] = 2;

    p25_sm_ctx_t ctx;
    p25_sm_init_ctx(&ctx, &g_opts, &g_state);
    p25_sm_event_t ev = p25_sm_ev_group_grant(0x1234, 851500000, 1000, 123, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_ptt_call(0, 1000, 0, 123, 1, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_end(0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    const double hang_started_m = p25_sm_hangtime_started_m(&ctx);

    ev = p25_sm_ev_active_call(1, 2000, 0, 456, 1, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (ctx.slots[1].voice_active || fabs(p25_sm_hangtime_started_m(&ctx) - hang_started_m) > 1.0e-9
        || ctx.state != P25_SM_TUNED || g_return_requests != 0 || !g_state.p25_p2_media_rejected[1]
        || g_state.p25_p2_audio_allowed[1] != 0) {
        DSD_FPRINTF(stderr, "FAIL: Unassigned companion ACTIVE bypassed routing policy or canceled hang\n");
        return 1;
    }
    return 0;
}

// Test: State name function for 4-state model
/* #506: a frontend command that retunes to the control channel itself (user
 * lockout, manual return-to-CC) bypasses p25_sm_release(). The SM must be handed
 * its parked state, or every later grant is judged as a preemption of the
 * assignment it was following. */
static int
test_external_cc_tune_hands_off_assignment(void) {
    reset_test_state();
    g_state.trunk_chan_map[0x1234] = 851500000;
    g_state.trunk_chan_map[0x1235] = 852500000;

    p25_sm_ctx_t ctx;
    p25_sm_init_ctx(&ctx, &g_opts, &g_state);
    p25_sm_event_t ev = p25_sm_ev_group_grant(0x1234, 851500000, 1000, 123, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_active_call(0, 1000, 0, 123, 1, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (ctx.state != P25_SM_TUNED || !ctx.slots[0].voice_active) {
        DSD_FPRINTF(stderr, "FAIL: External CC tune fixture did not follow the first assignment\n");
        return 1;
    }

    // The command path resets the decoder without informing the SM: a grant for
    // another talkgroup is then refused as a preemption of the phantom call.
    g_opts.trunk_is_tuned = 0;
    g_state.p25_vc_freq[0] = g_state.p25_vc_freq[1] = 0;
    g_state.trunk_vc_freq[0] = g_state.trunk_vc_freq[1] = 0;
    ev = p25_sm_ev_group_grant(0x1235, 852500000, 2000, 456, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (ctx.state != P25_SM_TUNED || ctx.vc_freq_hz != 851500000 || ctx.slots[0].ota_tg != 1000) {
        DSD_FPRINTF(stderr, "FAIL: Uninformed SM no longer reproduces the #506 phantom-call refusal\n");
        return 1;
    }

    if (!p25_sm_on_external_cc_tune(&ctx, &g_opts, &g_state, DSD_TRUNK_TUNE_RESULT_OK, 0U, "user-lockout")) {
        DSD_FPRINTF(stderr, "FAIL: External CC tune was not handed off\n");
        return 1;
    }
    if (ctx.state != P25_SM_ON_CC || ctx.slots[0].voice_active || ctx.slots[0].last_active_m > 0.0
        || ctx.vc_freq_hz != 0 || !ctx.cc_sync_pending || g_return_requests != 0 || canonical_slot_is_active(0U)) {
        DSD_FPRINTF(stderr, "FAIL: External CC tune left assignment state behind (state=%s)\n",
                    p25_sm_state_name(ctx.state));
        return 1;
    }

    // Grants stay gated until the CC decodes after the tune, as for every return.
    ev = p25_sm_ev_group_grant(0x1235, 852500000, 2000, 456, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (ctx.state != P25_SM_ON_CC || ctx.vc_freq_hz != 0) {
        DSD_FPRINTF(stderr, "FAIL: Grant accepted before the CC decoded after the external tune\n");
        return 1;
    }

    // A parked SM is only re-gated: a manual return keeps its stale-regrant guard.
    ctx.recent_call_ends[0].valid = 1;
    if (!p25_sm_on_external_cc_tune(&ctx, &g_opts, &g_state, DSD_TRUNK_TUNE_RESULT_OK, 0U, "return-to-cc")
        || ctx.state != P25_SM_ON_CC || !ctx.cc_sync_pending || !ctx.recent_call_ends[0].valid) {
        DSD_FPRINTF(stderr, "FAIL: External CC tune on a parked SM did not preserve its context\n");
        return 1;
    }
    ctx.recent_call_ends[0].valid = 0;
    g_state.p25_last_cc_msg_time_m = dsd_decode_now_mono_s() + 0.01;
    ev = p25_sm_ev_group_grant(0x1235, 852500000, 2000, 456, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (ctx.state != P25_SM_TUNED || ctx.vc_freq_hz != 852500000 || ctx.slots[0].ota_tg != 2000) {
        DSD_FPRINTF(stderr, "FAIL: Next grant was not followed after the external CC tune (state=%s freq=%ld)\n",
                    p25_sm_state_name(ctx.state), ctx.vc_freq_hz);
        return 1;
    }

    // A refused tune and an idle SM have nothing to hand off.
    if (p25_sm_on_external_cc_tune(&ctx, &g_opts, &g_state, DSD_TRUNK_TUNE_RESULT_FAILED, 0U, "user-lockout")
        || ctx.state != P25_SM_TUNED) {
        DSD_FPRINTF(stderr, "FAIL: Refused external CC tune changed SM state\n");
        return 1;
    }
    p25_sm_ctx_t idle;
    g_state.p25_cc_freq = 0;
    p25_sm_init_ctx(&idle, &g_opts, &g_state);
    if (p25_sm_on_external_cc_tune(&idle, &g_opts, &g_state, DSD_TRUNK_TUNE_RESULT_OK, 0U, "user-lockout")
        || idle.state != P25_SM_IDLE) {
        DSD_FPRINTF(stderr, "FAIL: Idle SM was handed an external CC tune\n");
        return 1;
    }
    return 0;
}

/* The asynchronous leg: a PENDING CC tune keeps grants gated until the tuner
 * reports completion, and then until the CC decodes after that boundary. */
static int
test_external_cc_tune_pending_waits_for_completion(void) {
    reset_test_state();
    g_state.trunk_chan_map[0x1234] = 851500000;
    g_state.trunk_chan_map[0x1235] = 852500000;

    p25_sm_ctx_t ctx;
    p25_sm_init_ctx(&ctx, &g_opts, &g_state);
    p25_sm_event_t ev = p25_sm_ev_group_grant(0x1234, 851500000, 1000, 123, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    const uint64_t request_id = dsd_trunk_tuning_request_begin();
    if (ctx.state != P25_SM_TUNED || request_id == 0U) {
        DSD_FPRINTF(stderr, "FAIL: Pending external CC tune fixture did not start\n");
        return 1;
    }

    if (!p25_sm_on_external_cc_tune(&ctx, &g_opts, &g_state, DSD_TRUNK_TUNE_RESULT_PENDING, request_id, "user-lockout")
        || ctx.state != P25_SM_ON_CC || !ctx.cc_tune_pending || ctx.cc_tune_request_id != request_id
        || ctx.vc_freq_hz != 0 || ctx.slots[0].voice_active) {
        DSD_FPRINTF(stderr, "FAIL: Pending external CC tune was not awaited (state=%s)\n",
                    p25_sm_state_name(ctx.state));
        return 1;
    }

    // Still moving: the grant waits for the tuner.
    ev = p25_sm_ev_group_grant(0x1235, 852500000, 2000, 456, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (ctx.state != P25_SM_ON_CC || !ctx.cc_tune_pending) {
        DSD_FPRINTF(stderr, "FAIL: Grant accepted while the external CC tune was still pending\n");
        return 1;
    }

    // Tuner done, CC not yet decoded after it: the grant still waits.
    dsd_trunk_tuning_request_complete(request_id, DSD_TRUNK_TUNE_RESULT_OK);
    ev = p25_sm_ev_group_grant(0x1235, 852500000, 2000, 456, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (ctx.state != P25_SM_ON_CC || ctx.cc_tune_pending || !ctx.cc_sync_pending) {
        DSD_FPRINTF(stderr, "FAIL: Completed external CC tune did not move to the decoded-CC gate\n");
        return 1;
    }

    g_state.p25_last_cc_msg_time_m = dsd_decode_now_mono_s() + 0.01;
    ev = p25_sm_ev_group_grant(0x1235, 852500000, 2000, 456, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    dsd_trunk_tuning_requests_reset();
    if (ctx.state != P25_SM_TUNED || ctx.vc_freq_hz != 852500000) {
        DSD_FPRINTF(stderr, "FAIL: Next grant was not followed after the pending external CC tune (state=%s)\n",
                    p25_sm_state_name(ctx.state));
        return 1;
    }
    return 0;
}

static int
test_state_names(void) {
    if (strcmp(p25_sm_state_name(P25_SM_IDLE), "IDLE") != 0) {
        DSD_FPRINTF(stderr, "FAIL: Expected 'IDLE'\n");
        return 1;
    }
    if (strcmp(p25_sm_state_name(P25_SM_ON_CC), "ON_CC") != 0) {
        DSD_FPRINTF(stderr, "FAIL: Expected 'ON_CC'\n");
        return 1;
    }
    if (strcmp(p25_sm_state_name(P25_SM_TUNED), "TUNED") != 0) {
        DSD_FPRINTF(stderr, "FAIL: Expected 'TUNED'\n");
        return 1;
    }
    if (strcmp(p25_sm_state_name(P25_SM_HUNTING), "HUNT") != 0) {
        DSD_FPRINTF(stderr, "FAIL: Expected 'HUNT'\n");
        return 1;
    }
    return 0;
}

// Test: Config defaults
static int
test_config_defaults(void) {
    reset_test_state();
    p25_sm_ctx_t ctx;
    p25_sm_init_ctx(&ctx, &g_opts, &g_state);

    // Check defaults (aligned with op25 timing parameters)
    if (ctx.config.hangtime_s != 2.0) {
        DSD_FPRINTF(stderr, "FAIL: Expected hangtime_s=2.0 (op25 TGID_HOLD_TIME), got %.2f\n", ctx.config.hangtime_s);
        return 1;
    }
    if (ctx.config.grant_timeout_s != 3.0) {
        DSD_FPRINTF(stderr, "FAIL: Expected grant_timeout_s=3.0 (op25 TSYS_HOLD_TIME), got %.2f\n",
                    ctx.config.grant_timeout_s);
        return 1;
    }
    if (ctx.config.cc_grace_s != 5.0) {
        DSD_FPRINTF(stderr, "FAIL: Expected cc_grace_s=5.0 (op25 CC_HUNT_TIME), got %.2f\n", ctx.config.cc_grace_s);
        return 1;
    }
    return 0;
}

// Test: Singleton access
static int
test_singleton(void) {
    p25_sm_ctx_t* sm1 = p25_sm_get_ctx();
    p25_sm_ctx_t* sm2 = p25_sm_get_ctx();

    if (sm1 != sm2) {
        DSD_FPRINTF(stderr, "FAIL: Singleton should return same pointer\n");
        return 1;
    }
    if (!sm1->initialized) {
        DSD_FPRINTF(stderr, "FAIL: Singleton should be initialized\n");
        return 1;
    }
    return 0;
}

// Test: SACCH slot mapping helper
static int
test_sacch_slot_mapping(void) {
    // SACCH uses inverted slot mapping
    if (p25_sacch_to_voice_slot(0) != 1) {
        DSD_FPRINTF(stderr, "FAIL: p25_sacch_to_voice_slot(0) should be 1\n");
        return 1;
    }
    if (p25_sacch_to_voice_slot(1) != 0) {
        DSD_FPRINTF(stderr, "FAIL: p25_sacch_to_voice_slot(1) should be 0\n");
        return 1;
    }
    return 0;
}

// Test: P25P2 TDMA - END on one slot keeps TUNED if other slot still active
static int
test_tdma_partial_end_stays_tuned(void) {
    reset_test_state();
    g_state.trunk_chan_map[0x1234] = 851500000;
    g_state.trunk_chan_map[0x1235] = 851500000;
    // Mark this channel as TDMA (P25P2)
    g_state.p25_chan_tdma_explicit[1] = 2; // iden=1, explicit TDMA hint

    p25_sm_ctx_t ctx;
    p25_sm_init_ctx(&ctx, &g_opts, &g_state);

    // Grant on TDMA channel
    p25_sm_event_t ev = p25_sm_ev_group_grant(0x1234, 851500000, 1000, 123, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_group_grant(0x1235, 851500000, 2000, 456, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);

    // Should be detected as TDMA
    if (!ctx.vc_is_tdma) {
        DSD_FPRINTF(stderr, "FAIL: Expected vc_is_tdma=1 for TDMA channel\n");
        return 1;
    }

    // PTT on both slots
    ev = p25_sm_ev_ptt(0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_ptt(1);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);

    // Simulate audio allowed on slot 1 (slot 0 will end, slot 1 still active)
    g_state.p25_p2_audio_allowed[1] = 1;

    // END on slot 0 only
    ev = p25_sm_ev_end(0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);

    // Should stay TUNED because slot 1 is still active
    if (ctx.state != P25_SM_TUNED) {
        DSD_FPRINTF(stderr, "FAIL: Expected TUNED after END on slot 0 (slot 1 still active), got %s\n",
                    p25_sm_state_name(ctx.state));
        return 1;
    }

    // Now end slot 1 as well
    g_state.p25_p2_audio_allowed[1] = 0;
    ev = p25_sm_ev_end(1);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);

    // Both transmissions have ended, but the physical allocation remains.
    if (ctx.state != P25_SM_TUNED || p25_sm_hangtime_started_m(&ctx) <= 0.0 || g_return_requests != 0) {
        DSD_FPRINTF(stderr, "FAIL: Expected retained TDMA carrier after both ENDs, got %s\n",
                    p25_sm_state_name(ctx.state));
        return 1;
    }

    expire_traffic_hang(&ctx);
    if (ctx.state != P25_SM_ON_CC || g_return_requests != 1) {
        DSD_FPRINTF(stderr, "FAIL: TDMA hang expiry did not release exactly once\n");
        return 1;
    }

    return 0;
}

// Test: P25P2 TDMA - an armed grant on the other slot keeps the carrier until
// that slot ends or times out, even if it has not produced PTT/ACTIVE yet.
static int
test_tdma_pending_other_slot_blocks_release(void) {
    reset_test_state();
    g_state.trunk_chan_map[0x1234] = 851500000;
    g_state.trunk_chan_map[0x1235] = 851500000;
    g_state.p25_chan_tdma_explicit[1] = 2;

    p25_sm_ctx_t ctx;
    p25_sm_init_ctx(&ctx, &g_opts, &g_state);

    p25_sm_event_t ev = p25_sm_ev_group_grant(0x1234, 851500000, 1000, 123, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_group_grant(0x1235, 851500000, 1001, 124, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);

    if (!ctx.slots[1].grant_active || ctx.slots[1].target_id != 1001) {
        DSD_FPRINTF(stderr, "FAIL: Expected slot 1 pending grant context\n");
        return 1;
    }

    ev = p25_sm_ev_ptt(0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    g_state.p25_p2_audio_allowed[0] = 1;

    ev = p25_sm_ev_end(0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);

    if (ctx.state != P25_SM_TUNED) {
        DSD_FPRINTF(stderr, "FAIL: Expected TUNED while slot 1 has a pending grant, got %s\n",
                    p25_sm_state_name(ctx.state));
        return 1;
    }
    if (ctx.slots[0].grant_active != 1 || ctx.slots[1].grant_active != 1) {
        DSD_FPRINTF(stderr, "FAIL: END discarded a retained slot assignment\n");
        return 1;
    }
    /* The countdown runs -- slot 0's END is a fact about slot 0 -- but a
       companion assignment the SM has reason to follow outranks it until its
       own acquisition window closes, which the two ticks below pin. */
    if (p25_sm_hangtime_started_m(&ctx) <= 0.0) {
        DSD_FPRINTF(stderr, "FAIL: Expected the ended slot to start the hangtime countdown\n");
        return 1;
    }

    double acquisition_m = dsd_decode_now_mono_s() - ctx.config.hangtime_s - 0.1;
    ctx.t_tune_m = acquisition_m;
    ctx.slots[1].last_grant_m = acquisition_m;
    p25_sm_tick_ctx(&ctx, &g_opts, &g_state);
    if (ctx.state != P25_SM_TUNED || g_return_requests != 0) {
        DSD_FPRINTF(stderr, "FAIL: Pending companion did not survive until its grant deadline\n");
        return 1;
    }

    acquisition_m = dsd_decode_now_mono_s() - ctx.config.grant_timeout_s - 0.1;
    ctx.t_tune_m = acquisition_m;
    ctx.slots[1].last_grant_m = acquisition_m;
    p25_sm_tick_ctx(&ctx, &g_opts, &g_state);
    if (ctx.state != P25_SM_ON_CC || g_return_requests != 1) {
        DSD_FPRINTF(stderr, "FAIL: Pending companion did not release on grant timeout\n");
        return 1;
    }

    reset_test_state();
    g_opts.trunk_tune_data_calls = 1;
    g_state.trunk_chan_map[0x1234] = 851500000;
    g_state.trunk_chan_map[0x1235] = 851500000;
    g_state.p25_chan_tdma_explicit[1] = 2;
    p25_sm_init_ctx(&ctx, &g_opts, &g_state);
    ev = p25_sm_ev_group_grant(0x1234, 851500000, 1000, 123, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_group_data_grant(0x1235, 851500000, 1001, 124, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_ptt(0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_end(0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (p25_sm_hangtime_started_m(&ctx) <= 0.0 || !ctx.slots[1].grant_active || !ctx.slots[1].data_call) {
        DSD_FPRINTF(stderr, "FAIL: Expected the ended slot to start the countdown beside the data grant\n");
        return 1;
    }
    acquisition_m = dsd_decode_now_mono_s() - ctx.config.hangtime_s - 0.1;
    ctx.t_tune_m = acquisition_m;
    ctx.slots[1].last_grant_m = acquisition_m;
    p25_sm_tick_ctx(&ctx, &g_opts, &g_state);
    if (ctx.state != P25_SM_TUNED || g_return_requests != 0) {
        DSD_FPRINTF(stderr, "FAIL: Pending data companion did not survive until its grant deadline\n");
        return 1;
    }
    acquisition_m = dsd_decode_now_mono_s() - ctx.config.grant_timeout_s - 0.1;
    ctx.t_tune_m = acquisition_m;
    ctx.slots[1].last_grant_m = acquisition_m;
    p25_sm_tick_ctx(&ctx, &g_opts, &g_state);
    if (ctx.state != P25_SM_ON_CC || g_return_requests != 1) {
        DSD_FPRINTF(stderr, "FAIL: Pending data companion did not release on grant timeout\n");
        return 1;
    }

    return 0;
}

// Test: P25P2 TDMA - an encrypted locked-out slot does not keep media active,
// while the retained carrier still observes normal inactivity hangtime.
static int
test_tdma_enc_lockout_slot_does_not_block_release(void) {
    reset_test_state();
    g_opts.trunk_tune_enc_calls = 0;
    g_state.trunk_chan_map[0x1234] = 851500000;
    g_state.trunk_chan_map[0x1235] = 851500000;
    g_state.p25_chan_tdma_explicit[1] = 2;

    p25_sm_ctx_t ctx;
    p25_sm_init_ctx(&ctx, &g_opts, &g_state);

    p25_sm_event_t ev = p25_sm_ev_group_grant(0x1234, 851500000, 1000, 123, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_group_grant(0x1235, 851500000, 1001, 124, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_ptt(0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_ptt(1);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    g_state.p25_p2_audio_allowed[0] = 1;
    g_state.p25_p2_audio_allowed[1] = 1;

    g_state.p25_crypto_state[1] = DSD_P25_CRYPTO_BLOCKED;
    ev = p25_sm_ev_enc(1, 0x84, 0x1234, 1001);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);

    if (ctx.state != P25_SM_TUNED || ctx.slots[1].grant_active != 0 || ctx.slots[1].voice_active != 0) {
        DSD_FPRINTF(stderr, "FAIL: Expected encrypted slot 1 to mute without keeping an active grant\n");
        return 1;
    }

    ev = p25_sm_ev_end(0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (ctx.state != P25_SM_TUNED || p25_sm_hangtime_started_m(&ctx) <= 0.0 || g_return_requests != 0) {
        DSD_FPRINTF(stderr, "FAIL: Expected hang retention after clear slot END with encrypted slot muted, got %s\n",
                    p25_sm_state_name(ctx.state));
        return 1;
    }

    expire_traffic_hang(&ctx);
    if (ctx.state != P25_SM_ON_CC || g_return_requests != 1) {
        DSD_FPRINTF(stderr, "FAIL: Encrypted companion case did not release on hang expiry\n");
        return 1;
    }

    return 0;
}

// Test: P25P2 TDMA - END on a single-slot call closes media and retains the
// carrier for a follow-up transmission.
static int
test_tdma_single_slot_end_retains_carrier(void) {
    reset_test_state();
    g_state.trunk_chan_map[0x1234] = 851500000;
    // Mark this channel as TDMA (P25P2)
    g_state.p25_chan_tdma_explicit[1] = 2; // iden=1, explicit TDMA hint

    p25_sm_ctx_t ctx;
    p25_sm_init_ctx(&ctx, &g_opts, &g_state);

    // Grant on TDMA channel
    p25_sm_event_t ev = p25_sm_ev_group_grant(0x1234, 851500000, 1000, 123, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);

    // Should be detected as TDMA
    if (!ctx.vc_is_tdma) {
        DSD_FPRINTF(stderr, "FAIL: Expected vc_is_tdma=1 for TDMA channel\n");
        return 1;
    }

    // PTT on slot 0 ONLY - slot 1 never has any activity
    ev = p25_sm_ev_ptt(0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);

    // Simulate what xcch.c does: enable audio on PTT
    g_state.p25_p2_audio_allowed[0] = 1;

    // Verify slot 1 never had activity
    if (ctx.slots[1].last_active_m != 0.0) {
        DSD_FPRINTF(stderr, "FAIL: Expected slot 1 last_active_m=0 (never active)\n");
        return 1;
    }

    // END arrives while the decoder gate is still open.
    ev = p25_sm_ev_end(0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);

    if (ctx.state != P25_SM_TUNED || p25_sm_hangtime_started_m(&ctx) <= 0.0 || !ctx.slots[0].grant_active
        || g_return_requests != 0) {
        DSD_FPRINTF(stderr, "FAIL: Expected retained carrier after END on single-slot TDMA call, got %s\n",
                    p25_sm_state_name(ctx.state));
        return 1;
    }

    // Verify the SM cleared audio_allowed for slot 0
    if (g_state.p25_p2_audio_allowed[0] != 0) {
        DSD_FPRINTF(stderr, "FAIL: Expected audio_allowed[0]=0 after END, got %d\n", g_state.p25_p2_audio_allowed[0]);
        return 1;
    }

    expire_traffic_hang(&ctx);
    if (ctx.state != P25_SM_ON_CC || g_return_requests != 1) {
        DSD_FPRINTF(stderr, "FAIL: Single-slot hang expiry did not release exactly once\n");
        return 1;
    }

    return 0;
}

// Test: identified MAC_END_PTT events cannot tear down a newer same-slot call,
// and ending one slot preserves an active companion slot.
static int
test_tdma_end_identity_and_order_guards(void) {
    reset_test_state();
    g_state.trunk_chan_map[0x1234] = 851500000;
    g_state.trunk_chan_map[0x1235] = 851500000;
    g_state.p25_chan_tdma_explicit[1] = 2;

    p25_sm_ctx_t ctx;
    p25_sm_init_ctx(&ctx, &g_opts, &g_state);

    p25_sm_event_t ev = p25_sm_ev_group_grant(0x1234, 851500000, 1000, 101, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_group_grant(0x1235, 851500000, 2000, 202, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    decode_clock_step();
    ev = p25_sm_ev_ptt(0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_ptt(1);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    g_state.p25_p2_audio_allowed[0] = 1;
    g_state.p25_p2_audio_allowed[1] = 1;

    decode_clock_step();
    ev = p25_sm_ev_end_call_at(1, 1900, 191, ctx.slots[1].last_active_m + 0.001);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (!ctx.slots[1].voice_active || !ctx.slots[1].grant_active || !g_state.p25_p2_audio_allowed[1]
        || ctx.slots[1].last_end_m != 0.0) {
        DSD_FPRINTF(stderr, "FAIL: Stale identity END cleared the current slot 1 call\n");
        return 1;
    }
    if (!ctx.slots[0].voice_active || !ctx.slots[0].grant_active || !g_state.p25_p2_audio_allowed[0]) {
        DSD_FPRINTF(stderr, "FAIL: Stale slot 1 END changed active companion slot 0\n");
        return 1;
    }

    decode_clock_step();
    ev = p25_sm_ev_end_call_at(1, 2000, 202, ctx.slots[1].last_active_m + 0.001);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (ctx.state != P25_SM_TUNED || ctx.slots[1].voice_active || !ctx.slots[1].grant_active
        || g_state.p25_p2_audio_allowed[1] || ctx.slots[1].last_end_m <= 0.0) {
        DSD_FPRINTF(stderr, "FAIL: Current slot 1 END was not applied cleanly\n");
        return 1;
    }
    if (!ctx.slots[0].voice_active || !ctx.slots[0].grant_active || !g_state.p25_p2_audio_allowed[0]) {
        DSD_FPRINTF(stderr, "FAIL: Slot 1 END changed active companion slot 0\n");
        return 1;
    }

    // A repeated END is a no-op. The synthetic reopened gate makes an
    // accidental second application observable without involving XCCH.
    const double accepted_end_m = ctx.slots[1].last_end_m;
    g_state.p25_p2_audio_allowed[1] = 1;
    decode_clock_step(); // a second application would restamp last_end_m as well
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (!g_state.p25_p2_audio_allowed[1] || fabs(ctx.slots[1].last_end_m - accepted_end_m) > 1.0e-9) {
        DSD_FPRINTF(stderr, "FAIL: Repeated END was applied more than once\n");
        return 1;
    }
    g_state.p25_p2_audio_allowed[1] = 0;

    // A newly observed PTT/ACTIVE boundary opens a fresh epoch even if media
    // policy suppresses voice_active and the TG/source identity is reused.
    decode_clock_step();
    ctx.slots[1].last_start_m = dsd_decode_now_mono_s();
    g_state.p25_p2_audio_allowed[1] = 1;
    decode_clock_step();
    ev = p25_sm_ev_end_call_at(1, 2000, 202, dsd_decode_now_mono_s());
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (g_state.p25_p2_audio_allowed[1] || ctx.slots[1].last_end_m <= accepted_end_m) {
        DSD_FPRINTF(stderr, "FAIL: New same-identity epoch END was mistaken for a repeat\n");
        return 1;
    }

    // Even a matching END identity is stale when its captured observation
    // predates a newly accepted slot assignment.
    ctx.slots[1].grant_active = 1;
    ctx.slots[1].target_id = 3000;
    ctx.slots[1].ota_tg = 3000;
    ctx.slots[1].src = 303;
    ctx.slots[1].is_group = 1;
    ctx.slots[1].last_grant_m = ctx.slots[1].last_end_m + 1.0;
    const double before_new_grant = ctx.slots[1].last_grant_m - 0.001;
    ev = p25_sm_ev_end_call_at(1, 3000, 303, before_new_grant);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (!ctx.slots[1].grant_active) {
        DSD_FPRINTF(stderr, "FAIL: END observed before a newer grant cleared that grant\n");
        return 1;
    }

    return 0;
}

// Test: only two matching FACCH END_PTT indications can authoritatively
// release a fully inactive TDMA carrier. SACCH/general END and intervening
// activity do not satisfy the heuristic.
static int
test_tdma_facch_double_end_release(void) {
    reset_test_state();
    g_state.trunk_chan_map[0x1234] = 851500000;
    g_state.p25_chan_tdma_explicit[1] = 2;

    p25_sm_ctx_t ctx;
    p25_sm_init_ctx(&ctx, &g_opts, &g_state);
    p25_sm_event_t ev = p25_sm_ev_group_grant(0x1234, 851500000, 1000, 123, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_ptt_call(0, 1000, 0, 123, 1, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);

    double first_m = dsd_decode_now_mono_s() + 0.01;
    ev = p25_sm_ev_facch_end_call_at(0, 1000, 123, first_m);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (ctx.state != P25_SM_TUNED || g_return_requests != 0) {
        DSD_FPRINTF(stderr, "FAIL: First FACCH END released the carrier\n");
        return 1;
    }

    ev = p25_sm_ev_facch_end_call_at(0, 1000, 123, first_m + 0.5);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (ctx.state != P25_SM_ON_CC || g_return_requests != 1) {
        DSD_FPRINTF(stderr, "FAIL: Matching FACCH END pair did not release exactly once\n");
        return 1;
    }

    reset_test_state();
    g_state.trunk_chan_map[0x1234] = 851500000;
    g_state.p25_chan_tdma_explicit[1] = 2;
    p25_sm_init_ctx(&ctx, &g_opts, &g_state);
    ev = p25_sm_ev_group_grant(0x1234, 851500000, 1000, 123, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_ptt_call(0, 1000, 0, 123, 1, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    first_m = dsd_decode_now_mono_s() + 0.01;
    ev = p25_sm_ev_end_call_at(0, 1000, 123, first_m);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (ctx.state != P25_SM_TUNED || g_return_requests != 0) {
        DSD_FPRINTF(stderr, "FAIL: Repeated non-FACCH END released the carrier\n");
        return 1;
    }

    ev = p25_sm_ev_ptt_call(0, 1000, 0, 123, 1, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    first_m += 0.2;
    ev = p25_sm_ev_facch_end_call_at(0, 1000, 123, first_m);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_ptt_call(0, 1000, 0, 123, 1, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_facch_end_call_at(0, 1000, 123, first_m + 0.5);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (ctx.state != P25_SM_TUNED || g_return_requests != 0) {
        DSD_FPRINTF(stderr, "FAIL: Intervening activity did not reset FACCH END qualification\n");
        return 1;
    }

    reset_test_state();
    g_state.trunk_chan_map[0x1234] = 851500000;
    g_state.trunk_chan_map[0x1235] = 851500000;
    g_state.p25_chan_tdma_explicit[1] = 2;
    p25_sm_init_ctx(&ctx, &g_opts, &g_state);
    ev = p25_sm_ev_group_grant(0x1234, 851500000, 1000, 123, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_group_grant(0x1235, 851500000, 2000, 456, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_ptt_call(0, 1000, 0, 123, 1, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_ptt_call(1, 2000, 0, 456, 1, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    first_m = dsd_decode_now_mono_s() + 0.01;
    ev = p25_sm_ev_facch_end_call_at(0, 1000, 123, first_m);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_facch_end_call_at(0, 1000, 123, first_m + 0.5);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (ctx.state != P25_SM_TUNED || !ctx.slots[1].voice_active || g_return_requests != 0) {
        DSD_FPRINTF(stderr, "FAIL: Active companion slot did not block FACCH release\n");
        return 1;
    }

    reset_test_state();
    g_state.trunk_chan_map[0x1234] = 851500000;
    g_state.trunk_chan_map[0x1235] = 851500000;
    g_state.p25_chan_tdma_explicit[1] = 2;
    p25_sm_init_ctx(&ctx, &g_opts, &g_state);
    ev = p25_sm_ev_group_grant(0x1234, 851500000, 1000, 123, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_ptt_call(0, 1000, 0, 123, 1, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    first_m = dsd_decode_now_mono_s();
    ev = p25_sm_ev_facch_end_call_at(0, 1000, 123, first_m);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);

    decode_clock_step();
    ev = p25_sm_ev_group_grant(0x1235, 851500000, 2000, 456, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (!ctx.slots[1].grant_active || ctx.slots[1].last_grant_m <= first_m) {
        DSD_FPRINTF(stderr, "FAIL: Companion grant was not recorded after the first FACCH END\n");
        return 1;
    }
    ev = p25_sm_ev_facch_end_call_at(0, 1000, 123, first_m + 0.5);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (ctx.state != P25_SM_TUNED || !ctx.slots[1].grant_active || ctx.slots[1].target_id != 2000
        || g_return_requests != 0) {
        DSD_FPRINTF(stderr, "FAIL: Repeated FACCH END discarded a newer companion assignment\n");
        return 1;
    }

    reset_test_state();
    g_state.trunk_chan_map[0x1234] = 851500000;
    g_state.trunk_chan_map[0x1235] = 851500000;
    g_state.p25_chan_tdma_explicit[1] = 2;
    p25_sm_init_ctx(&ctx, &g_opts, &g_state);
    ev = p25_sm_ev_group_grant(0x1234, 851500000, 1000, 123, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_group_grant(0x1235, 851500000, 2000, 456, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_ptt_call(0, 1000, 0, 123, 1, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    first_m = dsd_decode_now_mono_s() + 0.01;
    ev = p25_sm_ev_facch_end_call_at(0, 1000, 123, first_m);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_facch_end_call_at(0, 1000, 123, first_m + 0.5);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (ctx.state != P25_SM_TUNED || !ctx.slots[1].grant_active || ctx.slots[1].target_id != 2000
        || g_return_requests != 0) {
        DSD_FPRINTF(stderr, "FAIL: Repeated FACCH END discarded a preexisting pending companion assignment\n");
        return 1;
    }

    return 0;
}

// Regression: MAC_END_PTT frequently names the fixed-network placeholder
// source (0xFFFFFF) instead of the completed talker, while the first END now
// records the talker as the ended source. A placeholder-sourced repeat must
// resolve to that recorded talker and still qualify the double-END fast
// release -- otherwise the carrier lingers until hangtime expires after the
// traffic channel already went quiet.
static int
test_tdma_facch_double_end_release_placeholder_src(void) {
    reset_test_state();
    g_state.trunk_chan_map[0x1234] = 851500000;
    g_state.p25_chan_tdma_explicit[1] = 2;

    p25_sm_ctx_t ctx;
    p25_sm_init_ctx(&ctx, &g_opts, &g_state);
    p25_sm_event_t ev = p25_sm_ev_group_grant(0x1234, 851500000, 1000, 123, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_ptt_call(0, 1000, 0, 123, 1, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);

    const double first_m = dsd_decode_now_mono_s() + 0.01;
    ev = p25_sm_ev_facch_end_call_at(0, 1000, 0xFFFFFF, first_m);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (ctx.state != P25_SM_TUNED || g_return_requests != 0) {
        DSD_FPRINTF(stderr, "FAIL: First placeholder FACCH END released the carrier\n");
        return 1;
    }
    if (ctx.slots[0].last_end_src != 123) {
        DSD_FPRINTF(stderr, "FAIL: Placeholder END did not record the talker as the ended source\n");
        return 1;
    }

    ev = p25_sm_ev_facch_end_call_at(0, 1000, 0xFFFFFF, first_m + 0.5);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (ctx.state != P25_SM_ON_CC || g_return_requests != 1) {
        DSD_FPRINTF(stderr, "FAIL: Placeholder FACCH END pair did not release exactly once\n");
        return 1;
    }

    // A repeat naming a different real talker is fresh evidence, never a
    // qualifying pair.
    reset_test_state();
    g_state.trunk_chan_map[0x1234] = 851500000;
    g_state.p25_chan_tdma_explicit[1] = 2;
    p25_sm_init_ctx(&ctx, &g_opts, &g_state);
    ev = p25_sm_ev_group_grant(0x1234, 851500000, 1000, 123, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_ptt_call(0, 1000, 0, 123, 1, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    const double second_m = dsd_decode_now_mono_s() + 0.01;
    ev = p25_sm_ev_facch_end_call_at(0, 1000, 0xFFFFFF, second_m);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_facch_end_call_at(0, 1000, 456, second_m + 0.5);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (g_return_requests != 0) {
        DSD_FPRINTF(stderr, "FAIL: Different-talker FACCH END qualified the fast release\n");
        return 1;
    }

    return 0;
}

static int
test_inband_target_change_rechecks_policy(void) {
    reset_test_state();
    g_opts.trunk_use_allow_list = 1;
    g_state.trunk_chan_map[0x1234] = 851500000;
    g_state.p25_chan_tdma_explicit[1] = 2;
    if (seed_exact(1000, "A", "ALLOW") != 0) {
        DSD_FPRINTF(stderr, "FAIL: Could not seed in-band policy case\n");
        return 1;
    }

    p25_sm_ctx_t ctx;
    p25_sm_init_ctx(&ctx, &g_opts, &g_state);
    p25_sm_event_t ev = p25_sm_ev_group_grant(0x1234, 851500000, 1000, 123, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_ptt_call(0, 1000, 0, 123, 1, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (ctx.state != P25_SM_TUNED || ctx.tune_count != 1 || !ctx.slots[0].voice_active) {
        DSD_FPRINTF(stderr, "FAIL: Allowed in-band policy case did not begin\n");
        return 1;
    }

    ev = p25_sm_ev_ptt_call(0, 1001, 0, 124, 1, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (ctx.state != P25_SM_ON_CC || ctx.tune_count != 1 || g_return_requests != 1) {
        DSD_FPRINTF(stderr, "FAIL: Rejected in-band target did not return to CC without retuning\n");
        return 1;
    }
    return 0;
}

static int
test_inband_policy_reject_preserves_tdma_companion(void) {
    reset_test_state();
    g_opts.trunk_use_allow_list = 1;
    g_state.trunk_chan_map[0x1234] = 851500000;
    g_state.trunk_chan_map[0x1235] = 851500000;
    g_state.p25_chan_tdma_explicit[1] = 2;
    if (seed_exact(1000, "A", "ALLOW-LEFT") != 0 || seed_exact(2000, "A", "ALLOW-RIGHT") != 0) {
        DSD_FPRINTF(stderr, "FAIL: Could not seed companion policy case\n");
        return 1;
    }

    p25_sm_ctx_t ctx;
    p25_sm_init_ctx(&ctx, &g_opts, &g_state);
    p25_sm_event_t ev = p25_sm_ev_group_grant(0x1234, 851500000, 1000, 101, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_group_grant(0x1235, 851500000, 2000, 202, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_ptt_call(0, 1000, 0, 101, 1, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_ptt_call(1, 2000, 0, 202, 1, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    g_state.p25_p2_audio_allowed[0] = 1;
    g_state.p25_p2_audio_allowed[1] = 1;

    ev = p25_sm_ev_active_call(0, 1001, 0, 303, 1, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (ctx.state != P25_SM_TUNED || g_return_requests != 0 || ctx.slots[0].grant_active || ctx.slots[0].voice_active
        || g_state.p25_p2_audio_allowed[0] || canonical_slot_is_active(0U)) {
        DSD_FPRINTF(stderr, "FAIL: Rejected slot was not cleared without releasing its TDMA carrier\n");
        return 1;
    }
    if (!ctx.slots[1].grant_active || !ctx.slots[1].voice_active || ctx.slots[1].target_id != 2000
        || ctx.slots[1].src != 202 || !g_state.p25_p2_audio_allowed[1]
        || !canonical_call_is(1U, DSD_CALL_PHASE_ACTIVE, DSD_CALL_KIND_GROUP_VOICE, 2000, 202)) {
        DSD_FPRINTF(stderr, "FAIL: Policy rejection changed the allowed TDMA companion\n");
        return 1;
    }
    return 0;
}

static int
test_inband_policy_reject_releases_after_companion_ended(void) {
    reset_test_state();
    g_opts.trunk_use_allow_list = 1;
    g_state.trunk_chan_map[0x1234] = 851500000;
    g_state.trunk_chan_map[0x1235] = 851500000;
    g_state.p25_chan_tdma_explicit[1] = 2;
    if (seed_exact(1000, "A", "ALLOW-LEFT") != 0 || seed_exact(2000, "A", "ALLOW-RIGHT") != 0) {
        DSD_FPRINTF(stderr, "FAIL: Could not seed ended companion policy case\n");
        return 1;
    }

    p25_sm_ctx_t ctx;
    p25_sm_init_ctx(&ctx, &g_opts, &g_state);
    p25_sm_event_t ev = p25_sm_ev_group_grant(0x1234, 851500000, 1000, 101, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_group_grant(0x1235, 851500000, 2000, 202, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_ptt_call(0, 1000, 0, 101, 1, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_ptt_call(1, 2000, 0, 202, 1, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_end_call_at(1, 2000, 202, dsd_decode_now_mono_s());
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (ctx.state != P25_SM_TUNED || ctx.slots[1].voice_active || !ctx.slots[1].grant_active
        || p25_sm_hangtime_started_m(&ctx) > 0.0) {
        DSD_FPRINTF(stderr, "FAIL: Companion END did not leave the active slot in control of the carrier\n");
        return 1;
    }

    ev = p25_sm_ev_active_call(0, 1001, 0, 303, 1, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (ctx.state != P25_SM_ON_CC || g_return_requests != 1) {
        DSD_FPRINTF(stderr, "FAIL: Ended companion grant left rejected carrier without a release deadline\n");
        return 1;
    }
    return 0;
}

// Test: ENC event on P25P2 keeps allow-list and TG-hold blocks closed even
// when the encrypted call is locally decryptable.
static int
test_tdma_enc_respects_media_policy(void) {
    p25_sm_ctx_t ctx;
    p25_sm_event_t ev;

    // Case 1: Allow-list blocked decryptable call stays muted.
    reset_test_state();
    g_opts.trunk_use_allow_list = 1;
    g_state.trunk_chan_map[0x1234] = 851500000;
    g_state.p25_chan_tdma_explicit[1] = 2;
    if (seed_exact(1000, "A", "KNOWN") != 0) {
        DSD_FPRINTF(stderr, "FAIL: seed_exact allow-list setup failed\n");
        return 1;
    }

    p25_sm_init_ctx(&ctx, &g_opts, &g_state);
    ev = p25_sm_ev_group_grant(0x1234, 851500000, 1001, 123, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_ptt(0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);

    g_state.aes_key_loaded[0] = 1;
    g_state.aes_key_segments[0] = 4U;
    g_state.p25_crypto_state[0] = DSD_P25_CRYPTO_DECRYPTABLE;
    g_state.p25_p2_audio_allowed[0] = 0;

    ev = p25_sm_ev_enc(0, 0x84, 0x1234, 1001);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);

    if (g_state.p25_p2_audio_allowed[0] != 0) {
        DSD_FPRINTF(stderr, "FAIL: ENC reopened allow-list blocked decryptable audio\n");
        return 1;
    }

    // Case 2: Non-matching TG hold keeps decryptable encrypted audio muted.
    reset_test_state();
    g_state.trunk_chan_map[0x1234] = 851500000;
    g_state.p25_chan_tdma_explicit[1] = 2;
    g_state.tg_hold = 2000;

    p25_sm_init_ctx(&ctx, &g_opts, &g_state);
    ev = p25_sm_ev_group_grant(0x1234, 851500000, 2001, 123, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_ptt(0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);

    g_state.aes_key_loaded[0] = 1;
    g_state.aes_key_segments[0] = 4U;
    g_state.p25_crypto_state[0] = DSD_P25_CRYPTO_DECRYPTABLE;
    g_state.p25_p2_audio_allowed[0] = 0;

    ev = p25_sm_ev_enc(0, 0x84, 0x1234, 2001);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);

    if (g_state.p25_p2_audio_allowed[0] != 0) {
        DSD_FPRINTF(stderr, "FAIL: ENC reopened TG-hold blocked decryptable audio\n");
        return 1;
    }

    // Case 3: Allowed decryptable call still opens audio.
    reset_test_state();
    g_opts.trunk_use_allow_list = 1;
    g_state.trunk_chan_map[0x1234] = 851500000;
    g_state.p25_chan_tdma_explicit[1] = 2;
    if (seed_exact(3000, "A", "ALLOW") != 0) {
        DSD_FPRINTF(stderr, "FAIL: seed_exact allowed setup failed\n");
        return 1;
    }

    p25_sm_init_ctx(&ctx, &g_opts, &g_state);
    ev = p25_sm_ev_group_grant(0x1234, 851500000, 3000, 123, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_ptt(0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);

    g_state.aes_key_loaded[0] = 1;
    g_state.aes_key_segments[0] = 4U;
    g_state.p25_crypto_state[0] = DSD_P25_CRYPTO_DECRYPTABLE;
    g_state.p25_p2_audio_allowed[0] = 0;

    ev = p25_sm_ev_enc(0, 0x84, 0x1234, 3000);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);

    if (g_state.p25_p2_audio_allowed[0] != 1) {
        DSD_FPRINTF(stderr, "FAIL: ENC failed to reopen allowed decryptable audio\n");
        return 1;
    }

    return 0;
}

/* D5 enrichment: a call followed while its talker was unknown learns a talker the radio list blocks. The call is kept
   (identity committed, no release, no return to the control channel); the per-frame gates mute it. Phase 1 (FDMA). */
static int
test_enrichment_radio_block_keeps_call_p1(void) {
    reset_test_state();
    g_state.trunk_chan_map[0x1234] = 851500000;
    g_state.synctype = DSD_SYNC_P25P1_POS;
    if (dsd_test_install_radio_policy(&g_state, 303, "B", 0, 0, 0) != 0) {
        DSD_FPRINTF(stderr, "FAIL: Could not install the radio list\n");
        return 1;
    }
    p25_sm_ctx_t ctx;
    p25_sm_init_ctx(&ctx, &g_opts, &g_state);
    p25_sm_event_t ev = p25_sm_ev_group_grant(0x1234, 851500000, 1000, 0, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_active(0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (ctx.state != P25_SM_TUNED || ctx.vc_is_tdma || ctx.tune_count != 1 || !ctx.slots[0].voice_active) {
        DSD_FPRINTF(stderr, "FAIL: Source-less Phase 1 grant was not followed\n");
        return 1;
    }
    ev = p25_sm_ev_active_call(0, 1000, 0, 303, 1, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (ctx.state != P25_SM_TUNED || g_return_requests != 0 || !ctx.slots[0].voice_active || ctx.slots[0].src != 303
        || !canonical_call_is(0U, DSD_CALL_PHASE_ACTIVE, DSD_CALL_KIND_GROUP_VOICE, 1000, 303)) {
        DSD_FPRINTF(stderr, "FAIL: A blocked talker learned mid-call released the Phase 1 call\n");
        return 1;
    }
    int muted = -1;
    int record = -1;
    if (dsd_audio_group_gate_mono(&g_opts, &g_state, 1000, 0, &muted) != 0 || muted != 1
        || dsd_audio_record_policy_gate_slot(&g_opts, &g_state, 0, &record) != 0 || record != 0) {
        DSD_FPRINTF(stderr, "FAIL: The kept Phase 1 call with a blocked talker was not muted (muted=%d record=%d)\n",
                    muted, record);
        return 1;
    }
    // A talkgroup rejection still releases as before.
    if (dsd_tg_policy_set_mode(&g_state, 1000, 1000, "B") != 0) {
        return 1;
    }
    ev = p25_sm_ev_active_call(0, 1000, 0, 304, 1, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (ctx.state != P25_SM_ON_CC || g_return_requests != 1) {
        DSD_FPRINTF(stderr, "FAIL: A talkgroup rejection no longer released the Phase 1 call\n");
        return 1;
    }
    return 0;
}

/* The same on Phase 2: the slot whose talker the radio list blocks keeps its call, the companion slot is unaffected,
   and after a radio-list reload a later identity update naming a radio the new list blocks keeps it too. */
static int
test_enrichment_radio_block_keeps_call_p2(void) {
    reset_test_state();
    g_state.trunk_chan_map[0x1234] = 851500000;
    g_state.trunk_chan_map[0x1235] = 851500000;
    g_state.p25_chan_tdma_explicit[1] = 2;
    if (dsd_test_install_radio_policy(&g_state, 303, "B", 0, 0, 0) != 0) {
        DSD_FPRINTF(stderr, "FAIL: Could not install the radio list\n");
        return 1;
    }
    p25_sm_ctx_t ctx;
    p25_sm_init_ctx(&ctx, &g_opts, &g_state);
    p25_sm_event_t ev = p25_sm_ev_group_grant(0x1234, 851500000, 1000, 0, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_group_grant(0x1235, 851500000, 2000, 202, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_active_call(0, 1000, 0, 0, 1, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_ptt_call(1, 2000, 0, 202, 1, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    g_state.p25_p2_audio_allowed[0] = 1;
    g_state.p25_p2_audio_allowed[1] = 1;
    if (ctx.state != P25_SM_TUNED || !ctx.vc_is_tdma || !ctx.slots[0].voice_active || !ctx.slots[1].voice_active) {
        DSD_FPRINTF(stderr, "FAIL: Phase 2 radio enrichment fixture did not follow both slots\n");
        return 1;
    }

    ev = p25_sm_ev_active_call(0, 1000, 0, 303, 1, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (ctx.state != P25_SM_TUNED || g_return_requests != 0 || !ctx.slots[0].grant_active || !ctx.slots[0].voice_active
        || ctx.slots[0].src != 303
        || !canonical_call_is(0U, DSD_CALL_PHASE_ACTIVE, DSD_CALL_KIND_GROUP_VOICE, 1000, 303)) {
        DSD_FPRINTF(stderr, "FAIL: A blocked talker learned mid-call released the Phase 2 slot\n");
        return 1;
    }
    if (dsd_p25p2_decode_audio_allowed(&g_opts, &g_state, 0, 0) != 0) {
        DSD_FPRINTF(stderr, "FAIL: The kept Phase 2 slot with a blocked talker was not muted\n");
        return 1;
    }
    if (!ctx.slots[1].grant_active || !ctx.slots[1].voice_active || ctx.slots[1].src != 202
        || !canonical_call_is(1U, DSD_CALL_PHASE_ACTIVE, DSD_CALL_KIND_GROUP_VOICE, 2000, 202)) {
        DSD_FPRINTF(stderr, "FAIL: A radio block on one slot changed the companion slot\n");
        return 1;
    }

    // A reload: the new list blocks 404, not 303. The next identity update names 404.
    if (dsd_test_install_radio_policy(&g_state, 404, "B", 0, 0, 0) != 0) {
        return 1;
    }
    if (dsd_p25p2_decode_audio_allowed(&g_opts, &g_state, 0, 0) != 1) {
        DSD_FPRINTF(stderr, "FAIL: The reloaded radio list still muted the unblocked talker\n");
        return 1;
    }
    ev = p25_sm_ev_active_call(0, 1000, 0, 404, 1, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (ctx.state != P25_SM_TUNED || g_return_requests != 0 || !ctx.slots[0].voice_active || ctx.slots[0].src != 404
        || !canonical_call_is(0U, DSD_CALL_PHASE_ACTIVE, DSD_CALL_KIND_GROUP_VOICE, 1000, 404)
        || dsd_p25p2_decode_audio_allowed(&g_opts, &g_state, 0, 0) != 0) {
        DSD_FPRINTF(stderr, "FAIL: After a reload, a newly blocked talker released or played the Phase 2 slot\n");
        return 1;
    }
    if (!ctx.slots[1].voice_active || ctx.slots[1].src != 202) {
        DSD_FPRINTF(stderr, "FAIL: The reload changed the companion slot\n");
        return 1;
    }
    return 0;
}

/* D5: a grant naming a blocked radio is not tuned (group and private, either party); one without a source is tuned on
   the talkgroup decision. */
static int
test_grant_naming_blocked_radio_not_tuned(void) {
    for (int kind = 0; kind < 3; kind++) {
        reset_test_state();
        g_opts.trunk_tune_private_calls = 1;
        g_state.trunk_chan_map[0x1234] = 851500000;
        if (dsd_test_install_radio_policy(&g_state, 303, "B", 0, 0, 0) != 0) {
            return 1;
        }
        p25_sm_ctx_t ctx;
        p25_sm_init_ctx(&ctx, &g_opts, &g_state);
        p25_sm_event_t ev = kind == 0   ? p25_sm_ev_group_grant(0x1234, 851500000, 1000, 303, 0)
                            : kind == 1 ? p25_sm_ev_indiv_grant(0x1234, 851500000, 500, 303, 0)
                                        : p25_sm_ev_indiv_grant(0x1234, 851500000, 303, 500, 0);
        p25_sm_event(&ctx, &g_opts, &g_state, &ev);
        if (ctx.state == P25_SM_TUNED || ctx.tune_count != 0) {
            DSD_FPRINTF(stderr, "FAIL: A grant naming a blocked radio was tuned (kind %d)\n", kind);
            return 1;
        }
        ev = kind == 0 ? p25_sm_ev_group_grant(0x1234, 851500000, 1000, 0, 0)
                       : p25_sm_ev_indiv_grant(0x1234, 851500000, 500, 0, 0);
        p25_sm_event(&ctx, &g_opts, &g_state, &ev);
        if (ctx.state != P25_SM_TUNED || ctx.tune_count != 1) {
            DSD_FPRINTF(stderr, "FAIL: A grant without a source was not tuned on the talkgroup decision (kind %d)\n",
                        kind);
            return 1;
        }
    }
    return 0;
}

/* A patched call (supergroup unlisted, its member listed, -W on) is judged on its member, and plays while its talker
   is unknown. A talker the radio list blocks, learned mid-call, keeps the call on the member (never released, never
   judged back on the unlisted supergroup) and mutes it; a grant from that radio for the patch is refused. */
static int
test_patched_call_radio_block(void) {
    reset_test_state();
    g_opts.trunk_use_allow_list = 1;
    g_state.trunk_chan_map[0x1234] = 851500000;
    g_state.synctype = DSD_SYNC_P25P1_POS;
    p25_patch_update(&g_state, 9000, 1, 1);
    p25_patch_add_wgid(&g_state, 9000, 1001);
    if (seed_exact(1001, "A", "MEMBER") != 0 || dsd_test_install_radio_policy(&g_state, 303, "B", 0, 0, 0) != 0) {
        DSD_FPRINTF(stderr, "FAIL: Could not seed the patched radio case\n");
        return 1;
    }
    p25_sm_ctx_t ctx;
    p25_sm_init_ctx(&ctx, &g_opts, &g_state);
    p25_sm_event_t ev = p25_sm_ev_group_grant(0x1234, 851500000, 9000, 0, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_active(0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (ctx.state != P25_SM_TUNED || ctx.tune_count != 1 || !ctx.slots[0].voice_active
        || ctx.slots[0].target_id != 1001) {
        DSD_FPRINTF(stderr, "FAIL: The patch was not followed on its listed member\n");
        return 1;
    }
    int muted = -1;
    if (dsd_audio_group_gate_mono(&g_opts, &g_state, 9000, 0, &muted) != 0 || muted != 0) {
        DSD_FPRINTF(stderr, "FAIL: The patched call was muted before its talker was known\n");
        return 1;
    }
    ev = p25_sm_ev_active_call(0, 9000, 0, 303, 1, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (ctx.state != P25_SM_TUNED || g_return_requests != 0 || !ctx.slots[0].voice_active || ctx.slots[0].src != 303
        || ctx.slots[0].target_id != 1001) {
        DSD_FPRINTF(stderr, "FAIL: A blocked talker on a patched call released it or left its member (target %d)\n",
                    ctx.slots[0].target_id);
        return 1;
    }
    muted = -1;
    if (dsd_audio_group_gate_mono(&g_opts, &g_state, 9000, 0, &muted) != 0 || muted != 1) {
        DSD_FPRINTF(stderr, "FAIL: The kept patched call with a blocked talker was not muted\n");
        return 1;
    }

    p25_sm_ctx_t fresh;
    p25_sm_init_ctx(&fresh, &g_opts, &g_state);
    ev = p25_sm_ev_group_grant(0x1234, 851500000, 9000, 303, 0);
    p25_sm_event(&fresh, &g_opts, &g_state, &ev);
    if (fresh.state == P25_SM_TUNED || fresh.tune_count != 0) {
        DSD_FPRINTF(stderr, "FAIL: A patch grant from a blocked radio was tuned\n");
        return 1;
    }
    ev = p25_sm_ev_group_grant(0x1234, 851500000, 9000, 304, 0);
    p25_sm_event(&fresh, &g_opts, &g_state, &ev);
    if (fresh.state != P25_SM_TUNED || fresh.tune_count != 1) {
        DSD_FPRINTF(stderr, "FAIL: A patch grant from another radio was not tuned\n");
        return 1;
    }
    return 0;
}

/* The grant_block line of the SM diagnostic log at @p path, NUL-terminated in @p out (empty when there is none). */
static void
read_grant_block_line(const char* path, char* out, size_t out_size) {
    out[0] = '\0';
    char text[8192];
    FILE* fp = fopen(path, "rb");
    if (!fp) {
        return;
    }
    const size_t n = fread(text, 1, sizeof(text) - 1U, fp);
    (void)fclose(fp);
    text[n] = '\0';
    const char* line = strstr(text, "event=grant_block ");
    if (!line) {
        return;
    }
    const size_t len = strcspn(line, "\n");
    DSD_SNPRINTF(out, out_size, "%.*s", (int)(len < out_size ? len : out_size - 1U), line);
}

/* A clear grant for an encryption-locked patch supergroup plans the lockout release (a reprobe) and judges the
   supergroup as the release leaves it: its talkgroup part is admitted again, so it stays the decision ahead of its
   equally ranked member, and the grant's blocked radio refuses it (the planned release never lifts a radio block). The
   refused grant spends nothing: the ledger keeps its entry. A grant from another radio tunes as a reprobe. */
static int
test_planned_release_keeps_supergroup_under_radio_block(void) {
    reset_test_state();
    g_opts.trunk_tune_enc_calls = 0;
    g_state.trunk_chan_map[0x1234] = 851500000;
    g_state.synctype = DSD_SYNC_P25P1_POS;
    p25_patch_update(&g_state, 9000, 1, 1);
    p25_patch_add_wgid(&g_state, 9000, 1001);
    if (dsd_test_install_radio_policy(&g_state, 303, "B", 0, 0, 0) != 0
        || dsd_enc_lockout_note(&g_state, 9000, 1, 0x84, 0x1234) != 1) {
        DSD_FPRINTF(stderr, "FAIL: Could not seed the planned release case\n");
        return 1;
    }
    char path[DSD_TEST_PATH_MAX];
    const int fd = dsd_test_mkstemp(path, sizeof path, "dsdneo_p25_planned_release");
    if (fd < 0) {
        DSD_FPRINTF(stderr, "FAIL: Could not create the SM log\n");
        return 1;
    }
    (void)dsd_close(fd);
    DSD_SNPRINTF(g_opts.p25_sm_log_file, sizeof g_opts.p25_sm_log_file, "%s", path);

    p25_sm_ctx_t ctx;
    p25_sm_init_ctx(&ctx, &g_opts, &g_state);
    p25_sm_event_t ev = p25_sm_ev_group_grant(0x1234, 851500000, 9000, 303, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    dsd_p25_sm_log_close(&g_opts);
    g_opts.p25_sm_log_file[0] = '\0';
    char line[1024];
    read_grant_block_line(path, line, sizeof line);
    (void)remove(path);
    if (ctx.state == P25_SM_TUNED || ctx.tune_count != 0 || !encrypted_call_cache_has(9000, 1)) {
        DSD_FPRINTF(stderr, "FAIL: A reprobe grant from a blocked radio was tuned or spent the lockout entry\n");
        return 1;
    }
    if (strstr(line, "reason=grant-blocked-radio ") == NULL || strstr(line, " policy_tg=9000 ") == NULL) {
        DSD_FPRINTF(stderr, "FAIL: The refused reprobe was not judged on its released supergroup: \"%s\"\n", line);
        return 1;
    }

    ev = p25_sm_ev_group_grant(0x1234, 851500000, 9000, 304, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (ctx.state != P25_SM_TUNED || ctx.tune_count != 1 || encrypted_call_cache_has(9000, 1)
        || !ctx.slots[0].enc_lockout_reprobe) {
        DSD_FPRINTF(stderr, "FAIL: A reprobe grant from another radio was not followed as a reprobe\n");
        return 1;
    }
    return 0;
}

/* Issue #1041: a grant whose source field holds a special address ($FFFFFC-$FFFFFF) names no radio. A radio row
   covering those numbers judges nothing: the grant is tuned on the talkgroup decision (group, private and data), the
   slot and the carrier keep no source, and no affiliation is learned. $FFFFFB, the last assignable unit, stays a radio. */
static int
test_grant_special_source_is_no_radio(void) {
    static const char* const csv = "id,name,mode\n16777211-16777215,Network,B\n";
    for (uint32_t special = 0xFFFFFCU; special <= 0xFFFFFFU; special++) {
        for (int kind = 0; kind < 3; kind++) {
            reset_test_state();
            g_opts.trunk_tune_private_calls = 1;
            g_opts.trunk_tune_data_calls = 1;
            g_state.trunk_chan_map[0x1234] = 851500000;
            if (dsd_test_install_radio_csv(&g_state, csv) != 0) {
                DSD_FPRINTF(stderr, "FAIL: Could not install the radio list\n");
                return 1;
            }
            p25_sm_ctx_t ctx;
            p25_sm_init_ctx(&ctx, &g_opts, &g_state);
            p25_sm_event_t ev = kind == 0   ? p25_sm_ev_group_grant(0x1234, 851500000, 1000, (int)special, 0)
                                : kind == 1 ? p25_sm_ev_indiv_grant(0x1234, 851500000, 500, (int)special, 0)
                                            : p25_sm_ev_indiv_data_grant(0x1234, 851500000, 500, (int)special, 0x10);
            p25_sm_event(&ctx, &g_opts, &g_state, &ev);
            if (ctx.state != P25_SM_TUNED || ctx.tune_count != 1) {
                DSD_FPRINTF(stderr, "FAIL: A grant from special address %06X was judged as a radio (kind %d)\n",
                            special, kind);
                return 1;
            }
            if (ctx.slots[0].src != 0 || ctx.vc_src != 0 || g_state.p25_ga_count != 0) {
                DSD_FPRINTF(stderr, "FAIL: A grant from special address %06X kept it as a source (kind %d)\n", special,
                            kind);
                return 1;
            }
        }
    }
    reset_test_state();
    g_state.trunk_chan_map[0x1234] = 851500000;
    if (dsd_test_install_radio_csv(&g_state, csv) != 0) {
        return 1;
    }
    p25_sm_ctx_t ctx;
    p25_sm_init_ctx(&ctx, &g_opts, &g_state);
    p25_sm_event_t ev = p25_sm_ev_group_grant(0x1234, 851500000, 1000, 0xFFFFFB, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (ctx.state == P25_SM_TUNED || ctx.tune_count != 0) {
        DSD_FPRINTF(stderr, "FAIL: A grant from the last assignable unit escaped its radio row\n");
        return 1;
    }
    return 0;
}

/* Issue #1041: only a group grant teaches the RID/talkgroup table. A private grant's destination is a radio, and was
   recorded truncated to 16 bits as the caller's talkgroup. */
static int
test_private_grant_learns_no_affiliation(void) {
    reset_test_state();
    g_opts.trunk_tune_private_calls = 1;
    g_state.trunk_chan_map[0x1234] = 851500000;
    p25_sm_ctx_t ctx;
    p25_sm_init_ctx(&ctx, &g_opts, &g_state);
    p25_sm_event_t ev = p25_sm_ev_indiv_grant(0x1234, 851500000, 0x012345, 303, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (ctx.state != P25_SM_TUNED || g_state.p25_ga_count != 0) {
        DSD_FPRINTF(stderr, "FAIL: A private grant was learned as an affiliation (count %d)\n", g_state.p25_ga_count);
        return 1;
    }
    reset_test_state();
    g_state.trunk_chan_map[0x1234] = 851500000;
    p25_sm_init_ctx(&ctx, &g_opts, &g_state);
    ev = p25_sm_ev_group_grant(0x1234, 851500000, 1000, 303, 0);
    p25_sm_event(&ctx, &g_opts, &g_state, &ev);
    if (g_state.p25_ga_count != 1 || g_state.p25_ga_rid[0] != 303U || g_state.p25_ga_tg[0] != 1000U) {
        DSD_FPRINTF(stderr, "FAIL: A group grant no longer teaches its affiliation\n");
        return 1;
    }
    return 0;
}

/* Issue #1041: the affiliation and registration tables hold radios. A special address never takes an entry, never
   evicts one from a full table, and as a home unit is malformed evidence that leaves an existing owner alone. */
static int
test_tables_refuse_special_addresses(void) {
    reset_test_state();
    for (uint32_t special = 0xFFFFFCU; special <= 0xFFFFFFU; special++) {
        p25_ga_add(&g_state, special, 1000);
        p25_aff_register(&g_state, special);
        p25_aff_register_assigned(&g_state, special, NULL, 0U, 0U);
    }
    if (g_state.p25_ga_count != 0 || g_state.p25_aff_count != 0) {
        DSD_FPRINTF(stderr, "FAIL: A special address entered the affiliation or registration table\n");
        return 1;
    }

    const p25_home_id home = {.wacn = 0xBEE00U, .sys = 0x1A2U, .id = 5000U, .valid = 1U};
    p25_aff_register_assigned(&g_state, 1234U, &home, 0xBEE00U, 0x1A2U);
    uint32_t assigned = 0U;
    if (p25_aff_assigned_for_home(&g_state, &home, 0xBEE00U, 0x1A2U, &assigned) != 1 || assigned != 1234U) {
        DSD_FPRINTF(stderr, "FAIL: The registration fixture did not record its owner\n");
        return 1;
    }
    const p25_home_id special_home = {.wacn = 0xBEE00U, .sys = 0x1A2U, .id = 0xFFFFFDU, .valid = 1U};
    p25_aff_register_assigned(&g_state, 1234U, &special_home, 0xBEE00U, 0x1A2U);
    assigned = 0U;
    if (p25_aff_assigned_for_home(&g_state, &home, 0xBEE00U, 0x1A2U, &assigned) != 1 || assigned != 1234U
        || p25_aff_assigned_for_home(&g_state, &special_home, 0xBEE00U, 0x1A2U, NULL) != 0) {
        DSD_FPRINTF(stderr, "FAIL: A special home unit changed the owner of a registered address\n");
        return 1;
    }

    reset_test_state();
    for (uint32_t i = 0U; i < P25_AFF_MAX; i++) {
        p25_aff_register(&g_state, 100U + i);
    }
    p25_aff_register(&g_state, 0xFFFFFDU);
    p25_aff_register_assigned(&g_state, 0xFFFFFEU, NULL, 0U, 0U);
    for (uint32_t i = 0U; i < P25_AFF_MAX; i++) {
        if (g_state.p25_aff_rid[i] == 0xFFFFFDU || g_state.p25_aff_rid[i] == 0xFFFFFEU
            || g_state.p25_aff_rid[i] == 0U) {
            DSD_FPRINTF(stderr, "FAIL: A special address evicted a radio from the full registration table\n");
            return 1;
        }
    }
    return 0;
}

/* Issue #1041: a repeat that names another call (an FDMA carrier's private call 303->500, then a group update for TG 500
   on the same carrier, matched on the numeric target alone) leaves out a source: the group call has none, never the
   private call's talker. */
static int
test_repeat_naming_another_call_drops_the_talker(void) {
    reset_test_state();
    g_opts.trunk_tune_private_calls = 1;
    g_state.trunk_chan_map[0x1234] = 851500000;
    p25_sm_ctx_t* ctx = p25_sm_get_ctx();
    p25_sm_init_ctx(ctx, &g_opts, &g_state);
    p25_sm_event_t ev = p25_sm_ev_indiv_grant(0x1234, 851500000, 500, 303, 0);
    ev.identity_checked = P25_SM_IDENTITY_CHECKED_ALL;
    p25_sm_event(ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_active(0);
    p25_sm_event(ctx, &g_opts, &g_state, &ev);
    if (ctx->state != P25_SM_TUNED || ctx->slots[0].src != 303
        || !canonical_call_is(0U, DSD_CALL_PHASE_ACTIVE, DSD_CALL_KIND_PRIVATE_VOICE, 500, 303)) {
        DSD_FPRINTF(stderr, "FAIL: The private call fixture was not followed\n");
        return 1;
    }
    ev = p25_sm_ev_group_grant_update(0x1234, 851500000, 500, 0, 0);
    ev.identity_checked = P25_SM_IDENTITY_CHECKED_ALL;
    p25_sm_event(ctx, &g_opts, &g_state, &ev);
    if (ctx->state != P25_SM_TUNED || !ctx->slots[0].is_group) {
        DSD_FPRINTF(stderr, "FAIL: The group update on the private call's carrier was not taken as a repeat\n");
        return 1;
    }
    if (ctx->slots[0].src != 0 || ctx->slots[0].checked_src != 0U || ctx->vc_src != 0
        || !canonical_call_is(0U, DSD_CALL_PHASE_ACTIVE, DSD_CALL_KIND_GROUP_VOICE, 500, 0)) {
        DSD_FPRINTF(stderr, "FAIL: The group call kept the private call's talker (slot src %d)\n", ctx->slots[0].src);
        return 1;
    }
    return 0;
}

/* Issue #1041: a Phase 2 MAC_ACTIVE on voice slot 0 carrying an abbreviated Unit to Unit Voice Channel User (clear)
   from @p src to @p target, with a valid CRC-12, through the real XCCH decoder: FACCH on slot 0, or the SACCH that
   speaks for it. */
static void send_mac_active(int facch, const uint8_t mac[21]);

static void
send_mac_active_private_voice_user(int facch, uint32_t target, uint32_t src) {
    const uint8_t mac[21] = {0x80,
                             0x02,
                             0x00,
                             (uint8_t)(target >> 16),
                             (uint8_t)(target >> 8),
                             (uint8_t)target,
                             (uint8_t)(src >> 16),
                             (uint8_t)(src >> 8),
                             (uint8_t)src};
    send_mac_active(facch, mac);
}

/* The same carrying a Telephone Interconnect Voice Channel User (clear, timer 12.5 s) naming @p target: no source. */
static void
send_mac_active_telephone_voice_user(int facch, uint32_t target) {
    const uint8_t mac[21] = {0x80,           0x03, 0x00, 0x00, 0x7D, (uint8_t)(target >> 16), (uint8_t)(target >> 8),
                             (uint8_t)target};
    send_mac_active(facch, mac);
}

static void
send_mac_active(int facch, const uint8_t mac[21]) {
    const int data_bits = facch ? 144 : 168;
    int payload[180] = {0};
    for (int i = 0; i < data_bits; i++) {
        payload[i] = (mac[i / 8] >> (7 - (i % 8))) & 1;
    }
    for (int crc = 0; crc < 4096; crc++) {
        for (int i = 0; i < 12; i++) {
            payload[data_bits + i] = (crc >> (11 - i)) & 1;
        }
        if (crc12_xb_bridge(payload, data_bits) == 0) {
            break;
        }
    }
    if (facch) {
        g_state.currentslot = 0;
        process_FACCH_MAC_PDU(&g_opts, &g_state, payload);
    } else {
        g_state.currentslot = 1; // A SACCH carries the other slot's signalling: it speaks for voice slot 0.
        process_SACCH_MAC_PDU(&g_opts, &g_state, payload);
        g_state.currentslot = 0;
    }
}

/* A followed Phase 2 private call to 500 on slot 0 whose grant named no source, its voice already started with the
   assignment's service options. */
static int
start_private_tdma_call_without_source(void) {
    reset_test_state();
    g_opts.trunk_tune_private_calls = 1;
    g_state.trunk_chan_map[0x1234] = 851500000;
    g_state.p25_chan_tdma_explicit[1] = 2;
    g_state.synctype = g_state.lastsynctype = DSD_SYNC_P25P2_POS;
    p25_sm_ctx_t* ctx = p25_sm_get_ctx();
    p25_sm_init_ctx(ctx, &g_opts, &g_state);
    p25_sm_event_t ev = p25_sm_ev_indiv_grant(0x1234, 851500000, 500, 0, 0x00);
    ev.identity_checked = P25_SM_IDENTITY_CHECKED_ALL;
    p25_sm_event(ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_active(0);
    p25_sm_event(ctx, &g_opts, &g_state, &ev);
    return ctx->state == P25_SM_TUNED && ctx->vc_is_tdma && ctx->slots[0].voice_active && ctx->slots[0].src == 0
           && ctx->slots[0].svc_bits == 0x00;
}

/* Issue #1041: a MAC_ACTIVE that names a talker the private call's assignment was not judged with rechecks policy, on
   FACCH and on SACCH, though the voice-user pass already moved the talker onto the slot. A party the group list blocks
   releases the slot, as Phase 1 does; a radio row alone keeps the call (muted), judged once: a repeat changes nothing,
   and grant timing is untouched. */
static int
test_mac_active_named_talker_is_rechecked(void) {
    for (int facch = 0; facch <= 1; facch++) {
        if (!start_private_tdma_call_without_source() || seed_exact(4242, "B", "BLOCKED") != 0) {
            DSD_FPRINTF(stderr, "FAIL: The Phase 2 private call fixture was not followed (facch %d)\n", facch);
            return 1;
        }
        send_mac_active_private_voice_user(facch, 500, 4242);
        p25_sm_ctx_t* ctx = p25_sm_get_ctx();
        if (ctx->slots[0].grant_active || g_return_requests == 0) {
            DSD_FPRINTF(stderr, "FAIL: A MAC_ACTIVE naming a blocked party kept the private call (facch %d)\n", facch);
            return 1;
        }

        if (!start_private_tdma_call_without_source()
            || dsd_test_install_radio_policy(&g_state, 4242, "B", 0, 0, 0) != 0) {
            return 1;
        }
        const double grant_m = ctx->slots[0].last_grant_m;
        const uint32_t grant_seq = ctx->slots[0].grant_seq;
        const int crypto_before = g_state.p25_crypto_state[0];
        send_mac_active_private_voice_user(facch, 500, 4242);
        if (ctx->state != P25_SM_TUNED || !ctx->slots[0].grant_active || g_return_requests != 0
            || ctx->slots[0].src != 4242 || ctx->slots[0].judged_src != 4242U || ctx->vc_src != 4242
            || ctx->vc_tg != 500) {
            DSD_FPRINTF(stderr, "FAIL: A radio-row-only party released the call or was not judged (facch %d)\n", facch);
            return 1;
        }
        if (dsd_p25p2_decode_audio_allowed(&g_opts, &g_state, 0, 0) != 0) {
            DSD_FPRINTF(stderr, "FAIL: The kept call with a blocked radio was not muted (facch %d)\n", facch);
            return 1;
        }
        if (fabs(ctx->slots[0].last_grant_m - grant_m) > 1e-9 || ctx->slots[0].grant_seq != grant_seq
            || g_state.p25_crypto_state[0] != crypto_before) {
            DSD_FPRINTF(stderr, "FAIL: The source recheck renewed the grant timing or the crypto (facch %d)\n", facch);
            return 1;
        }
        send_mac_active_private_voice_user(facch, 500, 4242);
        if (ctx->state != P25_SM_TUNED || !ctx->slots[0].grant_active || ctx->slots[0].judged_src != 4242U) {
            DSD_FPRINTF(stderr, "FAIL: A repeated MAC_ACTIVE changed the kept call (facch %d)\n", facch);
            return 1;
        }
    }
    return 0;
}

/* Issue #1041: only the voice start's own checked message triggers that recheck. A talker an unchecked note moved onto
   the slot, then named again by an unchecked voice start, leaves the call; the same voice start with its check passed
   releases it. */
static int
test_unchecked_talker_is_not_rechecked(void) {
    if (!start_private_tdma_call_without_source() || seed_exact(4242, "B", "BLOCKED") != 0) {
        DSD_FPRINTF(stderr, "FAIL: The unchecked-talker fixture was not followed\n");
        return 1;
    }
    p25_sm_ctx_t* ctx = p25_sm_get_ctx();
    /* As the voice-user pass does: the call takes the talker, then the slot is told (here without a passed check). */
    dsd_call_snapshot call;
    if (dsd_call_state_get(&g_state, 0U, &call) <= 0) {
        return 1;
    }
    const dsd_call_observation observation = {
        .protocol = call.protocol,
        .slot = 0U,
        .kind = DSD_CALL_KIND_PRIVATE_VOICE,
        .ota_target_id = 500U,
        .policy_target_id = 500U,
        .ota_source_id = 4242U,
    };
    (void)dsd_call_state_observe(&g_state, &observation, DSD_CALL_BOUNDARY_CONTINUE);
    p25_sm_note_call_identity(&g_state, 0, 4242, 500, 0, 0U, 0U);
    p25_sm_event_t ev = p25_sm_ev_active_call(0, 0, 500, 4242, 0, 0x00);
    ev.identity_checked = 0U;
    p25_sm_event(ctx, &g_opts, &g_state, &ev);
    if (ctx->state != P25_SM_TUNED || !ctx->slots[0].grant_active) {
        DSD_FPRINTF(stderr, "FAIL: An unchecked voice start released the call\n");
        return 1;
    }
    ev.identity_checked = P25_SM_IDENTITY_CHECKED_ALL;
    p25_sm_event(ctx, &g_opts, &g_state, &ev);
    if (ctx->slots[0].grant_active || g_return_requests == 0) {
        DSD_FPRINTF(stderr, "FAIL: A checked voice start naming a blocked party kept the call\n");
        return 1;
    }
    return 0;
}

/* Issue #1041: on Phase 2 the telephone voice user's call is another call than the radio's private call to the same
   address: the VPDU pass and the voice start keep them apart, on FACCH and on SACCH, both ways round. */
static int
test_p2_telephone_call_is_not_the_radios(void) {
    for (int facch = 0; facch <= 1; facch++) {
        if (!start_private_tdma_call_without_source()) {
            DSD_FPRINTF(stderr, "FAIL: The Phase 2 telephone fixture was not followed (facch %d)\n", facch);
            return 1;
        }
        send_mac_active_private_voice_user(facch, 500, 4242);
        dsd_call_snapshot call;
        if (dsd_call_state_get(&g_state, 0U, &call) <= 0 || call.ota_source_id != 4242U) {
            DSD_FPRINTF(stderr, "FAIL: The radio's voice user was not published (facch %d)\n", facch);
            return 1;
        }
        const uint64_t radio_epoch = call.epoch;
        send_mac_active_telephone_voice_user(facch, 500);
        if (dsd_call_state_get(&g_state, 0U, &call) <= 0 || call.phase != DSD_CALL_PHASE_ACTIVE
            || call.epoch != radio_epoch + 1U || call.ota_source_id != 0U || call.source_absent != 1U
            || p25_sm_get_ctx()->slots[0].src != 0 || p25_sm_get_ctx()->slots[0].checked_src != 0U) {
            DSD_FPRINTF(stderr, "FAIL: The telephone call kept the radio's call or source (facch %d, src %llu)\n",
                        facch, (unsigned long long)call.ota_source_id);
            return 1;
        }
        const uint64_t telephone_epoch = call.epoch;
        send_mac_active_telephone_voice_user(facch, 500);
        if (dsd_call_state_get(&g_state, 0U, &call) <= 0 || call.epoch != telephone_epoch) {
            DSD_FPRINTF(stderr, "FAIL: A repeated telephone voice user started another call (facch %d)\n", facch);
            return 1;
        }
        send_mac_active_private_voice_user(facch, 500, 4242);
        if (dsd_call_state_get(&g_state, 0U, &call) <= 0 || call.epoch == telephone_epoch
            || call.ota_source_id != 4242U) {
            DSD_FPRINTF(stderr, "FAIL: The radio was merged into the telephone call (facch %d)\n", facch);
            return 1;
        }
        /* The voice start began the radio's call in full: the call has its channel, and the slot is no telephone
           call. */
        if (call.frequency_hz == 0 || call.channel == 0U || p25_sm_get_ctx()->slots[0].source_absent != 0U
            || p25_sm_get_ctx()->slots[0].judged_src != 4242U) {
            DSD_FPRINTF(stderr, "FAIL: The radio after the telephone call was not started in full (facch %d)\n", facch);
            return 1;
        }
    }
    return 0;
}

/* The number of lines of the P25 state machine log at @p path that carry "event=@p event". */
static int
sm_log_count(const char* path, const char* event) {
    static char text[65536];
    DSD_MEMSET(text, 0, sizeof text);
    FILE* f = dsd_fopen_private(path, "rb");
    if (f) {
        const size_t n = fread(text, 1, sizeof text - 1, f);
        text[n] = '\0';
        fclose(f);
    }
    char needle[64];
    DSD_SNPRINTF(needle, sizeof needle, "event=%s ", event);
    int count = 0;
    for (const char* at = strstr(text, needle); at != NULL; at = strstr(at + 1, needle)) {
        count++;
    }
    return count;
}

/* Issue #1041: a talker named on the followed private call is judged once: two identical MAC_ACTIVE voice users give
   one recheck, for a party policy admits and for one only a radio row blocks. */
static int
test_mac_active_named_talker_is_judged_once(void) {
    for (int blocked = 0; blocked <= 1; blocked++) {
        char path[DSD_TEST_PATH_MAX];
        const int fd = dsd_test_mkstemp(path, sizeof path, "dsdneo_p25_recheck_log");
        if (fd < 0 || !start_private_tdma_call_without_source()) {
            DSD_FPRINTF(stderr, "FAIL: The judged-once fixture did not start (blocked %d)\n", blocked);
            return 1;
        }
        (void)dsd_close(fd);
        if (blocked && dsd_test_install_radio_policy(&g_state, 4242, "B", 0, 0, 0) != 0) {
            return 1;
        }
        DSD_SNPRINTF(g_opts.p25_sm_log_file, sizeof g_opts.p25_sm_log_file, "%s", path);
        send_mac_active_private_voice_user(1, 500, 4242);
        send_mac_active_private_voice_user(1, 500, 4242);
        send_mac_active_private_voice_user(0, 500, 4242);
        dsd_p25_sm_log_close(&g_opts);
        g_opts.p25_sm_log_file[0] = '\0';
        const int rechecks = sm_log_count(path, blocked ? "voice_radio_blocked" : "voice_source_recheck");
        (void)remove(path);
        if (rechecks != 1 || p25_sm_get_ctx()->state != P25_SM_TUNED || !p25_sm_get_ctx()->slots[0].grant_active) {
            DSD_FPRINTF(stderr, "FAIL: A named talker was judged %d times (blocked %d)\n", rechecks, blocked);
            return 1;
        }
    }
    return 0;
}

/* Issue #1041: the recheck leaves the call's crypto as it was: an encrypted group call followed under a regroup's
   clear-key override, and one still classifying, keep their classification, ALG ID, key ID and voice when a MAC_ACTIVE
   names the talker. */
static int
test_named_talker_recheck_keeps_crypto(void) {
    for (int clear_override = 0; clear_override <= 1; clear_override++) {
        reset_test_state();
        g_opts.trunk_tune_enc_calls = clear_override ? 0 : 1;
        g_state.trunk_chan_map[0x1234] = 851500000;
        g_state.p25_chan_tdma_explicit[1] = 2;
        g_state.synctype = g_state.lastsynctype = DSD_SYNC_P25P2_POS;
        if (clear_override) {
            p25_patch_update(&g_state, 9000, 1, 1);
            p25_patch_add_wgid(&g_state, 9000, 1001);
            p25_patch_set_kas(&g_state, 9000, 0, 0x84, 1);
        }
        p25_sm_ctx_t* ctx = p25_sm_get_ctx();
        p25_sm_init_ctx(ctx, &g_opts, &g_state);
        p25_sm_event_t ev = p25_sm_ev_group_grant(0x1234, 851500000, 9000, 0, 0x40);
        ev.identity_checked = P25_SM_IDENTITY_CHECKED_ALL;
        p25_sm_event(ctx, &g_opts, &g_state, &ev);
        ev = p25_sm_ev_active(0);
        p25_sm_event(ctx, &g_opts, &g_state, &ev);
        if (ctx->state != P25_SM_TUNED || !ctx->slots[0].voice_active) {
            DSD_FPRINTF(stderr, "FAIL: The encrypted group fixture was not followed (override %d)\n", clear_override);
            return 1;
        }
        dsd_call_snapshot before;
        (void)dsd_call_state_get(&g_state, 0U, &before);
        const int crypto = g_state.p25_crypto_state[0];
        const int override = ctx->slots[0].enc_override_clear;
        const int algid = g_state.payload_algid;
        const int keyid = g_state.payload_keyid;
        if (clear_override ? override != 1 : crypto != DSD_P25_CRYPTO_ENCRYPTED_PENDING) {
            DSD_FPRINTF(stderr, "FAIL: The crypto fixture did not reach its state (override %d, crypto %d)\n", override,
                        crypto);
            return 1;
        }
        const uint8_t mac[21] = {0x80, 0x01, 0x40, 0x23, 0x28, 0x00, 0x01, 0x2F};
        send_mac_active(1, mac);
        dsd_call_snapshot after;
        (void)dsd_call_state_get(&g_state, 0U, &after);
        if (ctx->slots[0].src != 303 || ctx->slots[0].judged_src != 303U || !ctx->slots[0].voice_active
            || g_state.p25_crypto_state[0] != crypto || ctx->slots[0].enc_override_clear != override
            || g_state.payload_algid != algid || g_state.payload_keyid != keyid
            || dsd_call_snapshot_transmission(&after) != dsd_call_snapshot_transmission(&before)) {
            DSD_FPRINTF(stderr, "FAIL: The source recheck changed the call's crypto or voice (override %d)\n",
                        clear_override);
            return 1;
        }
    }
    return 0;
}

/* Issue #1041: with trunking off, a Phase 2 MAC_PTT or MAC_ACTIVE naming a special address publishes a call with no
   source. */
static int
test_p2_conventional_special_source_is_no_radio(void) {
    for (int active = 0; active <= 1; active++) {
        reset_test_state();
        g_opts.trunk_enable = 0;
        g_state.p25_cc_freq = 0;
        g_state.synctype = g_state.lastsynctype = DSD_SYNC_P25P2_POS;
        p25_sm_init_ctx(p25_sm_get_ctx(), &g_opts, &g_state);
        const int accepted = active ? p25_sm_emit_active_call(&g_opts, &g_state, 0, 1000, 0, 0xFFFFFD, 1, 0)
                                    : p25_sm_emit_ptt_call(&g_opts, &g_state, 0, 1000, 0, 0xFFFFFD, 1, 0);
        if (!accepted || !canonical_call_is(0U, DSD_CALL_PHASE_ACTIVE, DSD_CALL_KIND_GROUP_VOICE, 1000, 0)) {
            DSD_FPRINTF(stderr, "FAIL: A conventional Phase 2 %s named a special address as its source\n",
                        active ? "MAC_ACTIVE" : "MAC_PTT");
            return 1;
        }
    }
    return 0;
}

/* Issue #1041: a repeat naming a talker on one TDMA slot moves the carrier's source only when the carrier names that
   slot's call: never a pair neither slot carries. */
static int
test_repeat_keeps_the_carrier_pair(void) {
    reset_test_state();
    g_opts.trunk_tune_private_calls = 1;
    g_state.trunk_chan_map[0x1234] = 851500000;
    g_state.trunk_chan_map[0x1235] = 851500000;
    g_state.p25_chan_tdma_explicit[1] = 2;
    p25_sm_ctx_t* ctx = p25_sm_get_ctx();
    p25_sm_init_ctx(ctx, &g_opts, &g_state);
    p25_sm_event_t ev = p25_sm_ev_indiv_grant(0x1234, 851500000, 500, 0, 0);
    p25_sm_event(ctx, &g_opts, &g_state, &ev);
    ev = p25_sm_ev_group_grant(0x1235, 851500000, 1001, 0, 0);
    p25_sm_event(ctx, &g_opts, &g_state, &ev);
    if (ctx->state != P25_SM_TUNED || ctx->vc_tg != 1001 || ctx->vc_src != 0) {
        DSD_FPRINTF(stderr, "FAIL: The two-slot carrier fixture was not followed (vc %d:%d)\n", ctx->vc_tg,
                    ctx->vc_src);
        return 1;
    }
    ev = p25_sm_ev_indiv_grant_update(0x1234, 851500000, 500, 4242, 0);
    p25_sm_event(ctx, &g_opts, &g_state, &ev);
    if (ctx->slots[0].src != 4242 || ctx->vc_tg != 1001 || ctx->vc_src != 0) {
        DSD_FPRINTF(stderr, "FAIL: A slot-0 repeat gave the carrier the pair %d:%d\n", ctx->vc_tg, ctx->vc_src);
        return 1;
    }
    return 0;
}

/* Issue #1041: a PTT beginning another transmission on the slot after a telephone call (no END decoded) is not the
   telephone call: the radio a voice user names next enriches that transmission instead of starting a third. */
static int
test_new_ptt_after_telephone_call_is_not_one(void) {
    if (!start_private_tdma_call_without_source()) {
        DSD_FPRINTF(stderr, "FAIL: The PTT-after-telephone fixture was not followed\n");
        return 1;
    }
    uint8_t ptt[21] = {0x20, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0x80, 0x00, 0x00, 0, 0, 0, 0, 0};
    send_mac_active(1, ptt);
    send_mac_active_telephone_voice_user(1, 500);
    dsd_call_snapshot call;
    if (dsd_call_state_get(&g_state, 0U, &call) <= 0 || call.source_absent != 1U) {
        DSD_FPRINTF(stderr, "FAIL: The telephone call was not marked\n");
        return 1;
    }
    const uint64_t telephone = call.epoch;
    ptt[13] = 0xFF; // another transmission: its source field names the network ($FFFFFF, no radio)
    ptt[14] = 0xFF;
    ptt[15] = 0xFF;
    send_mac_active(1, ptt);
    if (dsd_call_state_get(&g_state, 0U, &call) <= 0 || call.epoch == telephone || call.source_absent != 0U) {
        DSD_FPRINTF(stderr, "FAIL: A new PTT after the telephone call kept its mark\n");
        return 1;
    }
    const uint64_t next = call.epoch;
    send_mac_active_private_voice_user(1, 500, 4242);
    if (dsd_call_state_get(&g_state, 0U, &call) <= 0 || call.epoch != next || call.ota_source_id != 4242U) {
        DSD_FPRINTF(stderr, "FAIL: The radio after the new PTT did not enrich its transmission\n");
        return 1;
    }
    return 0;
}

int
main(void) {
    int fail = 0;
    install_trunk_tuning_hooks();

    printf("Testing P25 SM (4-state model)...\n");

    fail += test_init_with_cc();
    fail += test_init_without_cc();
    fail += test_grant_to_tuned();
    fail += test_ptt_voice_active();
    fail += test_private_ptt_preserves_grant_identity();
    fail += test_authoritative_group_replaces_private_identity();
    fail += test_inband_zero_source_preserves_grant_identity();
    fail += run_on_test_decode_clock(test_same_identity_ptt_starts_new_epoch_after_missed_end);
    fail += run_on_test_decode_clock(test_raw_ptt_retransmissions_coalesce_history);
    fail += test_raw_ptt_signature_changes_open_epochs();
    fail += test_raw_ptt_boundary_invalidation();
    fail += test_raw_ptt_markers_are_slot_local();
    fail += test_conventional_raw_ptt_retransmissions_coalesce();
    fail += test_conventional_ptt_window_runs_on_the_decode_clock();
    fail += test_conventional_voice_start_encryption_policy();
    fail += test_trunked_late_voice_is_rejected_after_encryption_lockout();
    fail += test_source_less_identity_change_does_not_inherit_rid();
    fail += test_p2_resolved_crypto_survives_pending_active();
    fail += test_pending_crypto_uses_classification_deadline();
    fail += test_p1_hdu_crypto_survives_identity_refinement();
    fail += test_p1_fresh_hdu_survives_missed_terminator();
    fail += test_p1_retained_hdu_waits_for_identity();
    fail += test_p1_retained_hdu_defers_lockout_attribution();
    fail += run_on_test_decode_clock(test_p1_clear_identity_quarantines_conflicting_hdu);
    fail += run_on_test_decode_clock(test_p1_follow_mode_expires_clear_conflict);
    fail += run_on_test_decode_clock(test_p1_follow_mode_does_not_clear_conflict_after_encrypted_lcw);
    fail += test_p1_clear_conflict_restarts_deadline();
    fail += test_p1_grant_hdu_conflict_survives_first_active();
    fail += test_p1_follow_mode_preserves_grant_conflict_deadline();
    fail += run_on_test_decode_clock(test_p1_pending_identity_restarts_crypto_without_hdu);
    fail += test_identified_followup_without_service_restarts_crypto_pending();
    fail += test_missed_end_identity_change_without_service_restarts_crypto_pending();
    fail += test_conventional_end_is_follower_noop();
    fail += test_conventional_ota_end_reasons_are_terminator();
    fail += test_conventional_anonymous_activity_waits_for_identity();
    fail += test_conventional_anonymous_activity_preserves_service_options();
    fail += test_conventional_unknown_service_stays_unconfirmed();
    fail += test_conventional_voice_takes_only_its_own_grant_frequency();
    fail += test_end_clears_voice();
    fail += test_tdma_boundaries_only_hang_after_last_assigned_voice();
    fail += run_on_test_decode_clock(test_tdma_idle_ends_voice_with_newer_grant);
    fail += run_on_test_decode_clock(test_tdma_idle_keeps_grant_its_payload_carries);
    fail += test_anonymous_followup_restarts_crypto_pending();
    fail += test_source_less_duplicate_grant_republishes_crypto();
    fail += test_unassigned_companion_start_is_rejected();
    fail += test_external_cc_tune_hands_off_assignment();
    fail += test_external_cc_tune_pending_waits_for_completion();
    fail += test_state_names();
    fail += test_config_defaults();
    fail += test_singleton();
    fail += test_sacch_slot_mapping();
    fail += test_tdma_partial_end_stays_tuned();
    fail += test_tdma_pending_other_slot_blocks_release();
    fail += test_tdma_enc_lockout_slot_does_not_block_release();
    fail += test_tdma_single_slot_end_retains_carrier();
    fail += run_on_test_decode_clock(test_tdma_end_identity_and_order_guards);
    fail += run_on_test_decode_clock(test_tdma_facch_double_end_release);
    fail += test_tdma_facch_double_end_release_placeholder_src();
    fail += test_tdma_facch_double_end_window_runs_on_the_decode_clock();
    fail += run_on_test_decode_clock(test_tdma_companion_grant_at_its_stop_reading_keeps_the_carrier);
    fail += test_identityless_reentry_mac_end_identities_run_on_the_decode_clock();
    fail += test_inband_target_change_rechecks_policy();
    fail += test_inband_policy_reject_preserves_tdma_companion();
    fail += test_inband_policy_reject_releases_after_companion_ended();
    fail += test_tdma_enc_respects_media_policy();
    fail += test_enrichment_radio_block_keeps_call_p1();
    fail += test_enrichment_radio_block_keeps_call_p2();
    fail += test_grant_naming_blocked_radio_not_tuned();
    fail += test_patched_call_radio_block();
    fail += test_planned_release_keeps_supergroup_under_radio_block();
    fail += test_grant_special_source_is_no_radio();
    fail += test_private_grant_learns_no_affiliation();
    fail += test_tables_refuse_special_addresses();
    fail += test_repeat_naming_another_call_drops_the_talker();
    fail += test_mac_active_named_talker_is_rechecked();
    fail += test_unchecked_talker_is_not_rechecked();
    fail += test_p2_telephone_call_is_not_the_radios();
    fail += test_mac_active_named_talker_is_judged_once();
    fail += test_named_talker_recheck_keeps_crypto();
    fail += test_p2_conventional_special_source_is_no_radio();
    fail += test_repeat_keeps_the_carrier_pair();
    fail += test_new_ptt_after_telephone_call_is_not_one();

    if (fail) {
        printf("FAILED: %d test(s)\n", fail);
    } else {
        printf("PASSED: All P25 SM tests\n");
    }
    dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){0});
    return fail ? 1 : 0;
}
