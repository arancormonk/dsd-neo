// SPDX-License-Identifier: GPL-3.0-or-later
/* Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com> */

/* Real scan coordinator, control-message parser and sync-loss callbacks, with
 * only the tuner replaced. In particular, neither protocol SM is stubbed. */
#include <dsd-neo/app_control/commands.h>
#include <dsd-neo/app_control/frontend_runtime.h>
#include <dsd-neo/app_control/rr_import_apply.h>
#include <dsd-neo/app_control/snapshot.h>
#include <dsd-neo/core/audio.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/dsd_time.h>
#include <dsd-neo/core/frame.h>
#include <dsd-neo/core/init.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/p25p2_playout.h>
#include <dsd-neo/core/receive_types.h>
#include <dsd-neo/core/received_identity.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/core/talkgroup_policy.h>
#include <dsd-neo/engine/frame_processing.h>
#include <dsd-neo/engine/scan_voice_gate.h>
#include <dsd-neo/engine/trunk_scan.h>
#include <dsd-neo/platform/atomic_compat.h>
#include <dsd-neo/platform/threading.h>
#include <dsd-neo/platform/timing.h>
#include <dsd-neo/protocol/dmr/dmr.h>
#include <dsd-neo/protocol/dmr/dmr_t3_channels.h>
#include <dsd-neo/protocol/dmr/dmr_trunk_sm.h>
#include <dsd-neo/protocol/p25/p25_cc_activity.h>
#include <dsd-neo/protocol/p25/p25_sm_watchdog.h>
#include <dsd-neo/protocol/p25/p25_trunk_sm.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/frame_sync_hooks.h>
#include <dsd-neo/runtime/p25_optional_hooks.h>
#include <dsd-neo/runtime/receive_policy.h>
#include <dsd-neo/runtime/rigctl_query_hooks.h>
#include <dsd-neo/runtime/trunk_cc_candidates.h>
#include <dsd-neo/runtime/trunk_scan_hooks.h>
#include <dsd-neo/runtime/trunk_tuning_hooks.h>
#include <dsd-neo/runtime/udp_audio_hooks.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include "../../src/app_control/commands_internal.h"
#include "../../src/app_control/snapshot_internal.h"
#include "../../src/protocol/dmr/dmr_abs_params.h"

#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/state_fwd.h"
#include "dsd-neo/platform/file_compat.h"
#include "dsd-neo/platform/platform.h"
#if DSD_PLATFORM_WIN_NATIVE
#include <direct.h>
#else
#include <unistd.h>
#endif
#include "engine_hooks_install.h"
#include "frame_sync_test_support.h"
#include "test_env.h"
#include "test_support.h"
#include "trunk_scan_internal.h"

void
printFrameInfo(dsd_opts* opts, dsd_state* state) {
    (void)opts;
    (void)state;
}

static dsd_opts g_opts;
static dsd_state g_state;
static char g_dir[DSD_TEST_PATH_MAX];
static char g_targets[DSD_TEST_PATH_MAX];
static char g_targets_2[DSD_TEST_PATH_MAX]; // a second target list (issue #697)
static char g_channels[DSD_TEST_PATH_MAX];
static long g_frequency;
static int g_cc_tunes;
static long g_cc_tune_freq; // the last frequency a CC tune asked for, whatever its result
static int g_returns;
static int g_queries;
static int g_query_failed;
static uint64_t g_request;
static dsd_trunk_tune_result g_result;
static int g_hw_model; // 1: the radio moves only when a tune succeeds (startup-hunt cases, issue #703)

static int
expect(int condition, const char* message) {
    if (!condition) {
        DSD_FPRINTF(stderr, "FAIL: %s\n", message);
        return 1;
    }
    return 0;
}

static long
current_frequency(const dsd_opts* opts) {
    (void)opts;
    ++g_queries;
    return g_query_failed ? 0 : g_frequency;
}

static dsd_trunk_tune_result
cc_tune(dsd_opts* opts, dsd_state* state, long freq, int sps, uint64_t request_id) {
    (void)sps;
    ++g_cc_tunes;
    g_cc_tune_freq = freq;
    g_request = request_id;
    if (dsd_trunk_tune_result_is_ok(g_result)) {
        if (!g_hw_model || g_result == DSD_TRUNK_TUNE_RESULT_OK) {
            g_frequency = freq;
        }
        opts->rtlsdr_center_freq = (uint32_t)freq;
        state->trunk_cc_freq = freq; // The real shared tune helper stages this field.
        dsd_mark_cc_sync(state);
    }
    return g_result;
}

/* What a voice-channel tune returns (g_vc_result, OK unless a case sets it), and the request it was handed. */
static dsd_trunk_tune_result g_vc_result = DSD_TRUNK_TUNE_RESULT_OK;
static uint64_t g_vc_request;

static dsd_trunk_tune_result
vc_tune(dsd_opts* opts, dsd_state* state, long freq, int sps, uint64_t request_id) {
    (void)sps;
    g_vc_request = request_id;
    g_frequency = freq;
    opts->rtlsdr_center_freq = (uint32_t)freq;
    opts->trunk_is_tuned = 1;
    state->trunk_vc_freq[0] = state->trunk_vc_freq[1] = freq;
    return g_vc_result;
}

static dsd_trunk_tune_result
return_to_cc(dsd_opts* opts, dsd_state* state, uint64_t request_id) {
    ++g_returns;
    g_request = request_id;
    if (dsd_trunk_tune_result_is_ok(g_result)) {
        g_frequency = state->p25_cc_freq > 0 ? state->p25_cc_freq : state->trunk_cc_freq;
        opts->rtlsdr_center_freq = (uint32_t)g_frequency;
        opts->trunk_is_tuned = 0;
        state->trunk_vc_freq[0] = state->trunk_vc_freq[1] = 0;
        dsd_mark_cc_sync(state);
    }
    return g_result;
}

static int
write_file(const char* path, const char* content) {
    FILE* fp = dsd_fopen_private(path, "wb");
    if (!fp) {
        return 1;
    }
    const size_t len = strlen(content);
    const int failed = fwrite(content, 1, len, fp) != len;
    return fclose(fp) != 0 || failed;
}

static void
cleanup(void) {
    dsd_engine_trunk_scan_shutdown(&g_opts, &g_state);
    dsd_frame_sync_hooks_set(NULL);
    dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){0});
    dsd_rigctl_query_hooks_set((dsd_rigctl_query_hooks){0});
    dsd_trunk_tuning_requests_reset();
    trunk_scan_test_clear_now();
    freeState(&g_state);
    (void)remove(g_targets);
    if (g_targets_2[0] != '\0') {
        (void)remove(g_targets_2);
        g_targets_2[0] = '\0';
    }
    (void)remove(g_channels);
#if DSD_PLATFORM_WIN_NATIVE
    (void)_rmdir(g_dir);
#else
    (void)rmdir(g_dir);
#endif
}

static int
setup(float hangtime) {
    DSD_MEMSET(&g_opts, 0, sizeof(g_opts));
    DSD_MEMSET(&g_state, 0, sizeof(g_state));
    initOpts(&g_opts);
    initState(&g_state);
    g_opts.verbose = 0;
    g_opts.audio_in_type = AUDIO_IN_NULL;
    g_opts.audio_out_type = 9;
    g_opts.use_rigctl = 1;
    g_opts.trunk_scan_enabled = 1;
    g_opts.trunk_hangtime = hangtime;
    g_cc_tunes = g_returns = g_queries = g_query_failed = 0;
    g_hw_model = 0;
    g_request = 0U;
    g_result = DSD_TRUNK_TUNE_RESULT_OK;
    dsd_trunk_tuning_requests_reset();
    p25_sm_init_ctx(p25_sm_get_ctx(), &g_opts, &g_state);
    dsd_engine_frame_sync_hooks_install();
    dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){
        .tune_to_freq_request = vc_tune, .tune_to_cc_request = cc_tune, .return_to_cc_request = return_to_cc});
    dsd_rigctl_query_hooks_set((dsd_rigctl_query_hooks){.get_current_freq_hz = current_frequency});
    if (!dsd_test_mkdtemp(g_dir, sizeof(g_dir), "dsdneo_dmr_cc")
        || dsd_test_path_join(g_targets, sizeof(g_targets), g_dir, "targets.csv") != 0
        || dsd_test_path_join(g_channels, sizeof(g_channels), g_dir, "channels.csv") != 0
        || write_file(g_channels, "channel,frequency\n1,451000000\n2,452000000\n3,452000000\n4,453000000\n")
        || write_file(g_targets, "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes\n"
                                 "tiii,dmr-trunk,451000000,channels.csv,250,1200,\n"
                                 "p25,p25-trunk,851000000,,250,1200,\n"
                                 "nxdn,nxdn-trunk,454000000,,250,1200,\n")) {
        return 1;
    }
    DSD_SNPRINTF(g_opts.trunk_scan_lists[0].path, sizeof g_opts.trunk_scan_lists[0].path, "%s", g_targets);
    g_opts.trunk_scan_list_count = 1;
    trunk_scan_test_set_now(0.0);
    char error[256] = {0};
    const int rc = dsd_engine_trunk_scan_init(&g_opts, &g_state, error, sizeof(error));
    if (rc != 0) {
        DSD_FPRINTF(stderr, "scan init: %s\n", error);
        return 1;
    }
    return expect(dsd_engine_trunk_scan_control(&g_opts, &g_state, DSD_TRUNK_SCAN_CONTROL_HOLD_TOGGLE) == 1,
                  "hold enabled");
}

static void
aloha(int crc_ok) {
    uint8_t bits[196] = {0};
    uint8_t bytes[24] = {0};
    bytes[0] = 0x80U | 25U; // last block, C_ALOHA
    for (int i = 0; i < 8; ++i) {
        bits[i] = (uint8_t)((bytes[0] >> (7 - i)) & 1);
    }
    g_state.synctype = g_state.lastsynctype = DSD_SYNC_DMR_BS_DATA_POS;
    dmr_cspdu(&g_opts, &g_state, bits, bytes, (uint32_t)crc_ok, 0);
}

static void
expire_acquisition(dmr_sm_ctx_t* ctx) {
    ctx->cc_acquire_start_m = ctx->t_cc_sync_m = dsd_decode_now_mono_s() - ctx->cc_grace_s - 1.0;
    ctx->cc_retry_after_m = 0.0;
    dmr_sm_tick_ctx(ctx, &g_opts, &g_state);
    dmr_sm_tick_ctx(ctx, &g_opts, &g_state);
}

/* A voice sync on a slot whose own voice passed the colour-code gate, as an accepted voice burst leaves it: only that
   holds a followed call (a voice sync alone never does). */
static void
test_accepted_voice_sync(dsd_opts* opts, dsd_state* state, int slot) {
    state->dmr_confidence_voice_open[slot] = 1;
    state->dmr_confidence_voice_m[slot] = dsd_decode_now_mono_s();
    dmr_sm_emit_voice_sync(opts, state, slot);
}

static int
held_call_return(float hangtime) {
    if (setup(hangtime)) {
        cleanup();
        return 1;
    }
    int rc = 0;
    dmr_sm_ctx_t* ctx = dmr_sm_get_ctx();
    p25_sm_ctx_t* p25 = p25_sm_get_ctx();
    ctx->t_cc_sync_m -= ctx->cc_grace_s + 1.0;
    aloha(1);
    dmr_sm_tick_ctx(ctx, &g_opts, &g_state);
    rc |= expect(ctx->state == DMR_SM_ON_CC && ctx->cc_confirmed, "decoded ALOHA keeps DMR on CC");
    rc |= expect(!g_opts.frame_p25p1 && !g_opts.frame_p25p2, "DMR row excludes P25");
    dmr_sm_emit_group_grant_slot(&g_opts, &g_state, 452000000L, 2, 0, 1001, 2001);
    aloha(1);
    rc |= expect(g_state.trunk_cc_freq == 451000000L, "control-like messages on a followed VC cannot replace CC");
    test_accepted_voice_sync(&g_opts, &g_state, 0);
    ctx->slots[0].last_active_m -= 1.0;
    ctx->t_voice_m -= 1.0;
    g_state.is_con_plus = 1;
    dmr_sm_tick_ctx(ctx, &g_opts, &g_state);
    rc |= expect(g_returns == (hangtime == 0.0f ? 1 : 0), "one-second gap distinguishes zero and two-second hangtime");
    if (hangtime > 0.0f) {
        ctx->slots[0].last_active_m -= 2.0;
        ctx->t_voice_m -= 2.0;
    }
    g_state.last_vc_sync_time = time(NULL) - 3;
    g_state.last_vc_sync_time_m = dsd_decode_now_mono_s() - 3.0;
    g_state.p25_last_vc_tune_time_m = dsd_decode_now_mono_s() - 4.0;
    dsd_frame_sync_test_handle_no_sync_timeout(&g_opts, &g_state, 1800);
    rc |= expect(g_returns == 1 && g_frequency == 451000000L, "DMR returned to original control channel");
    rc |= expect(!g_state.is_con_plus, "DMR-owned release clears Con+ follow latch");
    rc |= expect(p25->state == P25_SM_IDLE && !p25->cc_sync_pending && !g_state.p25_sm_force_release,
                 "DMR loss did not start P25 recovery or leave a forced-release latch");
    const int tunes = g_cc_tunes;
    for (int i = 0; i < 3; ++i) {
        ctx->cc_acquire_start_m -= 6.0;
        aloha(1);
        p25_sm_try_tick(&g_opts, &g_state);
        trunk_scan_test_set_now(10.0 + i);
        dsd_engine_trunk_scan_tick(&g_opts, &g_state);
    }
    rc |= expect(g_cc_tunes == tunes && g_state.trunk_cc_freq == 451000000L && g_state.trunk_scan_hold,
                 "held target stays on decoded idle CC");
    (void)dsd_engine_trunk_scan_control(&g_opts, &g_state, DSD_TRUNK_SCAN_CONTROL_HOLD_TOGGLE);
    trunk_scan_test_set_now(20.0);
    dsd_engine_trunk_scan_tick(&g_opts, &g_state);
    trunk_scan_test_set_now(20.26);
    dsd_engine_trunk_scan_tick(&g_opts, &g_state);
    rc |= expect(dsd_engine_trunk_scan_active_p25_ctx() != NULL, "idle dwell rotates after hold release");
    rc |= expect(dsd_trunk_p25_recovery_allowed(&g_opts, &g_state), "P25 target retains its recovery owner");
    cleanup();
    return rc;
}

static int
hunt_and_reacquire(void) {
    if (setup(0.0f)) {
        cleanup();
        return 1;
    }
    int rc = 0;
    dmr_sm_ctx_t* ctx = dmr_sm_get_ctx();
    aloha(1);
    expire_acquisition(ctx);
    rc |= expect(g_frequency == 452000000L && g_state.trunk_cc_freq == 451000000L,
                 "probe moved tuner without replacing CC anchor");
    g_opts.dmr_crc_relaxed_default = 1;
    aloha(0);
    rc |= expect(ctx->cc_acquiring && g_state.trunk_cc_freq == 451000000L,
                 "relaxed heartbeat cannot validate a new candidate");
    expire_acquisition(ctx);
    rc |= expect(g_frequency == 451000000L, "hunt revisits the anchor between alternate probes");
    expire_acquisition(ctx);
    rc |= expect(g_frequency == 453000000L, "hunt skips adjacent duplicate channel frequencies");
    aloha(1);
    rc |= expect(!ctx->cc_acquiring && ctx->cc_confirmed && g_state.trunk_cc_freq == 453000000L,
                 "decoded control channel replaces the old anchor");
    ctx->t_cc_sync_m -= ctx->cc_grace_s + 1.0;
    dmr_sm_tick_ctx(ctx, &g_opts, &g_state);
    rc |= expect(ctx->state == DMR_SM_HUNTING, "expired heartbeat enters recovery");
    aloha(0);
    dmr_sm_tick_ctx(ctx, &g_opts, &g_state);
    rc |= expect(ctx->state == DMR_SM_ON_CC, "relaxed heartbeat retains an established CC");
    (void)dsd_engine_trunk_scan_control(&g_opts, &g_state, DSD_TRUNK_SCAN_CONTROL_ADVANCE);
    (void)dsd_engine_trunk_scan_control(&g_opts, &g_state, DSD_TRUNK_SCAN_CONTROL_ADVANCE);
    rc |= expect(!dsd_trunk_p25_recovery_allowed(&g_opts, &g_state), "NXDN row has no P25 recovery");
    (void)dsd_engine_trunk_scan_control(&g_opts, &g_state, DSD_TRUNK_SCAN_CONTROL_ADVANCE);
    rc |= expect(g_frequency == 453000000L, "revisit starts on learned CC");
    ctx = dmr_sm_get_ctx();
    rc |= expect(ctx->cc_acquiring && ctx->state == DMR_SM_ON_CC && !ctx->vc_freq_hz,
                 "revisit starts fresh acquisition without stale call state");
    cleanup();
    return rc;
}

static int
pending_and_failed_probes(void) {
    if (setup(0.0f)) {
        cleanup();
        return 1;
    }
    int rc = 0;
    dmr_sm_ctx_t* ctx = dmr_sm_get_ctx();
    aloha(1);
    g_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    expire_acquisition(ctx);
    const uint64_t pending = g_request;
    const int count = g_cc_tunes;
    rc |= expect(pending != 0U && ctx->cc_tune_request_id == pending, "probe tracks pending request");
    expire_acquisition(ctx);
    aloha(1);
    dmr_sm_emit_group_grant_slot(&g_opts, &g_state, 453000000L, 4, 0, 1001, 2001);
    rc |= expect(!g_opts.trunk_is_tuned, "grant cannot interrupt an unresolved CC tune");
    rc |= expect(ctx->cc_tune_request_id == pending && g_cc_tunes == count && ctx->cc_acquiring,
                 "pending tune waits within its backend deadline and rejects old-frequency control messages");
    dsd_trunk_tuning_request_publish(pending, DSD_TRUNK_TUNE_RESULT_OK);
    dmr_sm_tick_ctx(ctx, &g_opts, &g_state);
    rc |= expect(ctx->cc_tune_request_id == 0U && g_cc_tunes == count
                     && dsd_decode_now_mono_s() - ctx->cc_acquire_start_m < 1.0,
                 "acquisition grace begins at backend completion");
    aloha(1);
    rc |= expect(g_state.trunk_cc_freq == 452000000L, "completed probe accepts decoded CC");
    g_result = DSD_TRUNK_TUNE_RESULT_DEFERRED;
    expire_acquisition(ctx);
    rc |= expect(g_frequency == 452000000L && g_state.trunk_cc_freq == 452000000L,
                 "deferred probe preserves tuner and anchor");
    const int deferred_count = g_cc_tunes;
    dmr_sm_tick_ctx(ctx, &g_opts, &g_state);
    rc |= expect(g_cc_tunes == deferred_count, "failed/deferred probes are paced");
    g_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    ctx->cc_retry_after_m = 0.0;
    dmr_sm_tick_ctx(ctx, &g_opts, &g_state);
    const uint64_t failed = g_request;
    dsd_trunk_tuning_request_publish(failed, DSD_TRUNK_TUNE_RESULT_FAILED);
    dmr_sm_tick_ctx(ctx, &g_opts, &g_state);
    rc |= expect(ctx->state == DMR_SM_HUNTING && !ctx->cc_tune_request_id && g_state.trunk_cc_freq == 452000000L,
                 "backend failure enters paced recovery without changing anchor");
    g_result = DSD_TRUNK_TUNE_RESULT_OK;
    ctx->cc_retry_after_m = 0.0;
    dmr_sm_tick_ctx(ctx, &g_opts, &g_state);
    rc |= expect(dsd_trunk_tuning_frame_is_current(dsd_trunk_tuning_generation()),
                 "successful replacement clears the failed frame gate");
    cleanup();
    return rc;
}

/* The calls a carrier left behind, as their PI and LC set them: what a DMR tune that leaves the carrier forgets
   (dmr_sm_note_carrier_tune()), and whether their voice is held. */
static void
seed_call_crypto(dsd_state* state) {
    state->payload_algid = 0x21;
    state->payload_algidR = 0x21;
    state->payload_keyid = 5;
    state->payload_mi = 0x1234U;
    state->dmr_so = 0x40;
    state->dmr_enc_class_held[0] = 0U;
    state->dmr_enc_class_held[1] = 0U;
}

static int
call_crypto_kept(const dsd_state* state) {
    return state->payload_algid == 0x21 && state->payload_algidR == 0x21 && state->payload_keyid == 5
           && state->payload_mi == 0x1234U && state->dmr_so == 0x40 && state->dmr_enc_class_held[0] == 0U
           && state->dmr_enc_class_held[1] == 0U;
}

static int
call_crypto_left(const dsd_state* state) {
    return state->payload_algid == 0 && state->payload_algidR == 0 && state->payload_keyid == 0
           && state->payload_mi == 0U && state->dmr_so == 0 && state->dmr_enc_class_held[0] == 1U
           && state->dmr_enc_class_held[1] == 1U;
}

/* A control-channel probe whose tune is still pending has not left the carrier: the calls there keep their ALG, key
   ID, MI and privacy, and their voice is not held, until the tune lands (issue #834). One that fails leaves them as
   they were, so a call whose PI is not repeated still decrypts on the carrier the receiver never left. One that lands
   is judged then, once, before anything the carrier it reached sends is read. */
static int
dmr_probe_judges_its_carrier_once_landed(void) {
    if (setup(0.0f)) {
        cleanup();
        return 1;
    }
    int rc = 0;
    dmr_sm_ctx_t* ctx = dmr_sm_get_ctx();
    aloha(1);
    seed_call_crypto(&g_state);
    g_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    expire_acquisition(ctx);
    const uint64_t first = g_request;
    rc |= expect(first != 0U && ctx->cc_tune_request_id == first, "a probe is pending");
    rc |= expect(call_crypto_kept(&g_state), "a pending probe leaves the calls' decryption alone");
    dsd_trunk_tuning_request_publish(first, DSD_TRUNK_TUNE_RESULT_FAILED);
    dmr_sm_tick_ctx(ctx, &g_opts, &g_state);
    rc |= expect(ctx->state == DMR_SM_HUNTING && ctx->cc_tune_request_id == 0U, "the failed probe is resolved");
    rc |= expect(call_crypto_kept(&g_state), "a probe that failed keeps the calls' decryption");

    /* The next probe, back to the anchor from the frequency the peer last confirmed, lands: the first frame of the
       carrier it reached finds the calls left. */
    dmr_sm_note_receiver_unknown(ctx);
    g_opts.rigctl_sent_freq_hz = 452000000U;
    g_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    ctx->cc_retry_after_m = 0.0;
    dmr_sm_tick_ctx(ctx, &g_opts, &g_state);
    const uint64_t second = g_request;
    rc |= expect(second != first && ctx->cc_tune_request_id == second && g_cc_tune_freq == 451000000L,
                 "a second probe, to the anchor, is pending");
    rc |= expect(call_crypto_kept(&g_state), "the second probe leaves the calls' decryption alone while pending");
    dsd_trunk_tuning_request_publish(second, DSD_TRUNK_TUNE_RESULT_OK);
    dmr_sm_resolve_tracked_tune(&g_opts, &g_state); /* the DMR dispatcher, before the frame is read */
    rc |= expect(call_crypto_left(&g_state), "the landed probe forgets the calls' decryption and holds their voice");
    seed_call_crypto(&g_state);
    dmr_sm_tick_ctx(ctx, &g_opts, &g_state);
    rc |= expect(call_crypto_kept(&g_state), "the landed probe is judged once");
    g_result = DSD_TRUNK_TUNE_RESULT_OK;
    cleanup();
    return rc;
}

/* Issue #834: a grant's follow whose tune is still pending (an RTL tune past the controller's wait) has not left the
   carrier yet, and one that then fails never does: the calls there keep their ALG, key ID, MI and privacy, and their
   voice is not held, until the tune lands. One that lands is judged then, before anything the carrier it reached sends
   is read. */
static int
dmr_grant_follow_judges_its_carrier_once_landed(void) {
    int rc = 0;
    for (int lands = 0; lands <= 1; lands++) {
        if (setup(0.0f)) {
            cleanup();
            return 1;
        }
        dmr_sm_ctx_t* ctx = dmr_sm_get_ctx();
        aloha(1);
        dmr_sm_tick_ctx(ctx, &g_opts, &g_state);
        seed_call_crypto(&g_state);
        g_vc_result = DSD_TRUNK_TUNE_RESULT_PENDING;
        g_vc_request = 0U;
        dmr_sm_emit_group_grant_slot(&g_opts, &g_state, 452000000L, 2, 0, 1001, 2001);
        const uint64_t request = g_vc_request;
        rc |= expect(request != 0U && g_opts.trunk_is_tuned, "a grant's follow is pending, under its own request");
        rc |= expect(call_crypto_kept(&g_state), "a pending follow leaves the calls' decryption alone");
        dsd_trunk_tuning_request_publish(request, lands ? DSD_TRUNK_TUNE_RESULT_OK : DSD_TRUNK_TUNE_RESULT_FAILED);
        dmr_sm_resolve_tracked_tune(&g_opts, &g_state); /* the DMR dispatcher, before the frame is read */
        if (lands) {
            rc |= expect(call_crypto_left(&g_state), "the landed follow forgets the calls' decryption and holds");
        } else {
            rc |= expect(call_crypto_kept(&g_state), "a follow that failed keeps the calls' decryption");
        }
        g_vc_result = DSD_TRUNK_TUNE_RESULT_OK;
        cleanup();
    }
    return rc;
}

/* A rigctl probe is judged from the frequency the peer last confirmed (dsd_opts::rigctl_sent_freq_hz) when the machine
   has no attribution of its own (an operator move dropped it): a probe to that frequency does not leave the carrier,
   and keeps its calls' decryption. A probe elsewhere does leave it. */
static int
dmr_rigctl_probe_judged_from_the_confirmed_frequency(void) {
    int rc = 0;
    for (int elsewhere = 0; elsewhere <= 1; elsewhere++) {
        if (setup(0.0f)) {
            cleanup();
            return 1;
        }
        dmr_sm_ctx_t* ctx = dmr_sm_get_ctx();
        aloha(1);
        g_result = DSD_TRUNK_TUNE_RESULT_OK;
        dmr_sm_note_receiver_unknown(ctx);
        seed_call_crypto(&g_state);
        g_opts.rigctl_sent_freq_hz = elsewhere ? 459000000U : 452000000U;
        const int tunes = g_cc_tunes;
        expire_acquisition(ctx);
        if (g_cc_tunes == tunes || g_cc_tune_freq != 452000000L) {
            DSD_FPRINTF(stderr, "rigctl probe: %d tunes, to %ld Hz\n", g_cc_tunes - tunes, g_cc_tune_freq);
            rc |= expect(0, "the hunt probed the mapped frequency");
        } else {
            rc |= expect(elsewhere ? call_crypto_left(&g_state) : call_crypto_kept(&g_state),
                         elsewhere ? "a rigctl probe away from the confirmed frequency leaves the carrier"
                                   : "a rigctl probe to the confirmed frequency keeps the calls' decryption");
        }
        cleanup();
    }
    return rc;
}

/* One hunt probe after the acquisition ran out, answered with @p result: the frequency it asked for (0 for none). */
static long
dmr_probe_once(dmr_sm_ctx_t* ctx, dsd_trunk_tune_result result) {
    g_result = result;
    const int tunes = g_cc_tunes;
    expire_acquisition(ctx);
    return g_cc_tunes == tunes + 1 ? g_cc_tune_freq : 0;
}

/*
 * Issue #666 (B5): a deferred probe schedules no retune and must be retried without advancing state. The hunt walked
 * its channel map (cc_hunt_index) before it tuned and handled a deferral as a refusal, so the deferred row was passed
 * and the next probe went on to the row after it. It now retries the same row; a refusal still passes it.
 */
static int
dmr_deferred_mapped_probe_is_retried(void) {
    if (setup(0.0f)) {
        cleanup();
        return 1;
    }
    dmr_sm_ctx_t* ctx = dmr_sm_get_ctx();
    aloha(1);
    int rc = expect(dmr_probe_once(ctx, DSD_TRUNK_TUNE_RESULT_DEFERRED) == 452000000L, "mapped: the probe asks for B");
    const int index = ctx->cc_hunt_index;
    rc |= expect(g_frequency == 451000000L && g_state.trunk_cc_freq == 451000000L,
                 "mapped: the deferral moves neither tuner nor anchor");
    const long retried = dmr_probe_once(ctx, DSD_TRUNK_TUNE_RESULT_DEFERRED);
    if (retried != 452000000L) {
        DSD_FPRINTF(stderr, "mapped: the next probe asked for %ld Hz (want 452000000 Hz)\n", retried);
    }
    rc |= expect(retried == 452000000L && ctx->cc_hunt_index == index, "mapped: the next probe retries B");
    rc |= expect(dmr_probe_once(ctx, DSD_TRUNK_TUNE_RESULT_FAILED) == 452000000L, "mapped: B refused");
    rc |= expect(dmr_probe_once(ctx, DSD_TRUNK_TUNE_RESULT_OK) == 453000000L && g_frequency == 453000000L,
                 "mapped: a refusal passes B, as before");
    cleanup();
    return rc;
}

/*
 * Issue #666 (review gate, fix 5): a hunt probe is a forward start, as Next is, so it drops the row a refused Previous
 * left to retry on the channel map, whatever its tune does. Kept, it sent the next Previous back from the refused row,
 * past the row it should have retried.
 */
static int
dmr_probe_drops_the_back_retry(void) {
    if (setup(0.0f)) {
        cleanup();
        return 1;
    }
    dmr_sm_ctx_t* ctx = dmr_sm_get_ctx();
    aloha(1);
    dsd_state_lcn_back_retry_note(&g_state, 3);
    int rc = expect(dsd_state_lcn_back_retry_row(&g_state) == 3, "retry: a refused Previous left row 3");
    rc |= expect(dmr_probe_once(ctx, DSD_TRUNK_TUNE_RESULT_FAILED) != 0, "retry: a probe was refused");
    rc |= expect(dsd_state_lcn_back_retry_row(&g_state) == -1, "retry: a refused probe drops it");
    dsd_state_lcn_back_retry_note(&g_state, 3);
    rc |= expect(dmr_probe_once(ctx, DSD_TRUNK_TUNE_RESULT_DEFERRED) != 0, "retry: a probe was deferred");
    rc |= expect(dsd_state_lcn_back_retry_row(&g_state) == -1, "retry: a deferred probe drops it");
    cleanup();
    return rc;
}

/* The same for a site with no channel map, whose hunt walks the current-site control-channel candidates: a deferred
   probe keeps the candidate walk (its index and use count), a refused one passes the candidate. */
static int
dmr_deferred_candidate_probe_is_retried(void) {
    if (setup(0.0f)) {
        cleanup();
        return 1;
    }
    dsd_engine_trunk_scan_shutdown(&g_opts, &g_state);
    g_opts.trunk_scan_enabled = 0;
    g_opts.trunk_enable = 1;
    g_opts.frame_dmr = 1;
    g_state.trunk_cc_freq = 451000000L;
    g_state.lcn_freq_count = 0;
    dmr_sm_ctx_t* ctx = dmr_sm_get_ctx();
    dmr_sm_init_ctx(ctx, &g_opts, &g_state);
    aloha(1);
    g_state.synctype = DSD_SYNC_NONE;
    noCarrier(&g_opts, &g_state);
    int rc = expect(dsd_trunk_dmr_recovery_allowed(&g_opts, &g_state), "candidates: DMR owns the recovery");
    (void)dsd_trunk_cc_candidates_add(&g_state, 455000000L, 0, DSD_TRUNK_CC_CANDIDATE_CURRENT_SITE);
    (void)dsd_trunk_cc_candidates_add(&g_state, 456000000L, 0, DSD_TRUNK_CC_CANDIDATE_CURRENT_SITE);
    const dsd_trunk_cc_candidates* cc = dsd_trunk_cc_candidates_peek(&g_state);
    if (!cc) {
        cleanup();
        return 1;
    }
    rc |= expect(dmr_probe_once(ctx, DSD_TRUNK_TUNE_RESULT_DEFERRED) == 455000000L,
                 "candidates: the probe asks for the first candidate");
    rc |= expect(cc->idx == 0 && cc->used == 0U, "candidates: a deferral keeps the walk");
    const long retried = dmr_probe_once(ctx, DSD_TRUNK_TUNE_RESULT_DEFERRED);
    if (retried != 455000000L) {
        DSD_FPRINTF(stderr, "candidates: the next probe asked for %ld Hz (want 455000000 Hz)\n", retried);
    }
    rc |= expect(retried == 455000000L && cc->idx == 0 && cc->used == 0U,
                 "candidates: the next probe retries the same candidate");
    rc |= expect(dmr_probe_once(ctx, DSD_TRUNK_TUNE_RESULT_FAILED) == 455000000L && cc->idx == 1 && cc->used == 1U,
                 "candidates: a refusal passes it, as before");
    rc |= expect(dmr_probe_once(ctx, DSD_TRUNK_TUNE_RESULT_OK) == 456000000L, "candidates: then the next one");
    cleanup();
    return rc;
}

static void
put_csbk_bits(uint8_t* bits, size_t start, uint32_t value, size_t nbits) {
    for (size_t i = 0; i < nbits; i++) {
        bits[start + i] = (uint8_t)((value >> (nbits - 1U - i)) & 1U);
    }
}

/* A checked C_BCAST Ann_WD_TSCC (TS 102 361-4 §7.2.19.1, Table 7.69): BCAST_CH1/2 @p ch1 / @p ch2 with AW_FLAG1/2
   @p aw1 / @p aw2 (0 add, 1 withdraw). @p abs_chan nonzero sends the MBC form instead, its BC_AP naming CHAN
   @p abs_chan on @p abs_mhz MHz. */
static void
ann_wd_tscc(uint16_t ch1, uint16_t ch2, uint8_t aw1, uint8_t aw2, uint16_t abs_chan, uint16_t abs_mhz) {
    uint8_t bits[256] = {0};
    uint8_t bytes[48] = {0};
    bytes[0] = 0x80U | 40U;
    bits[0] = 1U;
    put_csbk_bits(bits, 2U, 40U, 6U);
    bits[33] = aw1;
    bits[34] = aw2;
    put_csbk_bits(bits, 56U, ch1, 12U);
    put_csbk_bits(bits, 68U, ch2, 12U);
    g_state.synctype = g_state.lastsynctype = DSD_SYNC_DMR_BS_DATA_POS;
    if (abs_chan == 0U) {
        dmr_cspdu(&g_opts, &g_state, bits, bytes, 1, 0);
        return;
    }
    bytes[0] = 40U;
    bits[0] = 0U;
    bits[96] = 1U;
    put_csbk_bits(bits, 98U, 40U, 6U);
    bytes[12] = 0x80U | 40U;
    put_csbk_bits(bits, 118U, abs_chan, 12U);
    put_csbk_bits(bits, 130U, abs_mhz, 10U);
    put_csbk_bits(bits, 153U, abs_mhz, 10U);
    const dmr_cspdu_shape shape = {1U, 1U, 40U, 40U, 1U, 0U, 0U};
    dmr_cspdu_ex(&g_opts, &g_state, bits, bytes, 1, 0, &shape);
}

/* A site with no channel list hunts the TSCCs its Ann_WD_TSCC announces (discussion #900 B5; a radio does the same),
   never one it withdraws: in the logical form only the channel marked add, in the MBC form the one TSCC its BC_AP
   names, which only an announcement teaches the map. The CSBKs arrive after the carrier loss, since noCarrier() empties the candidate list. */
static int
dmr_hunt_takes_announced_not_withdrawn_tscc(void) {
    if (setup(0.0f)) {
        cleanup();
        return 1;
    }
    dsd_engine_trunk_scan_shutdown(&g_opts, &g_state);
    g_opts.trunk_scan_enabled = 0;
    g_opts.trunk_enable = 1;
    g_opts.frame_dmr = 1;
    g_state.trunk_cc_freq = 451000000L;
    g_state.lcn_freq_count = 0;
    g_state.trunk_chan_map[10] = 455000000L;
    g_state.trunk_chan_map[11] = 456000000L;
    dmr_sm_ctx_t* ctx = dmr_sm_get_ctx();
    dmr_sm_init_ctx(ctx, &g_opts, &g_state);
    aloha(1);
    g_state.synctype = DSD_SYNC_NONE;
    noCarrier(&g_opts, &g_state);
    int rc = expect(dsd_trunk_dmr_recovery_allowed(&g_opts, &g_state), "ann_wd: DMR owns the recovery");
    ann_wd_tscc(10U, 11U, 1U, 0U, 0U, 0U);
    ann_wd_tscc(0x0FFFU, 0U, 1U, 0U, 12U, 458U);
    ann_wd_tscc(0x0FFFU, 0U, 0U, 0U, 13U, 457U);
    const dsd_trunk_cc_candidates* cc = dsd_trunk_cc_candidates_peek(&g_state);
    rc |= expect(cc != NULL && cc->count == 2, "ann_wd: two announced TSCCs, the withdrawn ones left out");
    rc |= expect(dmr_probe_once(ctx, DSD_TRUNK_TUNE_RESULT_FAILED) == 456000000L,
                 "ann_wd: the hunt probes the logical channel marked add");
    rc |= expect(dmr_probe_once(ctx, DSD_TRUNK_TUNE_RESULT_FAILED) == 457000000L,
                 "ann_wd: then the absolute TSCC announced");
    rc |= expect(g_state.trunk_chan_map[12] == 0L && g_state.trunk_chan_map[13] == 457000000L,
                 "ann_wd: the absolute TSCC announced is learned, the withdrawn one is not");
    cleanup();
    return rc;
}

static void
cap_plus_status(unsigned int rest, int busy) {
    uint8_t bits[196] = {0};
    uint8_t bytes[24] = {0};
    bytes[0] = 0x3e;
    bytes[1] = 0x10;
    bytes[2] = (uint8_t)(0xc0U | rest); // Single complete status.
    bytes[3] = busy ? 0x80 : 0;         // LSN 1 carries a group call when busy.
    bytes[4] = busy ? 42 : 0;
    for (int i = 0; i < 80; ++i) {
        bits[i] = (uint8_t)((bytes[i / 8] >> (7 - (i % 8))) & 1);
    }
    g_state.synctype = g_state.lastsynctype = DSD_SYNC_DMR_BS_DATA_POS;
    dmr_cspdu(&g_opts, &g_state, bits, bytes, 1, 0);
}

static void
cap_plus_idle(unsigned int rest) {
    cap_plus_status(rest, 0);
}

static int
cap_plus_rest_recovery(void) {
    if (setup(0.0f)) {
        cleanup();
        return 1;
    }
    int rc = 0;
    cap_plus_idle(1U);
    rc |= expect(!g_opts.trunk_is_tuned && dmr_sm_get_ctx()->cc_confirmed,
                 "idle CAP+ status confirms rest channel without claiming a followed call");
    g_state.p25_cc_freq = 451000000L; // A stale generic alias must not override the announcement.
    g_result = DSD_TRUNK_TUNE_RESULT_FAILED;
    cap_plus_idle(2U);
    rc |= expect(g_frequency == 451000000L && g_state.trunk_cc_freq == 451000000L,
                 "failed CAP+ rest move retains the previous anchor");
    g_result = DSD_TRUNK_TUNE_RESULT_OK;
    cap_plus_idle(2U);
    rc |= expect(g_frequency == 452000000L && g_state.trunk_cc_freq == 452000000L
                     && dmr_sm_get_ctx()->cc_probe_freq_hz == g_frequency && dmr_sm_get_ctx()->cc_acquiring,
                 "idle CAP+ rest announcement actually retunes and starts acquisition");
    cap_plus_idle(2U);
    rc |= expect(dmr_sm_get_ctx()->cc_confirmed && !dmr_sm_get_ctx()->cc_acquiring,
                 "received CAP+ rest status completes acquisition");
    trunk_scan_test_set_now(0.5);
    dsd_engine_trunk_scan_tick(&g_opts, &g_state);
    (void)dsd_engine_trunk_scan_control(&g_opts, &g_state, DSD_TRUNK_SCAN_CONTROL_HOLD_TOGGLE);
    trunk_scan_test_set_now(1.0);
    dsd_engine_trunk_scan_tick(&g_opts, &g_state);
    trunk_scan_test_set_now(1.26);
    dsd_engine_trunk_scan_tick(&g_opts, &g_state);
    rc |= expect(dsd_engine_trunk_scan_active_p25_ctx() != NULL, "idle CAP+ allows target rotation");
    cleanup();
    return rc;
}

static int
switch_while_probe_pending(void) {
    if (setup(0.0f)) {
        cleanup();
        return 1;
    }
    aloha(1);
    g_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    expire_acquisition(dmr_sm_get_ctx());
    const uint64_t old_request = g_request;
    g_result = DSD_TRUNK_TUNE_RESULT_OK;
    (void)dsd_engine_trunk_scan_control(&g_opts, &g_state, DSD_TRUNK_SCAN_CONTROL_ADVANCE);
    dsd_trunk_tuning_request_publish(old_request, DSD_TRUNK_TUNE_RESULT_OK);
    (void)dsd_engine_trunk_scan_control(&g_opts, &g_state, DSD_TRUNK_SCAN_CONTROL_ADVANCE);
    (void)dsd_engine_trunk_scan_control(&g_opts, &g_state, DSD_TRUNK_SCAN_CONTROL_ADVANCE);
    dmr_sm_ctx_t* ctx = dmr_sm_get_ctx();
    int rc = expect(g_frequency == 451000000L && ctx->cc_probe_freq_hz == 451000000L && ctx->cc_tune_request_id == 0U
                        && ctx->cc_acquiring,
                    "late completion from a parked target cannot restore its old probe");
    uint8_t bits[196] = {0};
    uint8_t bytes[24] = {0};
    dmr_cspdu(&g_opts, &g_state, bits, bytes, 1, 0);
    rc |= expect(ctx->cc_acquiring && !ctx->cc_confirmed, "arbitrary valid CSBK is not CC acquisition proof");
    g_opts.trunk_enable = 0;
    g_state.trunk_cc_freq = 0;
    aloha(1);
    rc |= expect(g_state.trunk_cc_freq == 451000000L && ctx->cc_acquiring,
                 "monitor mode retains decoded CC attribution without starting recovery");
    cleanup();
    return rc;
}

static int
standalone_recovery(void) {
    if (setup(0.0f)) {
        cleanup();
        return 1;
    }
    dsd_engine_trunk_scan_shutdown(&g_opts, &g_state);
    g_opts.trunk_scan_enabled = 0;
    g_opts.trunk_enable = 1;
    g_opts.frame_dmr = g_opts.frame_p25p1 = g_opts.frame_p25p2 = 1;
    g_state.trunk_cc_freq = 451000000L;
    g_state.trunk_lcn_freq[0] = 451000000L;
    g_state.trunk_lcn_freq[1] = 452000000L;
    g_state.lcn_freq_count = 2;
    DSD_SNPRINTF(g_opts.chan_in_file, sizeof(g_opts.chan_in_file), "%s", g_channels);
    dmr_sm_ctx_t* dmr = dmr_sm_get_ctx();
    dmr_sm_init_ctx(dmr, &g_opts, &g_state);
    aloha(1);
    g_state.synctype = DSD_SYNC_NONE;
    noCarrier(&g_opts, &g_state);
    int rc = expect(dsd_trunk_dmr_recovery_allowed(&g_opts, &g_state), "standalone AUTO retains decoded DMR owner");
    if (dsd_trunk_dmr_recovery_allowed(&g_opts, &g_state)) {
        expire_acquisition(dmr);
    }
    rc |= expect(g_frequency == 452000000L, "standalone AUTO hunts after complete sync loss");

    p25_sm_ctx_t* p25 = p25_sm_get_ctx();
    g_state.p25_cc_freq = 851000000L;
    p25_sm_init_ctx(p25, &g_opts, &g_state);
    p25->state = P25_SM_HUNTING;
    const double old_try = dsd_decode_now_mono_s() - 20.0;
    p25->t_hunt_try_m = old_try;
    const int tunes = g_cc_tunes;
    p25_sm_try_tick(&g_opts, &g_state);
    rc |= expect(fabs(p25->t_hunt_try_m - old_try) < 1e-9 && g_cc_tunes == tunes,
                 "watchdog cannot hunt on a DMR owner even with P25 enabled and stale P25 context");

    g_state.trunk_cc_freq = g_state.p25_cc_freq = g_frequency = 851000000L;
    g_state.trunk_lcn_freq[0] = 851000000L;
    g_state.trunk_lcn_freq[1] = 852000000L;
    g_state.p25_cc_is_tdma = 0;
    g_state.synctype = g_state.lastsynctype = DSD_SYNC_P25P1_POS;
    g_state.p25_cc_freq = 0;
    p25_sm_init_ctx(p25, &g_opts, &g_state);
    g_state.p25_cc_freq = 851000000L;
    p25_sm_note_cc_activity(&g_state); // Actual TSBK/MBT/LCCH production activity boundary.
    p25_sm_try_tick(&g_opts, &g_state);
    rc |= expect(p25->state == P25_SM_ON_CC && dsd_trunk_p25_recovery_allowed(&g_opts, &g_state),
                 "decoded P25 control activity starts standalone recovery before the first voice grant");
    g_opts.scanner_mode = 1;
    rc |= expect(!dsd_trunk_p25_recovery_allowed(&g_opts, &g_state), "conventional scanner excludes P25 recovery");
    g_opts.scanner_mode = 0;
    g_state.p25_last_cc_msg_time_m = old_try;
    p25->t_cc_sync_m = g_state.last_cc_sync_time_m = old_try;
    p25->t_hunt_try_m = old_try;
    g_state.synctype = DSD_SYNC_NONE;
    g_state.lastsynctype = DSD_SYNC_DMR_BS_DATA_POS;
    noCarrier(&g_opts, &g_state);
    rc |= expect(g_state.p25_cc_is_tdma == 0 && dsd_trunk_p25_recovery_allowed(&g_opts, &g_state),
                 "stray non-P25 sync and noCarrier preserve the established P25 owner and format");
    const int before_dmr = g_cc_tunes;
    /* Decoder-side ticks used to bypass the engine ownership gate. Exercise
     * both the transition out of ON_CC and an already-hunting stale context. */
    expire_acquisition(dmr);
    dmr->state = DMR_SM_HUNTING;
    dmr->cc_retry_after_m = 0.0;
    dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
    rc |= expect(g_cc_tunes == before_dmr && g_frequency == 851000000L,
                 "decoder-side DMR ticks cannot retune a P25-owned receiver");
    p25_sm_try_tick(&g_opts, &g_state);
    rc |= expect(p25->t_hunt_try_m > old_try && g_cc_tunes > tunes,
                 "watchdog advances P25 CC recovery after stray sync and noCarrier");
    cleanup();
    return rc;
}

static int
heartbeat_and_single_candidate(void) {
    if (setup(0.0f)) {
        cleanup();
        return 1;
    }
    dmr_sm_ctx_t* ctx = dmr_sm_get_ctx();
    aloha(1);
    int rc = 0;
    const int queries = g_queries;
    g_query_failed = 1;
    ctx->t_cc_sync_m -= ctx->cc_grace_s + 1.0;
    for (int i = 0; i < 30; ++i) {
        dmr_sm_note_cc_heartbeat(&g_opts, &g_state);
    }
    dmr_sm_tick_ctx(ctx, &g_opts, &g_state);
    rc |= expect(g_queries == queries && ctx->state == DMR_SM_ON_CC,
                 "established heartbeats use completed tune attribution without rigctl queries");
    dsd_trunk_tuning_generation_advance();
    ctx->t_cc_sync_m -= ctx->cc_grace_s + 1.0;
    dmr_sm_note_cc_heartbeat(&g_opts, &g_state);
    dmr_sm_tick_ctx(ctx, &g_opts, &g_state);
    rc |= expect(ctx->state == DMR_SM_HUNTING, "heartbeat from a different tune generation cannot retain CC");

    g_query_failed = 0;
    g_state.lcn_freq_count = 1;
    g_state.trunk_cc_freq = 0;
    g_state.p25_cc_freq = 451000000L;
    dmr_sm_begin_cc_acquisition(ctx, &g_opts, &g_state, 451000000L, 0U);
    ctx->cc_acquire_start_m -= 3.0;
    dmr_sm_event(ctx, &g_opts, &g_state, &(dmr_sm_event_t){.type = DMR_SM_EV_CC_SYNC});
    rc |= expect(ctx->cc_acquiring && !ctx->cc_confirmed, "raw CC_SYNC event cannot confirm acquisition");
    dmr_sm_tick_ctx(ctx, &g_opts, &g_state);
    rc |= expect(ctx->state == DMR_SM_HUNTING, "acquisition deadline works without a prior CC sync timestamp");
    const int tunes = g_cc_tunes;
    for (int i = 0; i < 3; ++i) {
        dmr_sm_note_cc_heartbeat(&g_opts, &g_state);
        expire_acquisition(ctx);
    }
    rc |= expect(g_cc_tunes == tunes && ctx->cc_acquiring && !ctx->cc_confirmed,
                 "single-candidate acquisition keeps listening without repeated retunes or false confirmation");
    aloha(1);
    rc |= expect(ctx->cc_confirmed && !ctx->cc_acquiring, "decoded CC evidence completes uninterrupted acquisition");
    cleanup();
    return rc;
}

/* Wait until the watchdog thread's beat is observed, or the fixture's deadline passes. 1 when one was. */
static int
wait_for_watchdog_beat(double deadline_s) {
    while (!p25_sm_watchdog_tick_wanted()) {
        if (dsd_realtime_mono_s() >= deadline_s) {
            DSD_FPRINTF(stderr, "FAIL: no watchdog beat before the fixture deadline\n");
            return 0;
        }
        dsd_sleep_ms(1U);
    }
    return 1;
}

static int
watchdog_ownership_thread(void) {
    if (setup(0.0f)) {
        cleanup();
        return 1;
    }
    dsd_engine_trunk_scan_shutdown(&g_opts, &g_state);
    g_opts.trunk_scan_enabled = 0;
    g_opts.trunk_enable = 1;
    g_opts.frame_dmr = g_opts.frame_p25p1 = g_opts.frame_p25p2 = 1;
    g_state.trunk_cc_freq = g_state.p25_cc_freq = 851000000L;
    g_state.trunk_lcn_freq[0] = 851000000L;
    g_state.trunk_lcn_freq[1] = 852000000L;
    g_state.lcn_freq_count = 2;
    DSD_SNPRINTF(g_opts.chan_in_file, sizeof(g_opts.chan_in_file), "%s", g_channels);
    p25_sm_ctx_t* p25 = p25_sm_get_ctx();
    p25_sm_init_ctx(p25, &g_opts, &g_state);
    p25->state = P25_SM_HUNTING;
    const double old_try = dsd_decode_now_mono_s() - 20.0;
    p25->t_hunt_try_m = old_try;
    dsd_trunk_recovery_note_protocol(&g_state, DSD_TRUNK_RECOVERY_DMR);
    /* One deadline for the fixture, which only ends one that broke: each beat is waited for as it is observed, however
     * late the watchdog thread is scheduled, and serviced at once. */
    const double fixture_deadline_s = dsd_realtime_mono_s() + 60.0;
    p25_sm_watchdog_start(&g_opts, &g_state);
    /* Acquisition changes these hints between the beats; each beat is serviced here, on the decoder thread, and a DMR
     * owner excludes P25 recovery whatever they say: the service lets the beat go and runs no tick. */
    int let_go = 0;
    for (int i = 0; i < 3; ++i) {
        g_state.synctype = (i & 1) ? DSD_SYNC_P25P1_POS : DSD_SYNC_DMR_BS_DATA_POS;
        g_state.lastsynctype = g_state.synctype;
        g_state.p25_cc_is_tdma = i & 1;
        if (!wait_for_watchdog_beat(fixture_deadline_s)) {
            break;
        }
        let_go += p25_sm_watchdog_service(&g_opts, &g_state) == 0;
    }
    p25_sm_watchdog_stop();
    int rc = expect(let_go == 3, "each observed watchdog beat is let go on the decoder thread under a DMR owner");
    rc |=
        expect(fabs(p25->t_hunt_try_m - old_try) < 1e-9, "watchdog-paced ticks exclude DMR despite changing raw hints");
    g_state.synctype = g_state.lastsynctype = DSD_SYNC_NONE;
    g_state.p25_cc_is_tdma = 0;
    dsd_trunk_recovery_note_protocol(&g_state, DSD_TRUNK_RECOVERY_P25);
    p25_sm_watchdog_start(&g_opts, &g_state);
    const int ticks = wait_for_watchdog_beat(fixture_deadline_s) ? p25_sm_watchdog_service(&g_opts, &g_state) : 0;
    p25_sm_watchdog_stop();
    rc |= expect(ticks == 1, "the positive control's observed beat is serviced");
    rc |= expect(p25->t_hunt_try_m > old_try, "watchdog-paced tick positive control drives P25 recovery");
    cleanup();
    return rc;
}

static struct {
    dsd_mutex_t mutex;
    dsd_cond_t condition;
    int pause_flush;
    int entered;
    int resume;
    int skip_started;
    atomic_int skip_finished;
    int skip_waited;
    int skip_stalled;
    int skip_wait_baseline; /* the drain's guard waits before the Skip was queued */
    int flushes;
    int blocked;
    int allowed;
    int failures;
    int audio_blocks;
} g_skip_flush;

static void
skip_audio_sink(const dsd_opts* opts, dsd_state* state, size_t bytes, const void* data) {
    (void)opts;
    (void)state;
    if (bytes > 0 && data) {
        ++g_skip_flush.audio_blocks;
    }
}

static void
skip_watchdog_flush(dsd_opts* opts, dsd_state* state) {
    dsd_mutex_lock(&g_skip_flush.mutex);
    g_skip_flush.entered = 1;
    dsd_cond_broadcast(&g_skip_flush.condition);
    while (g_skip_flush.pause_flush && !g_skip_flush.resume) {
        dsd_cond_wait(&g_skip_flush.condition, &g_skip_flush.mutex);
    }
    dsd_mutex_unlock(&g_skip_flush.mutex);
    int left = -1, right = -1;
    dsd_tg_policy_decision decision;
    g_skip_flush.failures |= dsd_audio_group_gate_dual(opts, state, 1234, 0, 0, 1, &left, &right);
    g_skip_flush.failures |= dsd_tg_policy_evaluate_group_call(opts, state, 1234, 42, 0, 0, &decision);
    const int blocked = (decision.block_reasons & DSD_TG_POLICY_BLOCK_CALL_SKIP) != 0;
    g_skip_flush.failures |= left != blocked || decision.audio_allowed != !blocked;
    ++g_skip_flush.flushes;
    if (blocked) {
        ++g_skip_flush.blocked;
    } else {
        ++g_skip_flush.allowed;
    }
    dsd_p25p2_flush_partial_audio(opts, state);
}

static void
release_barrier(void) {
    dsd_mutex_lock(&g_skip_flush.mutex);
    g_skip_flush.resume = 1;
    dsd_cond_broadcast(&g_skip_flush.condition);
    dsd_mutex_unlock(&g_skip_flush.mutex);
}

static DSD_THREAD_RETURN_TYPE
#if DSD_PLATFORM_WIN_NATIVE
    __stdcall
#endif
    resume_skip_flush(void* opaque) {
    (void)opaque;
    dsd_mutex_lock(&g_skip_flush.mutex);
    while (!g_skip_flush.skip_started) {
        if (dsd_cond_timedwait(&g_skip_flush.condition, &g_skip_flush.mutex, 10000U) != 0) {
            g_skip_flush.skip_stalled = 1; /* a fixture failure: released anyway, so the test fails rather than hangs */
            break;
        }
    }
    dsd_mutex_unlock(&g_skip_flush.mutex);
    /* Until the drain counts the Skip's wait for the guard the tick holds: from then on the drain is blocked on it. */
    const double deadline = dsd_realtime_mono_s() + 10.0;
    while (!g_skip_flush.skip_stalled && dsd_app_command_test_policy_guard_waits() <= g_skip_flush.skip_wait_baseline
           && !atomic_load(&g_skip_flush.skip_finished)) {
        if (dsd_realtime_mono_s() >= deadline) {
            g_skip_flush.skip_stalled = 1;
            break;
        }
        dsd_thread_yield();
    }
    g_skip_flush.skip_waited = !atomic_load(&g_skip_flush.skip_finished);
    release_barrier();
    DSD_THREAD_RETURN;
}

static int
seed_skip_watchdog_call(void) {
    g_opts.trunk_enable = 1;
    g_opts.frame_p25p1 = g_opts.frame_p25p2 = 1;
    g_opts.trunk_tune_group_calls = 1;
    g_opts.floating_point = 0;
    g_opts.pulse_digi_rate_out = 8000;
    g_opts.audio_out = 1;
    g_opts.audio_out_type = 8;
    g_opts.slot1_on = g_opts.slot2_on = 1;
    g_state.synctype = g_state.lastsynctype = DSD_SYNC_P25P2_POS;
    g_state.p25_cc_freq = g_state.trunk_cc_freq = 851000000;
    g_state.p2_wacn = 0xBEE00;
    g_state.p2_sysid = 0x1A2;
    g_state.p2_cc = 0x293;
    g_state.p25_chan_tdma_explicit[1] = 2;
    g_state.trunk_chan_map[0x1234] = 852000000;
    dsd_trunk_recovery_note_protocol(&g_state, DSD_TRUNK_RECOVERY_P25);
    dsd_tg_policy_call_skip_clear(&g_state);
    p25_sm_ctx_t* ctx = p25_sm_get_ctx();
    p25_sm_init_ctx(ctx, &g_opts, &g_state);
    p25_sm_event_t grant = p25_sm_ev_group_grant(0x1234, 852000000, 1234, 42, 0);
    p25_sm_event(ctx, &g_opts, &g_state, &grant);
    int rc =
        expect(p25_sm_emit_active_call(&g_opts, &g_state, 0, 1234, 0, 42, 1, 0), "watchdog fixture voice accepted");
    rc |= expect(ctx->state == P25_SM_TUNED && ctx->vc_is_tdma, "watchdog fixture follows TDMA");
    g_state.p25_p2_audio_allowed[0] = 1;
    /* One admitted frame waits in the P25 Phase 2 playout (issue #651). */
    for (int i = 0; i < 160; ++i) {
        g_state.s_l[i] = 1000;
    }
    g_state.mbe_short_silenced[0] = 0;
    dsd_p25p2_playout_reset(&g_state, -1);
    dsd_p25p2_playout_stage(&g_opts, &g_state, 0, 0, 1U, NULL);
    g_skip_flush.pause_flush = g_skip_flush.entered = g_skip_flush.resume = 0;
    g_skip_flush.skip_started = g_skip_flush.skip_waited = g_skip_flush.skip_stalled = 0;
    g_skip_flush.flushes = g_skip_flush.blocked = g_skip_flush.allowed = g_skip_flush.failures =
        g_skip_flush.audio_blocks = 0;
    atomic_store(&g_skip_flush.skip_finished, 0);
    g_state.ui_msg[0] = '\0';
    return rc;
}

/* The tick a watchdog beat asks for, in flight on a thread of its own: in production the decoder thread runs it
   (p25_sm_watchdog_service()), and commands drained beside one still meet the guard it holds. */
static DSD_THREAD_RETURN_TYPE
#if DSD_PLATFORM_WIN_NATIVE
    __stdcall
#endif
    watchdog_tick_in_flight(void* opaque) {
    (void)opaque;
    p25_sm_try_tick(&g_opts, &g_state);
    DSD_THREAD_RETURN;
}

static int
watchdog_call_skip_phases(void) {
    if (setup(0.0f)) {
        cleanup();
        return 1;
    }
    dsd_engine_trunk_scan_shutdown(&g_opts, &g_state);
    g_opts.trunk_scan_enabled = 0;
    dsd_app_frontend_runtime_start(&g_opts, &g_state);
    dsd_mutex_init(&g_skip_flush.mutex);
    dsd_cond_init(&g_skip_flush.condition);
    atomic_init(&g_skip_flush.skip_finished, 0);
    dsd_p25_optional_hooks_set((dsd_p25_optional_hooks){.p25p2_flush_partial_audio = skip_watchdog_flush});
    dsd_udp_audio_hooks_set((dsd_udp_audio_hooks){.blast = skip_audio_sink});
    int rc = 0;
    for (int phase = 0; phase < 3; ++phase) {
        rc |= seed_skip_watchdog_call();
        if (phase == 1) {
            // A refused manual tune leaves both the call and buffered audio for the watchdog.
            g_result = DSD_TRUNK_TUNE_RESULT_FAILED;
            rc |= expect(dsd_app_command_set_u8(DSD_APP_CMD_SKIP_SLOT, 0) > 0, "watchdog skip queued");
            rc |= expect(dsd_app_drain_cmds(&g_opts, &g_state) == 1, "watchdog skip drained");
            rc |= expect(dsd_tg_policy_call_skip_active(&g_state, 1234, dsd_decode_now_mono_s()),
                         "watchdog skip armed before release");
            rc |= expect(p25_sm_get_ctx()->state == P25_SM_TUNED && dsd_p25p2_playout_level(&g_state, 0) > 0,
                         "refused Skip preserves releasable buffered carrier");
            g_result = DSD_TRUNK_TUNE_RESULT_OK;
        }
        g_skip_flush.pause_flush = phase != 0;
        g_state.p25_sm_force_release = 1;
        /* The frontends' view before the tick: trunking on. */
        dsd_app_telemetry_publish_opts_snapshot(&g_opts);
        dsd_app_telemetry_publish_snapshot(&g_state);
        dsd_thread_t tick;
        const int tick_started = dsd_thread_create(&tick, watchdog_tick_in_flight, NULL) == 0;
        rc |= expect(tick_started, "tick thread started");
        dsd_mutex_lock(&g_skip_flush.mutex);
        while (!g_skip_flush.entered) {
            if (dsd_cond_timedwait(&g_skip_flush.condition, &g_skip_flush.mutex, 2000) != 0) {
                break;
            }
        }
        const int entered = g_skip_flush.entered;
        dsd_mutex_unlock(&g_skip_flush.mutex);
        rc |= expect(entered, "the tick reached partial-audio flush");
        if (phase != 0 && entered) {
            rc |= expect(dsd_app_command_set_i32(DSD_APP_CMD_TRUNK_SET, 0) > 0, "in-flight trunk off queued");
            rc |= expect(dsd_app_drain_cmds(&g_opts, &g_state) == 1 && !g_opts.trunk_enable,
                         "in-flight trunk off applied");
            /* The drain does not wait out the tick that holds the guard: its publication is put off. */
            const dsd_opts* published = dsd_app_get_latest_opts_snapshot();
            rc |= expect(dsd_app_telemetry_opts_snapshot_pending() && dsd_app_telemetry_snapshot_pending() && published
                             && published->trunk_enable == 1,
                         "in-flight trunk off publication put off while the tick holds the guard");
        }
        if (phase == 2 && entered) {
            g_skip_flush.skip_wait_baseline = dsd_app_command_test_policy_guard_waits();
            dsd_thread_t releaser;
            const int started = dsd_thread_create(&releaser, resume_skip_flush, NULL) == 0;
            rc |= expect(started, "flush barrier releaser started");
            rc |= expect(dsd_app_command_set_u8(DSD_APP_CMD_SKIP_SLOT, 0) > 0, "in-flight skip queued");
            dsd_mutex_lock(&g_skip_flush.mutex);
            g_skip_flush.skip_started = 1;
            dsd_cond_broadcast(&g_skip_flush.condition);
            dsd_mutex_unlock(&g_skip_flush.mutex);
            if (!started) {
                release_barrier();
            }
            rc |= expect(dsd_app_drain_cmds(&g_opts, &g_state) == 1, "in-flight skip drained");
            atomic_store(&g_skip_flush.skip_finished, 1);
            if (started) {
                dsd_thread_join(releaser);
                rc |= expect(g_skip_flush.skip_waited && !g_skip_flush.skip_stalled
                                 && dsd_app_command_test_policy_guard_waits() == g_skip_flush.skip_wait_baseline + 1,
                             "Skip waits for admitted tick even after trunking is disabled");
            }
        }
        release_barrier();
        if (tick_started) {
            dsd_thread_join(tick);
        }
        if (phase != 0 && entered) {
            /* The next drain, with nothing queued, is the put-off publication's next opportunity. */
            rc |= expect(dsd_app_drain_cmds(&g_opts, &g_state) == 0, "empty drain after the tick");
            const dsd_opts* published = dsd_app_get_latest_opts_snapshot();
            rc |= expect(!dsd_app_telemetry_opts_snapshot_pending() && !dsd_app_telemetry_snapshot_pending()
                             && published && published->trunk_enable == 0,
                         "the trunk-off reaches the frontends once the tick has left the guard");
        }
        rc |= expect(g_skip_flush.flushes > 0 && !g_skip_flush.failures, "watchdog flush verdicts consistent");
        dsd_call_snapshot call;
        rc |= expect(dsd_call_state_get(&g_state, 0, &call) > 0 && call.phase == DSD_CALL_PHASE_ENDED,
                     "watchdog release ends the call");
        rc |= expect(g_state.event_history_s[0].Event_History_Items[1].target_id == 1234,
                     "watchdog release commits the call row");
        rc |= expect(g_state.event_history_s[0].Event_History_Items[0].target_id == 0
                         && g_state.event_history_s[0].Event_History_Items[0].internal_str[0] == '\0',
                     "watchdog release leaves no staged call or skip text");
        if (phase == 1) {
            rc |= expect(g_skip_flush.blocked > 0 && g_skip_flush.audio_blocks == 0,
                         "fresh skip blocks real partial audio");
            rc |= expect(
                strcmp(g_state.event_history_s[0].Event_History_Items[1].internal_str, "Target: 1234; call skipped.")
                    == 0,
                "skip before release annotates the committed call row");
        } else {
            rc |= expect(g_skip_flush.allowed > 0 && g_skip_flush.audio_blocks > 0,
                         "positive control flush plays buffered audio");
            rc |=
                expect(strstr(g_state.event_history_s[0].Event_History_Items[1].internal_str, "call skipped.") == NULL,
                       "release before skip commits no skip text");
        }
        if (phase == 2) {
            rc |= expect(!dsd_tg_policy_call_skip_active(&g_state, 1234, dsd_decode_now_mono_s()),
                         "in-flight skip cannot arm an ended call");
            rc |= expect(g_state.ui_msg[0] == '\0', "in-flight skip of an ended call emits no toast");
        }
    }
    dsd_p25_optional_hooks_set((dsd_p25_optional_hooks){0});
    dsd_udp_audio_hooks_set((dsd_udp_audio_hooks){0});
    dsd_cond_destroy(&g_skip_flush.condition);
    dsd_mutex_destroy(&g_skip_flush.mutex);
    dsd_app_frontend_runtime_stop();
    cleanup();
    return rc;
}

static int
pending_probe_dwell(void) {
    if (setup(0.0f)) {
        cleanup();
        return 1;
    }
    aloha(1);
    trunk_scan_test_set_now(1.0);
    dsd_engine_trunk_scan_tick(&g_opts, &g_state);
    (void)dsd_engine_trunk_scan_control(&g_opts, &g_state, DSD_TRUNK_SCAN_CONTROL_HOLD_TOGGLE);
    trunk_scan_test_set_now(1.0);
    dsd_engine_trunk_scan_tick(&g_opts, &g_state);
    g_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    expire_acquisition(dmr_sm_get_ctx());
    const uint64_t request = g_request;
    trunk_scan_test_set_now(10.0);
    dsd_engine_trunk_scan_tick(&g_opts, &g_state);
    int rc =
        expect(dsd_engine_trunk_scan_active_dmr_ctx() != NULL, "unresolved DMR probe holds the target past idle dwell");
    dsd_trunk_tuning_request_publish(request, DSD_TRUNK_TUNE_RESULT_OK);
    g_result = DSD_TRUNK_TUNE_RESULT_OK;
    trunk_scan_test_set_now(10.1);
    dsd_engine_trunk_scan_tick(&g_opts, &g_state);
    rc |= expect(dsd_engine_trunk_scan_active_dmr_ctx() != NULL, "probe completion starts a fresh idle dwell");
    trunk_scan_test_set_now(10.36);
    dsd_engine_trunk_scan_tick(&g_opts, &g_state);
    rc |= expect(dsd_engine_trunk_scan_active_p25_ctx() != NULL,
                 "decoded acquisition wait does not extend idle dwell after tune completion");
    cleanup();
    return rc;
}

static int
busy_cap_plus_rest(void) {
    if (setup(0.0f)) {
        cleanup();
        return 1;
    }
    cap_plus_idle(1U);
    g_opts.trunk_tune_group_calls = 0;
    cap_plus_status(4U, 1);
    int rc = expect(g_frequency == 453000000L && !g_opts.trunk_is_tuned && dmr_sm_get_ctx()->cc_acquiring,
                    "busy CAP+ follows an announced rest channel when no allowed call owns the tuner");
    cap_plus_status(4U, 1);
    rc |= expect(dmr_sm_get_ctx()->cc_confirmed, "busy CAP+ rest signalling confirms acquisition");
    g_opts.trunk_is_tuned = 1;
    g_frequency = 452000000L;
    cap_plus_status(1U, 1);
    rc |= expect(g_frequency == 452000000L, "busy CAP+ rest following preserves an active followed call");
    cleanup();
    return rc;
}

static int
probe_grant_and_missing_anchor(void) {
    if (setup(0.0f)) {
        cleanup();
        return 1;
    }
    dmr_sm_ctx_t* ctx = dmr_sm_get_ctx();
    aloha(1);
    expire_acquisition(ctx);
    dmr_sm_emit_group_grant_slot(&g_opts, &g_state, 453000000L, 4, 0, 1001, 2001);
    int rc = expect(g_opts.trunk_is_tuned && g_frequency == 453000000L && g_state.trunk_cc_freq == 452000000L,
                    "validated grant on a probe establishes its return anchor before following");
    g_state.trunk_sm_force_release = 1;
    dmr_sm_emit_release(&g_opts, &g_state, -1);
    rc |= expect(g_frequency == 452000000L && !g_opts.trunk_is_tuned,
                 "probe grant releases to the channel that carried the grant");
    aloha(1);
    dmr_sm_emit_group_grant_slot(&g_opts, &g_state, 453000000L, 4, 0, 1001, 2001);
    g_state.trunk_cc_freq = 0;
    g_state.trunk_sm_force_release = 1;
    dmr_sm_emit_release(&g_opts, &g_state, -1);
    rc |= expect(g_frequency == 452000000L && !g_opts.trunk_is_tuned,
                 "release recovers a cleared shared anchor from the DMR context");
    aloha(1);
    dmr_sm_emit_group_grant_slot(&g_opts, &g_state, 453000000L, 4, 0, 1001, 2001);
    test_accepted_voice_sync(&g_opts, &g_state, 0);
    dsd_call_snapshot call;
    rc |= expect(dsd_call_state_get(&g_state, 0U, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE,
                 "missing-anchor release starts with an active canonical call");
    g_state.trunk_cc_freq = ctx->cc_freq_hz = 0;
    g_state.p25_cc_freq = 851000000L;
    g_state.trunk_sm_force_release = 1;
    const int returns = g_returns;
    dmr_sm_emit_release(&g_opts, &g_state, -1);
    rc |= expect(g_returns == returns && !g_opts.trunk_is_tuned && ctx->state == DMR_SM_HUNTING && !ctx->vc_freq_hz
                     && !g_state.trunk_vc_freq[0] && !g_state.trunk_sm_force_release,
                 "missing DMR anchor clears the call and enters recovery without using a stale P25 alias");
    rc |= expect(dsd_call_state_get(&g_state, 0U, &call) > 0 && call.phase != DSD_CALL_PHASE_ACTIVE,
                 "missing-anchor release ends canonical call activity");
    ctx->cc_retry_after_m = 0.0;
    dmr_sm_tick_ctx(ctx, &g_opts, &g_state);
    rc |= expect(g_frequency == 451000000L && ctx->cc_acquiring, "missing-anchor release can recover from the map");
    cleanup();
    return rc;
}

static int
cap_plus_idle_preserves_hangtime(void) {
    if (setup(2.0f)) {
        cleanup();
        return 1;
    }
    cap_plus_idle(1U);
    dmr_sm_ctx_t* ctx = dmr_sm_get_ctx();
    dmr_sm_emit_group_grant_slot(&g_opts, &g_state, 452000000L, 2, 0, 1001, 2001);
    test_accepted_voice_sync(&g_opts, &g_state, 0);
    ctx->slots[0].last_active_m -= 1.0;
    ctx->t_voice_m -= 1.0;
    cap_plus_idle(1U);
    cap_plus_idle(4U);
    dmr_sm_tick_ctx(ctx, &g_opts, &g_state);
    int rc = expect(g_returns == 0 && g_opts.trunk_is_tuned && g_frequency == 452000000L,
                    "idle CAP+ rest announcements preserve the followed call's hangtime");
    ctx->t_voice_m -= 2.0;
    dmr_sm_tick_ctx(ctx, &g_opts, &g_state);
    rc |= expect(g_returns == 1 && !g_opts.trunk_is_tuned && g_frequency == 453000000L,
                 "CAP+ call releases to the announced rest channel when hangtime expires");
    cleanup();
    return rc;
}

static int
hunt_fade_and_avoids(void) {
    if (setup(0.0f)) {
        cleanup();
        return 1;
    }
    aloha(1);
    dmr_sm_ctx_t* ctx = dmr_sm_get_ctx();
    const int tunes = g_cc_tunes;
    ctx->t_cc_sync_m = dsd_decode_now_mono_s() - 3.0;
    dmr_sm_tick_ctx(ctx, &g_opts, &g_state);
    dmr_sm_tick_ctx(ctx, &g_opts, &g_state);
    int rc =
        expect(g_cc_tunes == tunes && ctx->state == DMR_SM_ON_CC, "three-second control fade retains the confirmed CC");
    for (int i = 0; i < g_state.lcn_freq_count; ++i) {
        if (*dsd_state_trunk_lcn_slot_const(&g_state, i) == 452000000L) {
            rc |= expect(dsd_state_trunk_lcn_avoid_set(&g_state, (size_t)i, 1) == 0, "avoid first alternate");
        }
    }
    expire_acquisition(ctx);
    rc |= expect(g_frequency == 453000000L, "hunt skips avoided channel rows");
    expire_acquisition(ctx);
    rc |= expect(g_frequency == 451000000L, "hunt returns to the anchor after one probe");
    aloha(1);
    const int recovered_tunes = g_cc_tunes;
    dmr_sm_tick_ctx(ctx, &g_opts, &g_state);
    rc |= expect(g_cc_tunes == recovered_tunes && ctx->cc_confirmed && !ctx->cc_acquiring,
                 "control recovered on the anchor ends hunting");
    for (int i = 0; i < g_state.lcn_freq_count; ++i) {
        rc |= expect(dsd_state_trunk_lcn_avoid_set(&g_state, (size_t)i, 1) == 0, "avoid remaining rows");
    }
    expire_acquisition(ctx);
    rc |= expect(g_cc_tunes == recovered_tunes, "all-avoided map does not tune an avoided fallback");
    cleanup();
    return rc;
}

static int
pending_probe_timeout(void) {
    if (setup(0.0f)) {
        cleanup();
        return 1;
    }
    aloha(1);
    (void)dsd_engine_trunk_scan_control(&g_opts, &g_state, DSD_TRUNK_SCAN_CONTROL_HOLD_TOGGLE);
    dmr_sm_ctx_t* ctx = dmr_sm_get_ctx();
    g_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    expire_acquisition(ctx);
    const uint64_t request = g_request;
    trunk_scan_test_set_now(9.0);
    dsd_engine_trunk_scan_tick(&g_opts, &g_state);
    ctx->cc_tune_deadline_m = dsd_decode_now_mono_s() - 1.0;
    trunk_scan_test_set_now(10.0);
    dsd_engine_trunk_scan_tick(&g_opts, &g_state);
    int rc = expect(!ctx->cc_tune_request_id && ctx->state == DMR_SM_HUNTING
                        && dsd_trunk_tuning_request_status(request, NULL) == DSD_TRUNK_TUNE_RESULT_FAILED,
                    "unanswered probe expires and releases the scan hold");
    dsd_trunk_tuning_request_publish(request, DSD_TRUNK_TUNE_RESULT_OK);
    rc |= expect(dsd_trunk_tuning_request_status(request, NULL) == DSD_TRUNK_TUNE_RESULT_FAILED
                     && !dsd_trunk_tuning_frame_is_current(dsd_trunk_tuning_generation()),
                 "late success cannot revive an expired request or open the frame gate");
    g_result = DSD_TRUNK_TUNE_RESULT_OK;
    trunk_scan_test_set_now(10.26);
    dsd_engine_trunk_scan_tick(&g_opts, &g_state);
    rc |= expect(dsd_engine_trunk_scan_active_p25_ctx() != NULL
                     && dsd_trunk_tuning_frame_is_current(dsd_trunk_tuning_generation()),
                 "scan advances after timeout and replacement tune reopens the frame gate");
    cleanup();
    return rc;
}

static int
pending_park_timeout(void) {
    if (setup(0.0f)) {
        cleanup();
        return 1;
    }
    (void)dsd_engine_trunk_scan_control(&g_opts, &g_state, DSD_TRUNK_SCAN_CONTROL_ADVANCE);
    (void)dsd_engine_trunk_scan_control(&g_opts, &g_state, DSD_TRUNK_SCAN_CONTROL_ADVANCE);
    g_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    (void)dsd_engine_trunk_scan_control(&g_opts, &g_state, DSD_TRUNK_SCAN_CONTROL_ADVANCE);
    dmr_sm_ctx_t* ctx = dmr_sm_get_ctx();
    const uint64_t request = ctx->cc_tune_request_id;
    int rc = expect(request != 0U, "initial DMR park tracks its backend request");
    ctx->cc_tune_deadline_m = dsd_decode_now_mono_s() - 1.0;
    dsd_engine_trunk_scan_tick(&g_opts, &g_state);
    rc |= expect(!ctx->cc_tune_request_id
                     && dsd_trunk_tuning_request_status(request, NULL) == DSD_TRUNK_TUNE_RESULT_FAILED,
                 "coordinator resolves the DMR deadline while awaiting the initial park");
    g_result = DSD_TRUNK_TUNE_RESULT_OK;
    trunk_scan_test_set_now(3.0);
    dsd_engine_trunk_scan_tick(&g_opts, &g_state);
    rc |= expect(dsd_trunk_tuning_frame_is_current(dsd_trunk_tuning_generation()),
                 "held DMR target retries an expired initial park");
    cleanup();
    return rc;
}

static int
visit_hook_defers_tuning_until_decoder_unwinds(void) {
    if (setup(2.0f)) {
        cleanup();
        return 1;
    }
    g_opts.scan_max_visit_ms = 1000;
    aloha(1);
    const int parked_tunes = g_cc_tunes;
    p25_sm_tick_guard_enter();
    trunk_scan_test_set_now(0.98);
    int rc = expect(!dsd_frame_sync_hook_scan_visit_should_yield(&g_opts, &g_state),
                    "held DMR visit does not interrupt the decoder");
    p25_sm_tick_guard_leave();
    rc |= expect(dsd_engine_trunk_scan_control(&g_opts, &g_state, DSD_TRUNK_SCAN_CONTROL_HOLD_TOGGLE) == 0,
                 "release visit hold");
    p25_sm_tick_guard_enter();
    trunk_scan_test_set_now(1.01);
    rc |= expect(!dsd_frame_sync_hook_scan_visit_should_yield(&g_opts, &g_state), "DMR loop re-arms visit while held");
    trunk_scan_test_set_now(1.981);
    rc |= expect(dsd_frame_sync_hook_scan_visit_should_yield(&g_opts, &g_state),
                 "continuous DMR yields after fresh visit limit");
    rc |= expect(g_cc_tunes == parked_tunes && dsd_engine_trunk_scan_active_dmr_ctx() != NULL,
                 "deadline hook does not retune under the decoder");
    p25_sm_tick_guard_leave();
    dsd_engine_trunk_scan_tick(&g_opts, &g_state);
    rc |= expect(dsd_engine_trunk_scan_active_p25_ctx() != NULL && g_cc_tunes > parked_tunes,
                 "coordinator advances after the decoder releases its guard");

    /* The same installed hook also services conventional -Y visits. */
    dsd_engine_trunk_scan_shutdown(&g_opts, &g_state);
    g_opts.trunk_scan_enabled = 0;
    g_opts.trunk_enable = 0;
    g_opts.scanner_mode = 1;
    g_opts.scan_max_visit_ms = 1000;
    g_state.lcn_scan_hold = 0;
    g_state.lcn_freq_count = 2;
    g_state.trunk_lcn_freq[0] = 451000000L;
    g_state.trunk_lcn_freq[1] = 452000000L;
    /* Issue #697: with no list imported, those are channels a DMR site announced, which -Y never rotates through: the
       cap neither runs nor ends the reception. */
    g_opts.chan_in_file[0] = '\0';
    dsd_scan_voice_gate_note_retune(&g_state, dsd_decode_now_mono_s() - 2.0);
    p25_sm_tick_guard_enter();
    rc |= expect(!dsd_frame_sync_hook_scan_visit_should_yield(&g_opts, &g_state),
                 "continuous conventional DMR keeps learned channels' visit");
    DSD_SNPRINTF(g_opts.chan_in_file, sizeof(g_opts.chan_in_file), "%s", g_channels);
    rc |= expect(!dsd_frame_sync_hook_scan_visit_should_yield(&g_opts, &g_state),
                 "an imported list grants the visit a fresh limit");
    dsd_scan_voice_gate_note_retune(&g_state, dsd_decode_now_mono_s() - 2.0);
    rc |= expect(dsd_frame_sync_hook_scan_visit_should_yield(&g_opts, &g_state),
                 "continuous conventional DMR yields on an expired -Y visit");
    g_opts.scan_max_visit_ms = 0;
    rc |= expect(!dsd_frame_sync_hook_scan_visit_should_yield(&g_opts, &g_state),
                 "disabled -Y cap leaves continuous decoding alone");
    p25_sm_tick_guard_leave();
    cleanup();
    return rc;
}

/* Issue #697: two target lists, the DMR system in list 1 and the P25 one in list 2, through setup()'s session. */
static int
setup_two_lists(void) {
    if (setup(0.0f)) {
        return 1;
    }
    dsd_engine_trunk_scan_shutdown(&g_opts, &g_state);
    if (dsd_test_path_join(g_targets_2, sizeof(g_targets_2), g_dir, "p25.csv") != 0
        || write_file(g_targets, "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes\n"
                                 "tiii,dmr-trunk,451000000,channels.csv,250,1200,\n")
        || write_file(g_targets_2, "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes\n"
                                   "p25,p25-trunk,851000000,,250,1200,\n")) {
        return 1;
    }
    DSD_SNPRINTF(g_opts.trunk_scan_lists[1].path, sizeof g_opts.trunk_scan_lists[1].path, "%s", g_targets_2);
    g_opts.trunk_scan_list_count = 2;
    trunk_scan_test_set_now(0.0);
    char error[512] = {0};
    if (dsd_engine_trunk_scan_init(&g_opts, &g_state, error, sizeof(error)) != 0) {
        DSD_FPRINTF(stderr, "two-list scan init: %s\n", error);
        return 1;
    }
    return expect(dsd_engine_trunk_scan_control(&g_opts, &g_state, DSD_TRUNK_SCAN_CONTROL_HOLD_TOGGLE) == 1,
                  "hold enabled")
           | expect(dsd_engine_trunk_scan_active_dmr_ctx() != NULL, "the scan parked on the DMR system");
}

/* Issue #697: a departure the target on air owes once every list holding it is off makes a decoder holding a
   continuous carrier in a loop of its own (dmrBS()) yield at its next boundary, through the frame-sync yield hook the
   engine installs, with the real DMR and P25 state machines and the operator's hold on: not before another target can
   take the receiver, never tuning under the decoder, and the coordinator's next tick, after the loop let go of the
   guard, departs. */
static int
list_departure_yields_a_continuous_dmr_carrier(void) {
    if (setup_two_lists()) {
        cleanup();
        return 1;
    }
    aloha(1);
    /* The P25 system's retune fails, and so does the fallback onto the DMR one: the departure is owed. */
    g_result = DSD_TRUNK_TUNE_RESULT_FAILED;
    trunk_scan_test_set_now(0.10);
    int rc = expect(dsd_engine_trunk_scan_list_set(&g_opts, &g_state, g_state.trunk_scan_session, 1, 0, 1U)
                        == DSD_TRUNK_SCAN_LIST_SET_OK,
                    "list 1 switched off");
    g_result = DSD_TRUNK_TUNE_RESULT_OK;
    rc |= expect(dsd_engine_trunk_scan_active_dmr_ctx() != NULL && g_state.trunk_scan_active_list_off == 1U,
                 "the failed departure stays on the DMR system, its list off");
    const int tunes = g_cc_tunes;
    p25_sm_tick_guard_enter();
    trunk_scan_test_set_now(1.00);
    aloha(1);
    rc |= expect(!dsd_frame_sync_hook_scan_visit_should_yield(&g_opts, &g_state),
                 "continuous DMR keeps the decoder while the P25 system cools down");
    trunk_scan_test_set_now(2.20);
    aloha(1);
    rc |= expect(dsd_frame_sync_hook_scan_visit_should_yield(&g_opts, &g_state),
                 "continuous DMR yields once the departure is due");
    rc |= expect(g_cc_tunes == tunes && dsd_engine_trunk_scan_active_dmr_ctx() != NULL,
                 "the yield does not retune under the decoder");
    p25_sm_tick_guard_leave();
    dsd_engine_trunk_scan_tick(&g_opts, &g_state);
    rc |= expect(dsd_engine_trunk_scan_active_p25_ctx() != NULL && g_cc_tunes > tunes,
                 "the tick departs for the P25 system after the decoder let go");
    rc |= expect(g_state.trunk_scan_hold == 1U && g_state.trunk_scan_active_list == 2U
                     && !dsd_frame_sync_hook_scan_visit_should_yield(&g_opts, &g_state),
                 "the hold carried over, and nothing more is owed");
    cleanup();
    return rc;
}

/* Issue #651: a Skip or a lockout the tuner accepts ends the calls before the P25 Phase 2 playout drains, in the
   no-carrier pass of the return to the control channel. What the playout queued for the blocked call stays muted
   then: the block's verdict is taken while the call is still active. */
static int
user_block_mutes_queued_voice(void) {
    int rc = 0;
    for (int lockout = 0; lockout < 2; lockout++) {
        if (setup(0.0f)) {
            cleanup();
            return 1;
        }
        dsd_engine_trunk_scan_shutdown(&g_opts, &g_state);
        g_opts.trunk_scan_enabled = 0;
        dsd_app_frontend_runtime_start(&g_opts, &g_state);
        // The tuner accepts the return to the control channel.
        dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){
            .tune_to_freq_request = vc_tune, .tune_to_cc_request = cc_tune, .return_to_cc_request = return_to_cc});
        dsd_udp_audio_hooks_set((dsd_udp_audio_hooks){.blast = skip_audio_sink});
        rc |= seed_skip_watchdog_call();
        rc |= expect(dsd_p25p2_playout_level(&g_state, 0) == 1, "user block fixture queues a frame");
        // A Phase 1 control channel the return tunes to through the trunk tuning hook.
        g_state.p25_cc_is_tdma = 0;
        g_result = DSD_TRUNK_TUNE_RESULT_OK;
        rc |= expect(dsd_app_command_set_u8(lockout ? DSD_APP_CMD_LOCKOUT_SLOT : DSD_APP_CMD_SKIP_SLOT, 0) > 0,
                     "user block queued");
        rc |= expect(dsd_app_drain_cmds(&g_opts, &g_state) == 1, "user block drained");
        rc |= expect(g_skip_flush.audio_blocks == 0, lockout ? "lockout keeps the locked-out call's queued frame silent"
                                                             : "skip keeps the skipped call's queued frame silent");
        dsd_call_snapshot call;
        rc |= expect(dsd_call_state_get(&g_state, 0, &call) > 0 && call.phase == DSD_CALL_PHASE_ENDED,
                     "user block ends the call");
        rc |= expect(dsd_p25p2_playout_level(&g_state, 0) == 0, "user block consumes the muted frame");
        dsd_udp_audio_hooks_set((dsd_udp_audio_hooks){0});
        dsd_app_frontend_runtime_stop();
        cleanup();
    }
    return rc;
}

/* ---- Startup control-channel hunt (issue #703) ----
 * A single-system session whose saved control channel is dead at start: the harness's trunk scan is shut down and the
 * map loaded as a -C channel map. Tune counts are compared against the baseline left by setup()'s own scan start. */

static void
single_system_cold_start(int ft) {
    dsd_engine_trunk_scan_shutdown(&g_opts, &g_state);
    g_opts.trunk_scan_enabled = 0;
    g_opts.trunk_enable = 1;
    /* -fs (DMR alone) or -ft (P25 + DMR), named explicitly: the default set is Auto, whose NXDN and ProVoice leave a
       startup hunt to validated content. */
    g_opts.frame_dstar = g_opts.frame_x2tdma = g_opts.frame_ysf = g_opts.frame_m17 = 0;
    g_opts.frame_nxdn48 = g_opts.frame_nxdn96 = g_opts.frame_dpmr = g_opts.frame_provoice = 0;
    g_opts.frame_dmr = 1;
    g_opts.frame_p25p1 = g_opts.frame_p25p2 = ft ? 1 : 0;
    g_state.trunk_cc_freq = g_state.p25_cc_freq = 0;
    g_state.trunk_recovery_protocol = DSD_TRUNK_RECOVERY_UNKNOWN;
    g_state.trunk_lcn_freq[0] = 451000000L;
    g_state.trunk_lcn_freq[1] = 452000000L;
    g_state.trunk_lcn_freq[2] = 452000000L;
    g_state.trunk_lcn_freq[3] = 453000000L;
    g_state.lcn_freq_count = 4;
    DSD_SNPRINTF(g_opts.chan_in_file, sizeof(g_opts.chan_in_file), "%s", g_channels);
    g_frequency = 450000000L; // the dead start frequency
    g_opts.rtlsdr_center_freq = 450000000U;
    dsd_trunk_tuning_requests_reset();
    dmr_sm_init_ctx(dmr_sm_get_ctx(), &g_opts, &g_state);
    p25_sm_init_ctx(p25_sm_get_ctx(), &g_opts, &g_state);
}

/* Arm the DMR startup window and run it out: the first probe goes to row 0. */
static void
dmr_cold_start_first_probe(dmr_sm_ctx_t* dmr) {
    dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
    dmr->cold_start_armed_m = dsd_decode_now_mono_s() - dmr->cc_grace_s - 1.0;
    dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
}

static int
dmr_cold_start_hunts_the_map(void) {
    if (setup(0.0f)) {
        cleanup();
        return 1;
    }
    single_system_cold_start(0);
    const int base = g_cc_tunes;
    dmr_sm_ctx_t* dmr = dmr_sm_get_ctx();
    int rc = expect(dmr->state == DMR_SM_IDLE, "dead start: DMR starts idle");
    dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
    rc |= expect(g_cc_tunes == base && dmr->cold_start_armed_m > 0.0, "the first tick only arms the startup window");
    dmr->cold_start_armed_m = dsd_decode_now_mono_s() - dmr->cc_grace_s - 1.0;
    dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
    rc |= expect(g_cc_tunes == base + 1 && g_frequency == 451000000L, "the expired window probes the first map row");
    rc |= expect(dmr->cold_start_hunt == 1 && g_state.trunk_cc_freq == 0, "a startup probe is no control channel");
    expire_acquisition(dmr);
    rc |= expect(g_frequency == 452000000L, "the startup hunt walks the map in file order");
    expire_acquisition(dmr);
    rc |= expect(g_frequency == 453000000L, "the startup hunt skips an adjacent duplicate row");
    aloha(1);
    rc |= expect(g_state.trunk_recovery_protocol == DSD_TRUNK_RECOVERY_DMR && g_state.trunk_cc_freq == 453000000L,
                 "validated control on a probe names it the control channel");
    rc |= expect(dmr->cold_start_hunt == 0 && dmr->cc_confirmed == 1, "validated control ends the startup hunt");
    cleanup();
    return rc;
}

/* A checked opcode 25 PDU of feature set @p fid with the system code @p code: a single CSBK with its last-block bit
   @p lb, or (@p mbc) an MBC header (LB clear) with one last continuation, as the block assembler hands it over. */
static void
opcode25(uint8_t fid, uint16_t code, int lb, int mbc) {
    uint8_t bits[256] = {0};
    uint8_t bytes[48] = {0};
    bytes[0] = (uint8_t)((lb && !mbc ? 0x80U : 0U) | 25U);
    bytes[1] = fid;
    put_csbk_bits(bits, 0U, bytes[0], 8U);
    put_csbk_bits(bits, 8U, fid, 8U);
    put_csbk_bits(bits, 40U, code, 14U);
    g_state.synctype = g_state.lastsynctype = DSD_SYNC_DMR_BS_DATA_POS;
    if (!mbc) {
        dmr_cspdu(&g_opts, &g_state, bits, bytes, 1U, 0U);
        return;
    }
    bytes[12] = 0x80U;
    bits[96] = 1U;
    const dmr_cspdu_shape shape = {1U, 1U, 25U, 0U, 1U, 0U, 0U};
    dmr_cspdu_ex(&g_opts, &g_state, bits, bytes, 1U, 0U, &shape);
}

/* Opcode 25 with its last-block bit clear, alone or heading an MBC, is no C_ALOHA: on a startup probe it confirms no
   control channel and ends no hunt, though the control channel heartbeat still runs. A Hytera (FID 0x68) C_ALOHA, LB
   set, still does both. System codes are made up. */
static int
dmr_aloha_needs_last_block(void) {
    static const char* const tags[2] = {"lb: a lone block", "lb: an mbc header"};
    int rc = 0;
    for (int mbc = 0; mbc <= 1; ++mbc) {
        if (setup(0.0f)) {
            cleanup();
            return 1;
        }
        single_system_cold_start(0);
        dmr_sm_ctx_t* dmr = dmr_sm_get_ctx();
        dmr_cold_start_first_probe(dmr);
        rc |= expect(g_frequency == 451000000L && dmr->cold_start_hunt == 1 && dmr->cc_acquiring,
                     "lb: the startup hunt probes the first map row");
        g_state.last_cc_sync_time = 0;
        g_state.dmr_t3_syscode = 0;
        opcode25(0x00U, 0x1A2BU, 0, mbc);
        char what[96];
        DSD_SNPRINTF(what, sizeof what, "%s still beats the heartbeat", tags[mbc]);
        rc |= expect(g_state.last_cc_sync_time != 0, what);
        DSD_SNPRINTF(what, sizeof what, "%s confirms no control channel and ends no hunt", tags[mbc]);
        rc |= expect(dmr->cold_start_hunt == 1 && dmr->cc_acquiring && !dmr->cc_confirmed, what);
        DSD_SNPRINTF(what, sizeof what, "%s names no site", tags[mbc]);
        rc |= expect(g_state.dmr_t3_syscode == 0U, what);
        opcode25(0x68U, 0x1A2BU, 1, 0);
        rc |= expect(dmr->cold_start_hunt == 0 && dmr->cc_confirmed && !dmr->cc_acquiring
                         && g_state.trunk_cc_freq == 451000000L && g_state.dmr_t3_syscode == 0x1A2BU,
                     "lb: a hytera c_aloha still confirms the probe and ends the hunt");
        cleanup();
    }
    return rc;
}

static int
dmr_live_cc_at_start_never_hunts(void) {
    if (setup(0.0f)) {
        cleanup();
        return 1;
    }
    single_system_cold_start(0);
    const int base = g_cc_tunes;
    dmr_sm_ctx_t* dmr = dmr_sm_get_ctx();
    dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
    aloha(1); // the saved control channel is live
    dmr->cold_start_armed_m = dsd_decode_now_mono_s() - dmr->cc_grace_s - 1.0;
    dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
    int rc = expect(g_cc_tunes == base && dmr->cc_confirmed && g_state.trunk_cc_freq == 450000000L,
                    "a live control channel at start is never hunted away from");
    cleanup();
    return rc;
}

static int
dmr_cold_start_holds_validated_content(void) {
    if (setup(0.0f)) {
        cleanup();
        return 1;
    }
    single_system_cold_start(0);
    const int base = g_cc_tunes;
    dmr_sm_ctx_t* dmr = dmr_sm_get_ctx();
    dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
    dmr->cold_start_armed_m = dsd_decode_now_mono_s() - dmr->cc_grace_s - 1.0;
    g_state.dmr_confidence_lock_m = dsd_decode_now_mono_s() - 1.0; // a call that passed the colour-code gate
    dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
    int rc = expect(g_cc_tunes == base && dmr->cold_start_hunt == 0, "validated DMR content holds the startup window");
    g_state.dmr_confidence_lock_m = dsd_decode_now_mono_s() - dmr->cc_grace_s - 1.0;
    dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
    rc |= expect(g_cc_tunes == base + 1, "the window runs out once the content is older than the grace");
    cleanup();
    return rc;
}

static int
dmr_stop_with_probe_in_flight(void) {
    int rc = 0;
    for (int fail = 0; fail <= 1; ++fail) {
        if (setup(0.0f)) {
            cleanup();
            return 1;
        }
        single_system_cold_start(0);
        g_hw_model = 1;
        dmr_sm_ctx_t* dmr = dmr_sm_get_ctx();
        dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
        dmr->cold_start_armed_m = dsd_decode_now_mono_s() - dmr->cc_grace_s - 1.0;
        g_result = DSD_TRUNK_TUNE_RESULT_PENDING;
        dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
        const uint64_t probe = g_request;
        const int tunes = g_cc_tunes;
        g_opts.chan_in_file[0] = '\0'; // eligibility lost with the probe in flight
        dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
        rc |=
            expect(dmr->cold_start_hunt == 1 && g_cc_tunes == tunes, "a probe in flight is waited for, never replaced");
        g_result = DSD_TRUNK_TUNE_RESULT_OK;
        if (!fail) {
            g_frequency = 451000000L;
            dsd_trunk_tuning_request_publish(probe, DSD_TRUNK_TUNE_RESULT_OK);
            dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
            rc |= expect(dmr->state == DMR_SM_IDLE && dmr->cold_start_hunt == 0 && g_cc_tunes == tunes,
                         "a successful probe lets the hunt park");
        } else {
            dsd_trunk_tuning_request_publish(probe, DSD_TRUNK_TUNE_RESULT_FAILED); // the radio stayed at 450 MHz
            dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
            rc |= expect(g_cc_tunes == tunes + 1 && g_frequency == (long)g_opts.rtlsdr_center_freq,
                         "a settle tune makes the radio and the options agree");
            dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
            rc |= expect(dmr->state == DMR_SM_IDLE && dmr->cold_start_hunt == 0, "the hunt parks once settled");
        }
        rc |= expect(dsd_trunk_tuning_pending_request() == 0U, "no tune request is left gating frames");
        rc |= expect(g_state.trunk_cc_freq == 0, "stopping establishes no control channel");
        cleanup();
    }
    return rc;
}

static int
dmr_stop_after_deadline_then_late_success(void) {
    if (setup(0.0f)) {
        cleanup();
        return 1;
    }
    single_system_cold_start(0);
    g_hw_model = 1;
    dmr_sm_ctx_t* dmr = dmr_sm_get_ctx();
    dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
    dmr->cold_start_armed_m = dsd_decode_now_mono_s() - dmr->cc_grace_s - 1.0;
    g_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
    const uint64_t late = g_request;
    dmr->cc_tune_deadline_m = dsd_decode_now_mono_s() - 0.1; // the backend never answered in time
    g_opts.chan_in_file[0] = '\0';
    g_result = DSD_TRUNK_TUNE_RESULT_OK;
    const int tunes = g_cc_tunes;
    dmr_sm_tick_ctx(dmr, &g_opts, &g_state); // the deadline publishes FAILED, as today; a settle tune follows
    dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
    int rc = expect(g_cc_tunes == tunes + 1 && dmr->state == DMR_SM_IDLE && dsd_trunk_tuning_pending_request() == 0U,
                    "a missed deadline is settled before the park");
    dsd_trunk_tuning_request_publish(late, DSD_TRUNK_TUNE_RESULT_OK); // ignored, as today
    g_opts.trunk_enable = 0;
    g_state.trunk_cc_freq = 0;
    aloha(1);
    rc |= expect(g_state.trunk_cc_freq == g_frequency, "later control is attributed to the tuner, never a probe");
    cleanup();
    return rc;
}

/* A one-row map whose only probe failed: the row is probed again, since only a success retires the failure that gates
   every frame. */
static int
dmr_one_row_map_retries_a_failed_probe(void) {
    if (setup(0.0f)) {
        cleanup();
        return 1;
    }
    single_system_cold_start(0);
    g_hw_model = 1;
    g_state.trunk_lcn_freq[1] = g_state.trunk_lcn_freq[2] = g_state.trunk_lcn_freq[3] = 0;
    g_state.lcn_freq_count = 1;
    dmr_sm_ctx_t* dmr = dmr_sm_get_ctx();
    g_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    dmr_cold_start_first_probe(dmr);
    const uint64_t probe = g_request;
    const int tunes = g_cc_tunes;
    dsd_trunk_tuning_request_publish(probe, DSD_TRUNK_TUNE_RESULT_FAILED); // the radio stayed at 450 MHz
    dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
    g_result = DSD_TRUNK_TUNE_RESULT_OK;
    dmr->cc_retry_after_m = 0.0;
    dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
    int rc = expect(g_cc_tunes == tunes + 1 && g_frequency == 451000000L, "the only row is probed again");
    rc |= expect(dsd_trunk_tuning_pending_request() == 0U, "its success retires the failure");
    expire_acquisition(dmr);
    rc |= expect(g_cc_tunes == tunes + 1, "a row the radio is on is listened to, never retuned");
    cleanup();
    return rc;
}

/* A grant followed during a startup hunt: a trunked channel cycle (an operator move, which drops the probe's
   attribution) staged the shared alias, as its control-channel tune does, so a Connect Plus grant resolves and is
   followed without confirming a control channel. The owner it names ends the startup bookkeeping, never the call. */
static int
dmr_cold_start_followed_grant_stands(void) {
    if (setup(0.0f)) {
        cleanup();
        return 1;
    }
    single_system_cold_start(0);
    dmr_sm_ctx_t* dmr = dmr_sm_get_ctx();
    dmr_cold_start_first_probe(dmr);
    g_state.trunk_cc_freq = 452000000L; // the cycle's tune to the next row
    dmr_sm_cold_start_note_retune(dmr, &g_opts, &g_state);
    dmr_sm_emit_group_grant_slot(&g_opts, &g_state, 453000000L, 4, 0, 1001, 2001);
    int rc = expect(dmr->state == DMR_SM_TUNED && g_opts.trunk_is_tuned == 1, "the grant is followed");
    dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
    rc |= expect(dmr->state == DMR_SM_TUNED && g_opts.trunk_is_tuned == 1 && dmr->vc_freq_hz == 453000000L,
                 "the followed call stands");
    rc |= expect(dmr->cold_start_hunt == 0 && dmr->cold_start_park_pending == 0, "the startup hunt is over");
    cleanup();
    return rc;
}

/* A grant followed while the startup window is still open (a trunked channel cycle staged the alias, so it resolves):
   the machine left IDLE, which keeps no startup window. */
static int
dmr_grant_from_idle_disarms_the_window(void) {
    if (setup(0.0f)) {
        cleanup();
        return 1;
    }
    single_system_cold_start(0);
    dmr_sm_ctx_t* dmr = dmr_sm_get_ctx();
    dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
    int rc = expect(dmr->state == DMR_SM_IDLE && dmr->cold_start_armed_m > 0.0, "the startup window is armed");
    g_state.trunk_cc_freq = 452000000L; // the cycle's tune to the next row
    dmr_sm_cold_start_note_retune(dmr, &g_opts, &g_state);
    dmr_sm_emit_group_grant_slot(&g_opts, &g_state, 453000000L, 4, 0, 1001, 2001);
    rc |= expect(dmr->state == DMR_SM_TUNED, "the grant is followed from IDLE");
    dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
    rc |= expect(dmr->state == DMR_SM_TUNED && !dmr_sm_cold_start_active(dmr), "a machine out of IDLE keeps no window");
    cleanup();
    return rc;
}

/* A failure followed by a tune in flight the hunt does not track (an operator's): that tune's outcome is waited for,
   never replaced, and its success retires the failure. */
static int
dmr_settle_waits_for_a_tune_in_flight(void) {
    if (setup(0.0f)) {
        cleanup();
        return 1;
    }
    single_system_cold_start(0);
    g_hw_model = 1;
    dmr_sm_ctx_t* dmr = dmr_sm_get_ctx();
    g_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    dmr_cold_start_first_probe(dmr);
    dsd_trunk_tuning_request_publish(g_request, DSD_TRUNK_TUNE_RESULT_FAILED);
    dmr_sm_tick_ctx(dmr, &g_opts, &g_state); // the probe's failure resolved
    const uint64_t operator_tune = dsd_trunk_tuning_request_begin();
    dsd_trunk_tuning_request_mark_ready(operator_tune);
    g_opts.chan_in_file[0] = '\0';
    const int tunes = g_cc_tunes;
    dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
    dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
    int rc = expect(g_cc_tunes == tunes && dmr->cold_start_hunt == 1, "a tune in flight is waited for, never replaced");
    dsd_trunk_tuning_request_publish(operator_tune, DSD_TRUNK_TUNE_RESULT_OK);
    dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
    rc |= expect(g_cc_tunes == tunes && dmr->state == DMR_SM_IDLE && dsd_trunk_tuning_pending_request() == 0U,
                 "its success settles the hunt, which parks");
    cleanup();
    return rc;
}

/* A settle tune the backend never answers is given up at the probe deadline, as a probe is, and replaced: the hunt
   still parks, with nothing left gating frames. */
static int
dmr_settle_tune_deadline(void) {
    if (setup(0.0f)) {
        cleanup();
        return 1;
    }
    single_system_cold_start(0);
    g_hw_model = 1;
    dmr_sm_ctx_t* dmr = dmr_sm_get_ctx();
    seed_call_crypto(&g_state);
    g_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    dmr_cold_start_first_probe(dmr);
    dsd_trunk_tuning_request_publish(g_request, DSD_TRUNK_TUNE_RESULT_FAILED);
    g_opts.chan_in_file[0] = '\0'; // eligibility lost after the failure
    const int tunes = g_cc_tunes;
    dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
    int rc = expect(g_cc_tunes == tunes + 1 && dmr->cold_start_hunt == 1, "a settle tune replaces the failure");
    /* Neither the failed probe nor the settle, which tunes the peer to the frequency it just reported, left the
       carrier (issue #834). */
    rc |= expect(call_crypto_kept(&g_state), "a failed probe and its settle keep the calls' decryption");
    dmr->cc_tune_deadline_m = dsd_decode_now_mono_s() - 0.1; // the backend never answers it
    g_result = DSD_TRUNK_TUNE_RESULT_OK;
    dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
    dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
    rc |= expect(g_cc_tunes == tunes + 2, "an unanswered settle tune is replaced at its deadline");
    rc |= expect(dmr->state == DMR_SM_IDLE && dmr->cold_start_hunt == 0 && dsd_trunk_tuning_pending_request() == 0U,
                 "the hunt parks with nothing left gating frames");
    cleanup();
    return rc;
}

static int
dmr_stop_trunking_off_parks_at_once(void) {
    if (setup(0.0f)) {
        cleanup();
        return 1;
    }
    single_system_cold_start(0);
    dmr_sm_ctx_t* dmr = dmr_sm_get_ctx();
    dmr_cold_start_first_probe(dmr);
    g_opts.trunk_enable = 0;
    dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
    int rc = expect(dmr->state == DMR_SM_IDLE && dmr->cold_start_hunt == 0 && dmr->cold_start_armed_m <= 0.0,
                    "turning trunking off parks a startup hunt at once");
    g_opts.trunk_enable = 1;
    const int tunes = g_cc_tunes;
    dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
    rc |= expect(g_cc_tunes == tunes && dmr->cold_start_armed_m > 0.0, "turning it back on arms a fresh window");
    cleanup();
    return rc;
}

static int
dmr_operator_moves(void) {
    if (setup(0.0f)) {
        cleanup();
        return 1;
    }
    single_system_cold_start(0);
    dmr_sm_ctx_t* dmr = dmr_sm_get_ctx();
    dmr_cold_start_first_probe(dmr);
    const int tunes = g_cc_tunes;
    const double moved_m = dsd_decode_now_mono_s();
    dmr_sm_cold_start_note_retune(dmr, &g_opts, &g_state);
    dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
    int rc = expect(dmr->state == DMR_SM_IDLE && dmr->cold_start_hunt == 0 && dmr->cold_start_armed_m >= moved_m,
                    "a settled operator move parks keeping a window from the move");
    rc |= expect(g_cc_tunes == tunes, "the move is not overridden");
    cleanup();

    // The probe's request completes in the backend before the decoder consumes it, then the operator moves.
    if (setup(0.0f)) {
        cleanup();
        return 1;
    }
    single_system_cold_start(0);
    g_hw_model = 1;
    dmr = dmr_sm_get_ctx();
    dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
    dmr->cold_start_armed_m = dsd_decode_now_mono_s() - dmr->cc_grace_s - 1.0;
    g_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
    g_result = DSD_TRUNK_TUNE_RESULT_OK;
    dsd_trunk_tuning_request_publish(g_request, DSD_TRUNK_TUNE_RESULT_OK);
    g_frequency = 454000000L; // the operator's tune lands after the probe
    g_opts.rtlsdr_center_freq = 454000000U;
    dmr_sm_cold_start_note_retune(dmr, &g_opts, &g_state);
    aloha(1); // control decoded on the operator's frequency before the next DMR tick
    rc |= expect(g_state.trunk_cc_freq != 451000000L && !(dmr->cc_confirmed && dmr->cc_freq_hz == 451000000L),
                 "control after an operator move is never credited to the completed probe");
    dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
    rc |= expect(dmr->cc_rx_freq_hz != 451000000L, "the probe's attribution is dropped");
    aloha(1);
    rc |= expect(g_state.trunk_cc_freq == 454000000L && dmr->cc_confirmed,
                 "control on the operator's frequency confirms it, never the probe");
    cleanup();
    return rc;
}

static int
ft_cold_start_hands_dmr_over(void) {
    if (setup(0.0f)) {
        cleanup();
        return 1;
    }
    single_system_cold_start(1);
    const int base = g_cc_tunes;
    dmr_sm_ctx_t* dmr = dmr_sm_get_ctx();
    p25_sm_ctx_t* p25 = p25_sm_get_ctx();
    p25_sm_tick_guard_enter();
    p25_sm_cold_start_tick_locked(p25, &g_opts, &g_state);
    p25->t_cold_start_armed_m = dsd_decode_now_mono_s() - p25->config.cc_grace_s - 1.0;
    p25_sm_cold_start_tick_locked(p25, &g_opts, &g_state);
    p25_sm_tick_guard_leave();
    int rc = expect(g_cc_tunes == base + 1 && g_frequency == 451000000L, "-ft: P25 drives the startup hunt");
    rc |= expect(g_state.trunk_cc_freq == 0 && g_state.p25_cc_freq == 0, "the probe publishes no control channel");
    aloha(1); // the probed frequency is a DMR control channel
    rc |= expect(g_state.trunk_recovery_protocol == DSD_TRUNK_RECOVERY_DMR && dmr->cc_confirmed
                     && g_state.trunk_cc_freq == 451000000L,
                 "validated DMR control on a P25-driven probe hands the trunk to DMR");
    p25_sm_tick_guard_enter();
    p25_sm_cold_start_tick_locked(p25, &g_opts, &g_state);
    p25_sm_tick_guard_leave();
    rc |= expect(p25->state == P25_SM_IDLE && p25->cold_start_hunt == 0, "P25 ends its startup hunt where it is");
    const int tunes = g_cc_tunes;
    p25_sm_try_tick(&g_opts, &g_state);
    rc |= expect(g_cc_tunes == tunes, "P25 does not retune a DMR-owned receiver");
    cleanup();
    return rc;
}

/* ---- Recovery that does not stall where no control channel is (Cap+ "won't move on without a rest channel") ---- */

/* A CRC-valid CSBK with no control-channel proof (opcode 0x3D, a data preamble) names DMR the owner. */
static void
dmr_preamble(void) {
    uint8_t bits[196] = {0};
    uint8_t bytes[24] = {0};
    bytes[0] = 0x3d;
    for (int i = 0; i < 80; ++i) {
        bits[i] = (uint8_t)((bytes[i / 8] >> (7 - (i % 8))) & 1);
    }
    g_state.synctype = g_state.lastsynctype = DSD_SYNC_DMR_BS_DATA_POS;
    dmr_cspdu(&g_opts, &g_state, bits, bytes, 1, 0);
}

/* A CRC-valid Hytera XPT CSBK (FID 0x68) of @p opcode: 0x0A site status, 0x0B adjacent sites. */
static void
xpt_csbk(uint8_t opcode) {
    uint8_t bits[196] = {0};
    uint8_t bytes[24] = {0};
    bytes[0] = opcode;
    bytes[1] = 0x68;
    for (int i = 0; i < 80; ++i) {
        bits[i] = (uint8_t)((bytes[i / 8] >> (7 - (i % 8))) & 1);
    }
    g_state.synctype = g_state.lastsynctype = DSD_SYNC_DMR_BS_DATA_POS;
    dmr_cspdu(&g_opts, &g_state, bits, bytes, 1, 0);
}

/* A Capacity Plus status whose bank one shows LSN 1 (@p tg1) and LSN 2 (TG 43) busy, rest on @p rest. */
static void
cap_plus_calls(unsigned int rest, uint8_t tg1) {
    uint8_t bits[196] = {0};
    uint8_t bytes[24] = {0};
    bytes[0] = 0x3e;
    bytes[1] = 0x10;
    bytes[2] = (uint8_t)(0xc0U | rest);
    bytes[3] = 0xc0; // LSNs 1 and 2
    bytes[4] = tg1;
    bytes[5] = 43;
    for (int i = 0; i < 80; ++i) {
        bits[i] = (uint8_t)((bytes[i / 8] >> (7 - (i % 8))) & 1);
    }
    g_state.synctype = g_state.lastsynctype = DSD_SYNC_DMR_BS_DATA_POS;
    dmr_cspdu(&g_opts, &g_state, bits, bytes, 1, 0);
}

static void
cap_plus_two_calls(unsigned int rest) {
    cap_plus_calls(rest, 42U);
}

/* The LSN map of the harness's channels.csv, as an RR import doubles each repeater's rows. */
static void
cap_plus_map(void) {
    g_state.trunk_chan_map[1] = 451000000L;
    g_state.trunk_chan_map[2] = 452000000L;
    g_state.trunk_chan_map[3] = 452000000L;
    g_state.trunk_chan_map[4] = 453000000L;
}

/* A Connect Plus data channel grant (FID 0x06, opcode 0x06) to @p target on LCN @p lcn, slot 1. */
static void
con_plus_data_grant(uint32_t target, uint8_t lcn) {
    uint8_t bits[196] = {0};
    uint8_t bytes[24] = {0};
    bytes[0] = 0x06;
    bytes[1] = 0x06;
    bytes[2] = (uint8_t)(target >> 16);
    bytes[3] = (uint8_t)(target >> 8);
    bytes[4] = (uint8_t)target;
    bytes[5] = (uint8_t)(lcn << 4);
    for (int i = 0; i < 80; ++i) {
        bits[i] = (uint8_t)((bytes[i / 8] >> (7 - (i % 8))) & 1);
    }
    g_state.synctype = g_state.lastsynctype = DSD_SYNC_DMR_BS_DATA_POS;
    dmr_cspdu(&g_opts, &g_state, bits, bytes, 1, 0);
}

/* Issue #834: a Capacity Plus status follow, and a Connect Plus data channel follow, whose tune is still pending (an
   RTL tune past the controller's wait) have not left the carrier yet, and one that then fails never does: the calls
   there keep their ALG, key ID, MI and privacy, and their voice is not held, until the tune lands, as for a grant's
   follow. One that lands is judged then. */
static int
dmr_status_and_data_follows_judge_their_carrier_once_landed(void) {
    int rc = 0;
    for (int data = 0; data <= 1; data++) {
        for (int lands = 0; lands <= 1; lands++) {
            if (setup(0.0f)) {
                cleanup();
                return 1;
            }
            dmr_sm_ctx_t* ctx = dmr_sm_get_ctx();
            if (data) {
                aloha(1);
                dmr_sm_tick_ctx(ctx, &g_opts, &g_state);
                g_opts.trunk_tune_data_calls = 1;
                g_state.trunk_chan_map[4] = 453000000L;
            } else {
                cap_plus_map();
                cap_plus_idle(3U);
            }
            g_state.last_vc_sync_time = 0;
            seed_call_crypto(&g_state);
            g_vc_result = DSD_TRUNK_TUNE_RESULT_PENDING;
            g_vc_request = 0U;
            if (data) {
                con_plus_data_grant(3003U, 4U);
            } else {
                cap_plus_two_calls(3U);
            }
            const uint64_t request = g_vc_request;
            const char* what = data ? "a Connect Plus data follow" : "a Capacity Plus status follow";
            char label[160];
            DSD_SNPRINTF(label, sizeof label, "%s is pending, under its own request", what);
            rc |= expect(request != 0U, label);
            DSD_SNPRINTF(label, sizeof label, "%s pending leaves the calls' decryption alone", what);
            rc |= expect(call_crypto_kept(&g_state), label);
            dsd_trunk_tuning_request_publish(request, lands ? DSD_TRUNK_TUNE_RESULT_OK : DSD_TRUNK_TUNE_RESULT_FAILED);
            dmr_sm_resolve_tracked_tune(&g_opts, &g_state);
            DSD_SNPRINTF(label, sizeof label,
                         lands ? "%s that landed forgets the calls' decryption and holds"
                               : "%s that failed keeps the calls' decryption",
                         what);
            rc |= expect(lands ? call_crypto_left(&g_state) : call_crypto_kept(&g_state), label);
            g_vc_result = DSD_TRUNK_TUNE_RESULT_OK;
            cleanup();
        }
    }
    return rc;
}

static int
close_to(double a, double b) {
    return fabs(a - b) < 1e-6;
}

/* The report: validated DMR content named the protocol without confirming a control channel (a preamble on a rest
   channel Cap+ moved away from), then the frequency went quiet. The hunt holds while that content runs, then goes on
   down the map; it never stays there for good. */
static int
dmr_owner_named_without_confirmation_keeps_hunting(void) {
    if (setup(0.0f)) {
        cleanup();
        return 1;
    }
    single_system_cold_start(0);
    dmr_sm_ctx_t* dmr = dmr_sm_get_ctx();
    dmr_cold_start_first_probe(dmr);
    const int tunes = g_cc_tunes;
    dmr_preamble();
    g_state.dmr_confidence_lock_m = dsd_decode_now_mono_s(); // the burst passed the colour-code gate
    int rc = expect(g_state.trunk_recovery_protocol == DSD_TRUNK_RECOVERY_DMR && !dmr->cc_confirmed,
                    "a valid CSBK names DMR without confirming a control channel");
    expire_acquisition(dmr);
    rc |= expect(g_cc_tunes == tunes, "validated content holds the frequency");
    g_state.dmr_confidence_lock_m = dsd_decode_now_mono_s() - dmr->cc_grace_s - 1.0;
    dmr->cold_start_armed_m = dsd_decode_now_mono_s() - dmr->cc_grace_s - 1.0;
    dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
    dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
    rc |= expect(g_cc_tunes == tunes + 1 && g_frequency == 452000000L,
                 "once quiet, the hunt goes on to the next row instead of revisiting the unconfirmed frequency");
    rc |= expect(dsd_frame_sync_hook_decoder_ticks_due(&g_opts, &g_state), "the hunt is a decoder timer");
    cleanup();
    return rc;
}

/* A Hytera XPT site has no control channel: once identified it parks in place, by CSBK or by SLCO alone (an SLCO names
   DMR the owner too), and its identity is the system's. */
static int
dmr_xpt_site_stays_in_place(void) {
    int rc = 0;
    for (int opcode = 0x0A; opcode <= 0x0B; ++opcode) {
        if (setup(0.0f)) {
            cleanup();
            return 1;
        }
        single_system_cold_start(0);
        dmr_sm_ctx_t* dmr = dmr_sm_get_ctx();
        dmr_cold_start_first_probe(dmr);
        xpt_csbk((uint8_t)opcode);
        rc |= expect(g_opts.trunk_is_tuned == 0, "an idle XPT message follows no call");
        const int tunes = g_cc_tunes;
        rc |= expect(g_state.trunk_recovery_protocol == DSD_TRUNK_RECOVERY_DMR && dmr->site_without_cc,
                     "a valid XPT CSBK identifies the site");
        expire_acquisition(dmr);
        rc |= expect(dmr->state == DMR_SM_IDLE && dmr->cold_start_hunt == 0 && g_cc_tunes == tunes,
                     "an XPT site ends the startup hunt where it is");
        dmr->cold_start_armed_m = dsd_decode_now_mono_s() - dmr->cc_grace_s - 1.0;
        dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
        rc |= expect(g_cc_tunes == tunes, "an XPT site is not hunted again");
        dmr_sm_begin_cc_acquisition(dmr, &g_opts, &g_state, 451000000L, 0U);
        rc |= expect(dmr->site_without_cc, "a call's return on the same system keeps the identity");
        dmr_sm_note_system_replaced(dmr, &g_state);
        rc |= expect(!dmr->site_without_cc, "another system forgets it");
        cleanup();
    }
    return rc;
}

/* With DMR named and a probe in flight, losing eligibility (the map cleared) still settles the probe. */
static int
dmr_named_owner_settles_a_probe_in_flight(void) {
    if (setup(0.0f)) {
        cleanup();
        return 1;
    }
    single_system_cold_start(0);
    g_hw_model = 1;
    dmr_sm_ctx_t* dmr = dmr_sm_get_ctx();
    dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
    dmr->cold_start_armed_m = dsd_decode_now_mono_s() - dmr->cc_grace_s - 1.0;
    g_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
    const uint64_t probe = g_request;
    dmr_preamble();
    g_opts.chan_in_file[0] = '\0';
    const int tunes = g_cc_tunes;
    dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
    int rc = expect(dmr->cc_tune_request_id == probe && g_cc_tunes == tunes, "the probe in flight is waited for");
    g_result = DSD_TRUNK_TUNE_RESULT_OK;
    dsd_trunk_tuning_request_publish(probe, DSD_TRUNK_TUNE_RESULT_FAILED);
    dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
    rc |= expect(g_cc_tunes == tunes + 1, "its failure is replaced by a settle tune");
    dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
    rc |= expect(dsd_trunk_tuning_pending_request() == 0U && dmr->cold_start_hunt == 0,
                 "the hunt parks once settled, with nothing gating frames");
    cleanup();
    return rc;
}

/* A call followed from a machine that never confirmed control, then given up at a carrier boundary: ON_CC has a window
   that runs out. After a long call on a confirmed one, the window is a fresh one from the move. */
static int
dmr_abandoned_carrier_gets_a_window(void) {
    if (setup(0.0f)) {
        cleanup();
        return 1;
    }
    single_system_cold_start(0);
    dmr_sm_ctx_t* dmr = dmr_sm_get_ctx();
    g_state.trunk_recovery_protocol = DSD_TRUNK_RECOVERY_DMR;
    g_state.trunk_cc_freq = 451000000L;
    dmr_sm_emit_group_grant_slot(&g_opts, &g_state, 452000000L, 2, 0, 1001, 2001);
    int rc = expect(dmr->state == DMR_SM_TUNED && dmr->t_cc_sync_m <= 0.0, "a grant followed without a CC stamp");
    dmr_sm_abandon_carrier(dmr, &g_opts, &g_state, "carrier-boundary");
    const int tunes = g_cc_tunes;
    dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
    rc |= expect(dmr->state == DMR_SM_ON_CC && dmr->t_cc_sync_m > 0.0, "an unstamped ON_CC gets a window");
    dmr->t_cc_sync_m -= dmr->cc_grace_s + 1.0;
    dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
    dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
    rc |= expect(g_cc_tunes == tunes + 1, "and the window runs out into the hunt");
    cleanup();

    if (setup(0.0f)) {
        cleanup();
        return 1;
    }
    aloha(1);
    dmr = dmr_sm_get_ctx();
    dmr_sm_emit_group_grant_slot(&g_opts, &g_state, 452000000L, 2, 0, 1001, 2001);
    dmr->t_cc_sync_m -= 30.0; // a long call
    g_opts.trunk_scan_enabled = 0;
    dmr_sm_cold_start_note_retune(dmr, &g_opts, &g_state); // an operator move gives the call up
    const int returns = g_returns;
    const int cc_tunes = g_cc_tunes;
    dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
    dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
    rc |= expect(dmr->state == DMR_SM_ON_CC && g_returns == returns && g_cc_tunes == cc_tunes,
                 "the move gives the new frequency a fresh window, never an expired one");
    cleanup();
    return rc;
}

/* Every DMR window holds on validated content and only on it: a call on the parked control/rest frequency is not left
   after six seconds without control, nor while content keeps arriving just after the window ran out. */
static int
dmr_windows_hold_on_validated_content(void) {
    if (setup(0.0f)) {
        cleanup();
        return 1;
    }
    aloha(1);
    dmr_sm_ctx_t* dmr = dmr_sm_get_ctx();
    const int tunes = g_cc_tunes;
    const double now = dsd_decode_now_mono_s();
    dmr->t_cc_sync_m = now - dmr->cc_grace_s - 1.0;
    g_state.dmr_confidence_lock_m = now - 1.0;
    dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
    int rc = expect(dmr->state == DMR_SM_ON_CC && g_cc_tunes == tunes, "validated content holds a confirmed CC");
    g_state.dmr_confidence_lock_m = now - dmr->cc_grace_s - 1.0;
    dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
    rc |= expect(dmr->state == DMR_SM_HUNTING && dmr->cc_window_lost, "the window runs out once content stops");
    g_state.dmr_confidence_lock_m = dsd_decode_now_mono_s(); // content arrives before the hunt step
    dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
    rc |= expect(dmr->state == DMR_SM_ON_CC && g_cc_tunes == tunes, "content before the hunt step reopens the window");
    g_state.dmr_confidence_lock_m = dsd_decode_now_mono_s() - 3.0;
    dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
    rc |= expect(dmr->state == DMR_SM_ON_CC && g_cc_tunes == tunes, "for the full grace, not a probe's two seconds");
    g_state.dmr_confidence_lock_m = dsd_decode_now_mono_s() - dmr->cc_grace_s - 1.0;
    dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
    dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
    rc |= expect(g_cc_tunes == tunes + 1, "then the hunt probes");
    cleanup();
    return rc;
}

/* An operator move from a confirmed rest channel A to B: nothing heard on B is credited to A, a status there naming A
   returns to A, and B gets a full window that ends in the ordinary hunt. */
static int
dmr_operator_move_drops_attribution(void) {
    if (setup(0.0f)) {
        cleanup();
        return 1;
    }
    cap_plus_map();
    cap_plus_idle(1U);
    dmr_sm_ctx_t* dmr = dmr_sm_get_ctx();
    int rc = expect(dmr->cc_confirmed && dmr->cc_freq_hz == 451000000L, "rest channel A confirmed");
    g_opts.trunk_scan_enabled = 0;
    g_frequency = 453000000L; // the operator's tune
    g_opts.rtlsdr_center_freq = 453000000U;
    dmr_sm_cold_start_note_retune(dmr, &g_opts, &g_state);
    dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
    const double window = dmr->t_cc_sync_m;
    dmr_preamble(); // a CSBK heard on B
    rc |= expect(close_to(dmr->t_cc_sync_m, window), "a CSBK on B never refreshes A");
    const int returns = g_returns;
    cap_plus_idle(1U); // a status on B naming rest A
    rc |= expect(!(dmr->cc_rx_freq_hz == 451000000L && g_frequency == 453000000L), "A is never confirmed from B");
    rc |= expect(g_returns == returns + 1 && g_frequency == 451000000L, "the status takes the receiver back to A");
    cleanup();
    return rc;
}

/* A probe on B hears a status naming rest A, which the shared alias already names: the receiver goes to A at once. */
static int
dmr_status_naming_the_alias_returns_at_once(void) {
    if (setup(0.0f)) {
        cleanup();
        return 1;
    }
    cap_plus_map();
    cap_plus_idle(1U);
    dmr_sm_ctx_t* dmr = dmr_sm_get_ctx();
    expire_acquisition(dmr);
    int rc = expect(dmr->cc_acquiring && g_frequency == 452000000L && g_state.trunk_cc_freq == 451000000L,
                    "probing B while the alias still names A");
    const int returns = g_returns;
    cap_plus_idle(1U);
    rc |= expect(g_returns == returns + 1 && g_frequency == 451000000L, "the status naming A returns there at once");
    cleanup();
    return rc;
}

/* A decode instant far from any platform clock reading (1e9 s). A double resolves about 1.2e-7 s there, so a case on
   it moves the clock in whole milliseconds. */
#define DMR_CC_RECOVERY_TEST_DECODE_T0_NS 1000000000000000000ULL

static void
decode_clock_advance_ms(uint64_t ms) {
    dsd_decode_clock_test_set_ns(dsd_decode_now_mono_ns() + (ms * 1000000ULL));
}

/* A case that orders the stamps of events it sends back to back runs on the decode clock's TEST source and moves it on
   between them: on the system clock the events can land in one reading of a coarse clock (issue #747). */
static int
run_on_test_decode_clock(int (*test)(void)) {
    dsd_decode_clock_use_test(DMR_CC_RECOVERY_TEST_DECODE_T0_NS);
    const int rc = test();
    dsd_decode_clock_use_system();
    return rc;
}

/* The machine owns a call a Capacity Plus status followed: repeated statuses neither retune it nor push its deadlines
   back, a voice sync alone (rejected bursts, or evidence from the carrier it was granted on) never holds it, and
   accepted voice holds it until a hangtime after the newest of either slot's. */
static int
dmr_status_follow_is_owned(void) {
    if (setup(2.0f)) {
        cleanup();
        return 1;
    }
    cap_plus_map();
    cap_plus_idle(3U);
    dmr_sm_ctx_t* dmr = dmr_sm_get_ctx();
    g_state.last_vc_sync_time = 0;
    g_state.dmr_confidence_voice_open[0] = 1;
    g_state.dmr_confidence_voice_m[0] = dsd_decode_now_mono_s(); // the rest channel's own voice, before the follow
    decode_clock_advance_ms(10U);
    cap_plus_two_calls(3U);
    int rc = expect(dmr->state == DMR_SM_TUNED && dmr->vc_freq_hz == 451000000L && g_opts.trunk_is_tuned,
                    "the status follow is the machine's call");
    const double tuned_m = dmr->t_tune_m;
    for (int i = 0; i < 3; ++i) {
        decode_clock_advance_ms(10U); // a status that restamped the deadline would move it
        g_state.last_vc_sync_time = 0;
        cap_plus_two_calls(3U);
    }
    rc |= expect(dmr->vc_freq_hz == 451000000L && g_frequency == 451000000L && close_to(dmr->t_tune_m, tuned_m),
                 "repeated statuses keep the followed carrier and its deadline");
    dmr_sm_emit_voice_sync(&g_opts, &g_state, 0); // evidence from before the follow tune
    rc |= expect(dmr->t_voice_m <= 0.0, "voice evidence from before the follow holds nothing");
    const int returns = g_returns;
    dmr->t_tune_m -= dmr->grant_timeout_s + 0.5;
    dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
    rc |= expect(g_returns == returns + 1 && g_frequency == 452000000L, "without accepted voice the grant times out");
    cleanup();

    if (setup(2.0f)) {
        cleanup();
        return 1;
    }
    cap_plus_map();
    cap_plus_idle(3U);
    dmr = dmr_sm_get_ctx();
    g_state.last_vc_sync_time = 0;
    cap_plus_two_calls(3U);
    dmr->t_tune_m -= 1.0; // the follow tune, a second ago
    const double now = dsd_decode_now_mono_s();
    g_state.dmr_confidence_voice_open[0] = g_state.dmr_confidence_voice_open[1] = 1;
    g_state.dmr_confidence_voice_m[1] = now - 0.6;
    g_state.dmr_confidence_voice_m[0] = now - 0.1;
    dmr_sm_emit_voice_sync(&g_opts, &g_state, 0);
    dmr_sm_emit_voice_sync(&g_opts, &g_state, 1);
    rc |= expect(close_to(dmr->t_voice_m, now - 0.1), "the call timer is the newest accepted voice");
    dmr_sm_emit_voice_sync(&g_opts, &g_state, 1);
    rc |= expect(close_to(dmr->t_voice_m, now - 0.1), "an older slot's evidence never moves it back");
    // Accepted voice stops; sync-only bursts and accepted data carry on.
    g_state.dmr_confidence_voice_m[0] -= 1.5;
    g_state.dmr_confidence_voice_m[1] -= 1.5;
    dmr->t_voice_m -= 2.5;
    dmr->slots[0].last_active_m -= 2.5;
    dmr->slots[1].last_active_m -= 2.5;
    g_state.dmr_confidence_lock_m = dsd_decode_now_mono_s();
    dmr_sm_emit_voice_sync(&g_opts, &g_state, 0);
    dmr_sm_emit_data_sync(&g_opts, &g_state, 1);
    const int returns2 = g_returns;
    dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
    rc |= expect(g_returns == returns2 + 1 && g_frequency == 452000000L,
                 "the call releases a hangtime after its last accepted voice, to the announced rest");
    cleanup();
    return rc;
}

/* An identified XPT site whose return fails, or is never answered, retunes only where it parks, until frames flow. */
static int
dmr_xpt_retries_its_own_frequency(void) {
    int rc = 0;
    for (int timeout = 0; timeout <= 1; ++timeout) {
        if (setup(0.0f)) {
            cleanup();
            return 1;
        }
        single_system_cold_start(0);
        g_hw_model = 1;
        dmr_sm_ctx_t* dmr = dmr_sm_get_ctx();
        dmr_preamble();
        xpt_csbk(0x0B);
        g_result = DSD_TRUNK_TUNE_RESULT_PENDING;
        uint64_t request = 0U;
        g_state.trunk_cc_freq = 452000000L;
        (void)dsd_trunk_tuning_hook_tune_to_cc(&g_opts, &g_state, 452000000L, 0, &request);
        dmr_sm_begin_cc_acquisition(dmr, &g_opts, &g_state, 452000000L, request);
        g_result = DSD_TRUNK_TUNE_RESULT_OK;
        if (timeout) {
            dmr->cc_tune_deadline_m = dsd_decode_now_mono_s() - 0.1;
        } else {
            dsd_trunk_tuning_request_publish(request, DSD_TRUNK_TUNE_RESULT_FAILED);
        }
        const int tunes = g_cc_tunes;
        for (int i = 0; i < 4; ++i) {
            dmr->cc_retry_after_m = 0.0;
            dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
        }
        rc |= expect(g_cc_tunes == tunes + 1 && g_frequency == 452000000L,
                     timeout ? "an unanswered XPT return is retried where it parks"
                             : "a failed XPT return is retried where it parks");
        rc |= expect(dsd_trunk_tuning_frame_is_current(dsd_trunk_tuning_generation()), "and frames flow again");
        dmr->t_cc_sync_m = dmr->cc_acquire_start_m = dsd_decode_now_mono_s() - 30.0;
        for (int i = 0; i < 4; ++i) {
            dmr->cc_retry_after_m = 0.0;
            dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
        }
        rc |= expect(g_cc_tunes == tunes + 1, "a quiet XPT site never walks the map");
        cleanup();
    }
    return rc;
}

/* An operator move while a probe is in flight: its failure is settled where the receiver now is, and the new
   frequency's window starts when frames flow, never before the move. */
static int
dmr_operator_move_settles_a_superseded_probe(void) {
    int rc = 0;
    for (int done_before = 0; done_before <= 1; ++done_before) {
        if (setup(0.0f)) {
            cleanup();
            return 1;
        }
        aloha(1);
        g_opts.trunk_scan_enabled = 0;
        g_hw_model = 1;
        dmr_sm_ctx_t* dmr = dmr_sm_get_ctx();
        g_result = DSD_TRUNK_TUNE_RESULT_PENDING;
        dmr->t_cc_sync_m -= dmr->cc_grace_s + 1.0;
        dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
        dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
        const uint64_t probe = g_request;
        g_result = DSD_TRUNK_TUNE_RESULT_OK;
        if (done_before) {
            dsd_trunk_tuning_request_publish(probe, DSD_TRUNK_TUNE_RESULT_OK);
        }
        decode_clock_advance_ms(10U); // so a window started at the completion reads as before the move
        g_frequency = 453000000L;     // the operator's tune
        g_opts.rtlsdr_center_freq = 453000000U;
        dmr_sm_cold_start_note_retune(dmr, &g_opts, &g_state);
        const double moved_m = dmr->cc_moved_m;
        const int tunes = g_cc_tunes;
        decode_clock_advance_ms(10U);
        if (!done_before) {
            dsd_trunk_tuning_request_publish(probe, DSD_TRUNK_TUNE_RESULT_FAILED);
            dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
            rc |= expect(g_cc_tunes == tunes + 1 && g_frequency == 453000000L,
                         "the superseded probe's failure is settled where the receiver is");
            dsd_trunk_tuning_request_publish(g_request, DSD_TRUNK_TUNE_RESULT_OK);
        }
        dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
        rc |= expect(dmr->state == DMR_SM_ON_CC && !dmr->cc_tune_superseded && dmr->t_cc_sync_m >= moved_m
                         && dsd_trunk_tuning_pending_request() == 0U,
                     done_before ? "a completion from before the move never backdates the window"
                                 : "the window starts once the settle released frames");
        cleanup();
    }
    return rc;
}

/* A call followed after an operator move but before the machine's next tick (the synced-frame loop dispatches a frame
   first) stands: the move's settle never overwrites it, and its own deadline returns it. A channel-map import, which
   may load another system, forgets that the old one was an XPT site. */
static int
dmr_follow_after_a_move_stands(void) {
    int rc = 0;
    for (int status = 0; status <= 1; ++status) {
        if (setup(0.0f)) {
            cleanup();
            return 1;
        }
        cap_plus_map();
        aloha(1);
        dmr_sm_ctx_t* dmr = dmr_sm_get_ctx();
        g_opts.trunk_scan_enabled = 0;
        g_frequency = 453000000L;
        dmr_sm_cold_start_note_retune(dmr, &g_opts, &g_state);
        if (status) {
            g_state.last_vc_sync_time = 0;
            cap_plus_two_calls(3U);
        } else {
            dmr_sm_emit_group_grant_slot(&g_opts, &g_state, 452000000L, 2, 0, 1001, 2001);
        }
        dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
        rc |= expect(dmr->state == DMR_SM_TUNED && g_opts.trunk_is_tuned && !dmr->cc_tune_superseded,
                     status ? "a status follow after a move stands" : "a grant followed after a move stands");
        const int returns = g_returns;
        dmr->t_tune_m -= dmr->grant_timeout_s + 0.5;
        dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
        rc |= expect(g_returns == returns + 1 && !g_opts.trunk_is_tuned, "and its own deadline returns it");
        cleanup();
    }

    if (setup(0.0f)) {
        cleanup();
        return 1;
    }
    single_system_cold_start(0);
    dmr_sm_ctx_t* dmr = dmr_sm_get_ctx();
    dmr->site_without_cc = 1;
    dsd_app_frontend_runtime_start(&g_opts, &g_state);
    rc |= expect(dsd_app_command_set_string(DSD_APP_CMD_IMPORT_CHANNEL_MAP, g_channels) > 0, "map import queued");
    rc |= expect(dsd_app_drain_cmds(&g_opts, &g_state) == 1, "map import drained");
    rc |= expect(!dmr->site_without_cc, "a channel-map import forgets the XPT identity");
    dsd_app_frontend_runtime_stop();
    cleanup();
    return rc;
}

/* A later status naming another group on the carrier already followed: no retune, but the slot is named anew. An
   operator move whose settle had to wait for a tune nothing here tracks: the window starts when frames flowed. */
static int
dmr_followed_carrier_and_untracked_settle(void) {
    if (setup(2.0f)) {
        cleanup();
        return 1;
    }
    cap_plus_map();
    cap_plus_idle(3U);
    dmr_sm_ctx_t* dmr = dmr_sm_get_ctx();
    g_state.last_vc_sync_time = 0;
    cap_plus_two_calls(3U);
    int rc = expect(dmr->state == DMR_SM_TUNED && dmr->capplus_seed[0].armed && dmr->capplus_seed[0].tg == 42U,
                    "the follow seeds the slot's group");
    g_state.last_vc_sync_time = 0;
    cap_plus_calls(3U, 44U);
    rc |= expect(dmr->vc_freq_hz == 451000000L && dmr->capplus_seed[0].armed && dmr->capplus_seed[0].tg == 44U,
                 "another group on the followed carrier is seeded without a retune");
    cleanup();

    if (setup(0.0f)) {
        cleanup();
        return 1;
    }
    aloha(1);
    g_opts.trunk_scan_enabled = 0;
    dmr = dmr_sm_get_ctx();
    const uint64_t untracked = dsd_trunk_tuning_request_begin(); // a follow tune still in flight
    dsd_trunk_tuning_request_mark_ready(untracked);
    dmr_sm_cold_start_note_retune(dmr, &g_opts, &g_state);
    dmr->cc_moved_m -= 7.0; // the move was seven seconds ago
    dmr->t_cc_sync_m -= 7.0;
    dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
    rc |= expect(dmr->cc_tune_superseded && dmr->cc_settle_waited, "the move waits for the tune in flight");
    dsd_trunk_tuning_request_publish(untracked, DSD_TRUNK_TUNE_RESULT_OK);
    const int tunes = g_cc_tunes;
    dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
    dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
    rc |= expect(dmr->state == DMR_SM_ON_CC && !dmr->cc_tune_superseded && g_cc_tunes == tunes
                     && dsd_decode_now_mono_s() - dmr->t_cc_sync_m < 1.0,
                 "the window starts when frames flowed, not at the move");
    cleanup();
    return rc;
}

/* Ordinary recovery from a confirmed control channel A probes B, where valid XPT content identifies the site: it parks
   on B, where it identified itself, and never returns to A. */
static int
dmr_xpt_identified_on_a_probe_parks_there(void) {
    if (setup(0.0f)) {
        cleanup();
        return 1;
    }
    single_system_cold_start(0);
    aloha(1);
    dmr_sm_ctx_t* dmr = dmr_sm_get_ctx();
    int rc = expect(dmr->cc_confirmed && dmr->cc_freq_hz == 450000000L, "control channel A confirmed");
    dmr->t_cc_sync_m -= dmr->cc_grace_s + 1.0;
    dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
    dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
    rc |= expect(dmr->cc_acquiring && g_frequency == 451000000L, "the hunt probes B");
    xpt_csbk(0x0B);
    rc |= expect(dmr->site_without_cc && dmr->cc_freq_hz == 451000000L && g_state.trunk_cc_freq == 451000000L,
                 "the XPT site parks where it identified itself, the shared return included");
    const int tunes = g_cc_tunes;
    for (int i = 0; i < 4; ++i) {
        dmr->cc_acquire_start_m = dmr->t_cc_sync_m = dsd_decode_now_mono_s() - 30.0;
        dmr->cc_retry_after_m = 0.0;
        dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
    }
    rc |= expect(g_cc_tunes == tunes && g_frequency == 451000000L, "and never returns to A");
    // A trunk-scan revisit restarts acquisition on the target's shared return.
    dmr_sm_begin_cc_acquisition(dmr, &g_opts, &g_state, g_state.trunk_cc_freq, 0U);
    rc |= expect(dmr->site_without_cc && dmr->cc_freq_hz == 451000000L, "a revisit parks where the site was found");
    cleanup();
    return rc;
}

/* A clean Capacity Plus group voice LC header (FID 0x10, FLCO 0x04) on slot 0 for TG 42 announcing @p rest. */
static void
cap_plus_voice_lc(unsigned int rest) {
    uint8_t bits[96] = {0};
    const uint32_t fields[][3] = {{2U, 6U, 0x04U}, {8U, 8U, 0x10U}, {40U, 8U, 42U}, {51U, 5U, 0U}, {56U, 16U, 2001U}};
    for (size_t f = 0; f < sizeof fields / sizeof fields[0]; ++f) {
        const uint32_t value = f == 3 ? rest : fields[f][2];
        for (uint32_t i = 0U; i < fields[f][1]; ++i) {
            bits[fields[f][0] + i] = (uint8_t)((value >> (fields[f][1] - 1U - i)) & 1U);
        }
    }
    uint32_t errors = 0U;
    g_state.currentslot = 0;
    g_state.lastsynctype = DSD_SYNC_DMR_BS_VOICE_POS;
    dmr_flco(&g_opts, &g_state, bits, 1U, &errors, 1U);
}

/* A call a Capacity Plus status followed, whose voice LC announces a new rest channel no later status repeats: its
   release goes there, as the no-carrier return would. */
static int
dmr_status_follow_releases_to_the_announced_rest(void) {
    if (setup(0.0f)) {
        cleanup();
        return 1;
    }
    cap_plus_map();
    cap_plus_idle(3U);
    dmr_sm_ctx_t* dmr = dmr_sm_get_ctx();
    g_state.last_vc_sync_time = 0;
    cap_plus_two_calls(3U);
    cap_plus_voice_lc(4U);
    int rc = expect(dmr->state == DMR_SM_TUNED && g_state.dmr_rest_channel == 4, "the voice LC announces rest LSN 4");
    const int returns = g_returns;
    dmr->t_tune_m -= dmr->grant_timeout_s + 0.5;
    dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
    rc |= expect(g_returns == returns + 1 && g_frequency == 453000000L, "the release goes to the announced rest");
    cleanup();
    return rc;
}

/* A settle after an operator move whose superseded probe failed, under a rigctl peer that no longer answers frequency
   reads: the read is not repeated on every tick. */
static int
dmr_settle_read_backs_off(void) {
    if (setup(0.0f)) {
        cleanup();
        return 1;
    }
    aloha(1);
    g_opts.trunk_scan_enabled = 0;
    g_hw_model = 1;
    dmr_sm_ctx_t* dmr = dmr_sm_get_ctx();
    g_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    dmr->t_cc_sync_m -= dmr->cc_grace_s + 1.0;
    dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
    dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
    const uint64_t probe = g_request;
    g_result = DSD_TRUNK_TUNE_RESULT_OK;
    dmr_sm_cold_start_note_retune(dmr, &g_opts, &g_state);
    dsd_trunk_tuning_request_publish(probe, DSD_TRUNK_TUNE_RESULT_FAILED);
    g_query_failed = 1;
    const int queries = g_queries;
    for (int i = 0; i < 5; ++i) {
        dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
    }
    int rc = expect(g_queries - queries <= 1 && dmr->cc_tune_superseded, "a failed read is not repeated per tick");
    cleanup();
    return rc;
}

/* A data call a Capacity Plus status followed with data calls followed and a zero hangtime: accepted data holds it
   while it flows. */
static int
dmr_status_followed_data_holds(void) {
    if (setup(0.0f)) {
        cleanup();
        return 1;
    }
    g_opts.trunk_tune_data_calls = 1;
    cap_plus_map();
    cap_plus_idle(3U);
    dmr_sm_ctx_t* dmr = dmr_sm_get_ctx();
    g_state.last_vc_sync_time = 0;
    cap_plus_two_calls(3U);
    const int returns = g_returns;
    dmr_sm_emit_data_sync(&g_opts, &g_state, 0);
    dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
    int rc = expect(dmr->state == DMR_SM_TUNED && g_returns == returns, "accepted data holds a zero-hangtime follow");
    dmr->slots[0].last_active_m -= 1.0;
    dmr->t_voice_m -= 1.0;
    dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
    rc |= expect(g_returns == returns + 1, "and the call returns once the data stops");
    cleanup();
    return rc;
}

/* After an operator move under rigctl, repeated statuses naming a rest elsewhere whose return is refused read the
   radio once, not per burst. */
static int
dmr_rigctl_read_once_per_generation(void) {
    if (setup(0.0f)) {
        cleanup();
        return 1;
    }
    cap_plus_map();
    cap_plus_idle(1U);
    dmr_sm_ctx_t* dmr = dmr_sm_get_ctx();
    g_opts.trunk_scan_enabled = 0;
    g_frequency = 453000000L;
    dmr_sm_cold_start_note_retune(dmr, &g_opts, &g_state);
    dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
    g_result = DSD_TRUNK_TUNE_RESULT_FAILED;
    const int queries = g_queries;
    for (int i = 0; i < 5; ++i) {
        cap_plus_idle(1U);
    }
    int rc = expect(g_queries - queries <= 1, "the radio is read once per tuning generation");
    cleanup();

    // A peer that stops answering frequency reads is not asked again on every burst.
    if (setup(0.0f)) {
        cleanup();
        return 1;
    }
    cap_plus_map();
    cap_plus_idle(1U);
    dmr = dmr_sm_get_ctx();
    g_opts.trunk_scan_enabled = 0;
    dmr_sm_cold_start_note_retune(dmr, &g_opts, &g_state);
    dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
    g_query_failed = 1;
    const int failed_queries = g_queries;
    for (int i = 0; i < 5; ++i) {
        xpt_csbk(0x0B);
    }
    rc |= expect(g_queries - failed_queries <= 1, "a failed read is not repeated per burst");
    cleanup();
    return rc;
}

/* ---- The XPT rule follows the site the receiver is parked on (issue #960) ---- */

/* A single CSBK of opcode @p o and feature set @p fid with last-block bit @p lb and protect flag @p pf, received with
   sync @p sync, its check passed (@p crc). @p fill goes into its eight data bytes. */
static void
site_csbk(uint8_t o, uint8_t fid, int lb, int pf, int sync, int crc, uint8_t fill) {
    uint8_t bits[196] = {0};
    uint8_t bytes[24] = {0};
    bytes[0] = (uint8_t)((lb ? 0x80U : 0U) | (pf ? 0x40U : 0U) | o);
    bytes[1] = fid;
    DSD_MEMSET(&bytes[2], fill, 8);
    for (int i = 0; i < 80; ++i) {
        bits[i] = (uint8_t)((bytes[i / 8] >> (7 - (i % 8))) & 1);
    }
    g_state.synctype = g_state.lastsynctype = sync;
    dmr_cspdu(&g_opts, &g_state, bits, bytes, (uint32_t)crc, 0);
}

/* A startup hunt whose first probe (451 MHz) finds an XPT site, by CSBK @p opcode. */
static dmr_sm_ctx_t*
park_on_xpt(uint8_t opcode) {
    single_system_cold_start(0);
    dmr_sm_ctx_t* dmr = dmr_sm_get_ctx();
    dmr_cold_start_first_probe(dmr);
    xpt_csbk(opcode);
    dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
    return dmr;
}

/* Every window run out with nothing on the air: how many probes the machine makes. */
static int
probes_when_quiet(dmr_sm_ctx_t* dmr) {
    const int tunes = g_cc_tunes;
    for (int i = 0; i < 4; ++i) {
        g_state.dmr_confidence_lock_m = 0.0;
        if (dmr->cold_start_armed_m > 0.0) {
            dmr->cold_start_armed_m = dsd_decode_now_mono_s() - 30.0;
        }
        expire_acquisition(dmr);
    }
    return g_cc_tunes - tunes;
}

static int
dmr_other_system_ends_the_xpt_rule(void) {
    static const struct {
        uint8_t o;
        uint8_t fid;
        const char* what;
    } k_named[] = {
        {25, 0x00, "C_ALOHA"},
        {40, 0x00, "C_BCAST"},
        {46, 0x00, "P_CLEAR"},
        {47, 0x00, "P_PROTECT"},
        {48, 0x00, "PV_GRANT"},
        {49, 0x00, "TV_GRANT"},
        {50, 0x00, "BTV_GRANT"},
        {51, 0x00, "PD_GRANT"},
        {52, 0x00, "TD_GRANT"},
        {53, 0x00, "PV_GRANT_DX"},
        {54, 0x00, "PD_GRANT_DX"},
        {55, 0x00, "PD_GRANT_MI"},
        {57, 0x00, "C_MOVE"},
        {25, 0x10, "Motorola C_ALOHA"},
        {0x3B, 0x10, "Cap+ neighbours"},
        {0x3E, 0x10, "Cap+ status"},
        {0x01, 0x06, "Con+ neighbours"},
        {0x03, 0x06, "Con+ voice grant"},
        {0x06, 0x06, "Con+ data grant"},
        {0x0C, 0x06, "Con+ termination"},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof k_named / sizeof k_named[0]; ++i) {
        for (uint8_t opcode = 0x0A; opcode <= 0x0B; ++opcode) {
            if (setup(0.0f)) {
                cleanup();
                return 1;
            }
            dmr_sm_ctx_t* dmr = park_on_xpt(opcode);
            char label[128];
            DSD_SNPRINTF(label, sizeof label, "%s: parked on XPT, never hunting", k_named[i].what);
            rc |= expect(dmr->site_without_cc && probes_when_quiet(dmr) == 0, label);
            site_csbk(k_named[i].o, k_named[i].fid, 1, 0, DSD_SYNC_DMR_BS_DATA_POS, 1, 0U);
            DSD_SNPRINTF(label, sizeof label, "%s ends the rule and the hunt goes on", k_named[i].what);
            rc |= expect(!dmr->site_without_cc && probes_when_quiet(dmr) > 0, label);
            cleanup();
        }
    }
    return rc;
}

static int
dmr_other_messages_leave_the_xpt_rule(void) {
    static const struct {
        uint8_t o;
        uint8_t fid;
        int lb;
        int pf;
        int sync;
        int crc;
        const char* what;
    } k_kept[] = {
        {56, 0x00, 1, 0, DSD_SYNC_DMR_BS_DATA_POS, 1, "opcode 56 (BS_Dwn_Act too)"},
        {0x3D, 0x00, 1, 0, DSD_SYNC_DMR_BS_DATA_POS, 1, "a preamble"},
        {4, 0x00, 1, 0, DSD_SYNC_DMR_BS_DATA_POS, 1, "UU_V_Req"},
        {38, 0x00, 1, 0, DSD_SYNC_DMR_BS_DATA_POS, 1, "NACK_Rsp"},
        {28, 0x00, 1, 0, DSD_SYNC_DMR_BS_DATA_POS, 1, "C_AHOY"},
        {25, 0x00, 0, 0, DSD_SYNC_DMR_BS_DATA_POS, 1, "opcode 25 without its last block"},
        {25, 0x10, 0, 0, DSD_SYNC_DMR_BS_DATA_POS, 1, "Motorola opcode 25 without its last block"},
        {25, 0x68, 1, 0, DSD_SYNC_DMR_BS_DATA_POS, 1, "a Hytera opcode 25"},
        {40, 0x68, 1, 0, DSD_SYNC_DMR_BS_DATA_POS, 1, "a Hytera opcode 40"},
        {0x3A, 0x10, 1, 0, DSD_SYNC_DMR_BS_DATA_POS, 1, "Motorola opcode 0x3A"},
        {0x24, 0x10, 1, 0, DSD_SYNC_DMR_BS_DATA_POS, 1, "Motorola opcode 0x24"},
        {49, 0x00, 1, 1, DSD_SYNC_DMR_BS_DATA_POS, 1, "a protected grant"},
        {0x3E, 0x10, 1, 1, DSD_SYNC_DMR_BS_DATA_POS, 1, "a protected Cap+ status"},
        {49, 0x00, 1, 0, DSD_SYNC_DMR_BS_DATA_POS, 0, "a grant that failed its check"},
        {49, 0x00, 1, 0, DSD_SYNC_DMR_MS_DATA, 1, "a radio's opcode 49"},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof k_kept / sizeof k_kept[0]; ++i) {
        if (setup(0.0f)) {
            cleanup();
            return 1;
        }
        dmr_sm_ctx_t* dmr = park_on_xpt(0x0A);
        cap_plus_map();
        site_csbk(k_kept[i].o, k_kept[i].fid, k_kept[i].lb, k_kept[i].pf, k_kept[i].sync, k_kept[i].crc, 0U);
        char label[128];
        DSD_SNPRINTF(label, sizeof label, "%s leaves the XPT site as it is", k_kept[i].what);
        rc |= expect(dmr->site_without_cc && !dmr->cc_confirmed && g_state.trunk_cc_freq == 451000000L
                         && dmr->cc_freq_hz == 451000000L && g_opts.trunk_is_tuned == 0 && probes_when_quiet(dmr) == 0
                         && g_frequency == 451000000L,
                     label);
        cleanup();
    }
    return rc;
}

/* Two excluded messages that do ask for a move, on an XPT site (@p xpt) and, as the control, where they get it: a Hytera
   opcode 40 withdrawing the parked TSCC for another, a protected Capacity Plus status naming another rest channel. */
static int
dmr_actionable_excluded_messages(void) {
    int rc = 0;
    for (int xpt = 0; xpt <= 1; ++xpt) {
        for (int c = 0; c < 2; ++c) {
            if (setup(0.0f)) {
                cleanup();
                return 1;
            }
            cap_plus_map();
            if (c == 0) {
                aloha(1);
            } else {
                cap_plus_idle(1U);
            }
            if (xpt) {
                xpt_csbk(0x0A);
            }
            uint8_t bits[196] = {0};
            uint8_t bytes[24] = {0};
            bytes[0] = (uint8_t)(c == 0 ? 0x80U | 40U : 0x40U | 0x3EU);
            bytes[1] = (uint8_t)(c == 0 ? 0x68U : 0x10U);
            put_csbk_bits(bits, 0U, bytes[0], 8U);
            put_csbk_bits(bits, 8U, bytes[1], 8U);
            if (c == 0) {
                bits[33] = 1U;                     // the first is withdrawn
                put_csbk_bits(bits, 56U, 1U, 12U); // 451 MHz
                put_csbk_bits(bits, 68U, 4U, 12U); // 453 MHz
            } else {
                put_csbk_bits(bits, 16U, 3U, 2U); // one complete status
                put_csbk_bits(bits, 19U, 4U, 5U); // rest LSN 4, 453 MHz
            }
            g_state.synctype = g_state.lastsynctype = DSD_SYNC_DMR_BS_DATA_POS;
            dmr_cspdu(&g_opts, &g_state, bits, bytes, 1, 0);
            char label[96];
            DSD_SNPRINTF(label, sizeof label, "excluded message %d, XPT %d", c, xpt);
            rc |= expect((g_frequency == 453000000L) == !xpt && (g_state.trunk_cc_freq == 453000000L) == !xpt, label);
            cleanup();
        }
    }
    return rc;
}

/* An absolute C_MOVE, assembled from two blocks (whose shape names no origin), is a Tier III site's as well. */
static int
dmr_assembled_mbc_ends_the_xpt_rule(void) {
    if (setup(0.0f)) {
        cleanup();
        return 1;
    }
    const dmr_sm_ctx_t* dmr = park_on_xpt(0x0B);
    uint8_t bits[256] = {0};
    uint8_t bytes[48] = {0};
    bytes[0] = 57;
    put_csbk_bits(bits, 0U, 57U, 8U);
    put_csbk_bits(bits, 44U, 0xFFFU, 12U);
    bytes[12] = 0x80U | 57U;
    put_csbk_bits(bits, 96U, 0x80U | 57U, 8U);
    put_csbk_bits(bits, 118U, 77U, 12U);
    put_csbk_bits(bits, 130U, 461U, 10U);
    put_csbk_bits(bits, 153U, 451U, 10U);
    g_state.synctype = g_state.lastsynctype = DSD_SYNC_DMR_BS_DATA_POS;
    const dmr_cspdu_shape shape = {1U, 1U, 57U, 57U, 1U, 0U, 0U};
    dmr_cspdu_ex(&g_opts, &g_state, bits, bytes, 1U, 0U, &shape);
    const int rc = expect(!dmr->site_without_cc, "an assembled C_MOVE ends the rule");
    cleanup();
    return rc;
}

/* An XPT site status naming a group on LSN 1 or 3 (@p lsn), as the harness's map has them on 451 and 452 MHz. */
static void
xpt_status_call(int lsn, uint8_t tg) {
    uint8_t bits[196] = {0};
    uint8_t bytes[24] = {0};
    bytes[0] = 0x0A;
    bytes[1] = 0x68;
    bytes[2] = (uint8_t)(lsn == 1 ? 0x0CU : 0U); // statuses: two bits an LSN from bit 20
    bytes[3] = (uint8_t)(lsn == 3 ? 0xC0U : 0U);
    bytes[4 + lsn - 1] = tg;
    for (int i = 0; i < 80; ++i) {
        bits[i] = (uint8_t)((bytes[i / 8] >> (7 - (i % 8))) & 1);
    }
    g_state.synctype = g_state.lastsynctype = DSD_SYNC_DMR_BS_DATA_POS;
    dmr_cspdu(&g_opts, &g_state, bits, bytes, 1, 0);
}

/* What is heard anywhere but where the machine is parked changes nothing: on a call it follows, on another machine's
   call, on a scan target with no DMR machine, with trunking off. */
static int
dmr_xpt_heard_elsewhere_changes_nothing(void) {
    int rc = 0;
    for (uint8_t opcode = 0x0A; opcode <= 0x0B; ++opcode) {
        if (setup(0.0f)) {
            cleanup();
            return 1;
        }
        aloha(1);
        dmr_sm_ctx_t* dmr = dmr_sm_get_ctx();
        dmr_sm_emit_group_grant_slot(&g_opts, &g_state, 452000000L, 2, 0, 1001, 2001);
        xpt_csbk(opcode);
        rc |= expect(!dmr->site_without_cc && dmr->state == DMR_SM_TUNED && g_state.trunk_cc_freq == 451000000L,
                     "an XPT message on a followed call keeps the site and its control channel");
        dmr->t_tune_m -= dmr->grant_timeout_s + 0.5;
        dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
        rc |= expect(g_frequency == 451000000L, "and the call returns there");
        cleanup();

        if (setup(0.0f)) {
            cleanup();
            return 1;
        }
        single_system_cold_start(1);
        dmr = dmr_sm_get_ctx();
        g_state.trunk_recovery_protocol = DSD_TRUNK_RECOVERY_P25;
        g_state.trunk_cc_freq = g_state.p25_cc_freq = 851000000L;
        g_opts.trunk_is_tuned = 1;
        g_state.trunk_vc_freq[0] = g_state.trunk_vc_freq[1] = 852000000L;
        g_opts.rtlsdr_center_freq = 852000000U;
        g_frequency = 852000000L;
        cap_plus_map();
        g_state.last_vc_sync_time = 0;
        const int candidates =
            dsd_trunk_cc_candidates_peek(&g_state) ? dsd_trunk_cc_candidates_peek(&g_state)->count : 0;
        xpt_csbk(opcode);
        g_state.last_vc_sync_time = 0;
        xpt_status_call(3, 88U); // a call it would follow from its own parking
        g_state.last_vc_sync_time = 0;
        cap_plus_two_calls(3U);
        const dsd_trunk_cc_candidates* list = dsd_trunk_cc_candidates_peek(&g_state);
        rc |= expect(!dmr->site_without_cc && g_state.trunk_recovery_protocol == DSD_TRUNK_RECOVERY_P25
                         && g_state.trunk_cc_freq == 851000000L && g_state.p25_cc_freq == 851000000L
                         && g_frequency == 852000000L && dmr->state != DMR_SM_TUNED
                         && (list ? list->count : 0) == candidates,
                     "DMR messages on another machine's call take nothing from it");
        cleanup();

        if (setup(0.0f)) {
            cleanup();
            return 1;
        }
        (void)dsd_engine_trunk_scan_control(&g_opts, &g_state, DSD_TRUNK_SCAN_CONTROL_HOLD_TOGGLE);
        aloha(1);
        trunk_scan_test_set_now(20.0);
        dsd_engine_trunk_scan_tick(&g_opts, &g_state);
        trunk_scan_test_set_now(20.3);
        dsd_engine_trunk_scan_tick(&g_opts, &g_state);
        rc |= expect(dsd_engine_trunk_scan_active_dmr_ctx() == NULL, "on a target without a DMR machine");
        const long cc = g_state.trunk_cc_freq;
        xpt_csbk(opcode);
        rc |= expect(!dmr_sm_get_ctx()->site_without_cc && g_state.trunk_cc_freq == cc && !g_opts.trunk_is_tuned,
                     "an XPT message leaves the standalone machine alone");
        cleanup();

        if (setup(0.0f)) {
            cleanup();
            return 1;
        }
        single_system_cold_start(0);
        g_opts.trunk_enable = 0;
        xpt_csbk(opcode);
        rc |= expect(!dmr_sm_get_ctx()->site_without_cc && !g_opts.trunk_is_tuned
                         && g_state.trunk_recovery_protocol == DSD_TRUNK_RECOVERY_UNKNOWN,
                     "with trunking off an XPT message sets no rule and follows nothing");
        rc |= expect(g_state.trunk_cc_freq == 450000000L, "but names the channel shown");
        cleanup();
    }
    return rc;
}

/* An idle XPT status naming free repeater 2 (LSN 3, 452 MHz) as a hunt candidate: for the machine parked on the site,
   never in the list another machine's call, or no trunking at all, leaves to others. */
static int
dmr_xpt_free_repeater_candidate(void) {
    int rc = 0;
    for (int c = 0; c < 3; ++c) { // parked, another machine's call, trunking off
        if (setup(0.0f)) {
            cleanup();
            return 1;
        }
        single_system_cold_start(0);
        cap_plus_map();
        if (c == 1) {
            g_opts.trunk_is_tuned = 1;
            g_state.trunk_vc_freq[0] = g_state.trunk_vc_freq[1] = 450000000L;
        } else if (c == 2) {
            g_opts.trunk_enable = 0;
        }
        uint8_t bits[196] = {0};
        uint8_t bytes[24] = {0x0A, 0x68, 0x20};
        put_csbk_bits(bits, 0U, 0x0A68U, 16U);
        put_csbk_bits(bits, 16U, 2U, 4U);
        g_state.synctype = g_state.lastsynctype = DSD_SYNC_DMR_BS_DATA_POS;
        dmr_cspdu(&g_opts, &g_state, bits, bytes, 1, 0);
        const dsd_trunk_cc_candidates* list = dsd_trunk_cc_candidates_peek(&g_state);
        rc |= expect((list ? list->count : 0) == (c == 0), "an XPT free repeater is a candidate of its own site alone");
        cleanup();
    }
    return rc;
}

/* The trunk scan leaves an idle XPT target at its dwell, and stays for a wanted call on the parked channel of any DMR
   target, from its checked LC to the end of its tail. */
static int
scan_left_dmr_target(double from_s) {
    for (int i = 0; i < 3; ++i) {
        trunk_scan_test_set_now(from_s + (0.3 * i));
        dsd_engine_trunk_scan_tick(&g_opts, &g_state);
        if (dsd_engine_trunk_scan_active_dmr_ctx() == NULL) {
            return 1; // before the rotation comes round to it again
        }
    }
    return 0;
}

static void
parked_voice_lc(uint32_t tg) {
    dsd_call_observation call = {.protocol = DSD_SYNC_DMR_BS_VOICE_POS,
                                 .slot = 0,
                                 .kind = DSD_CALL_KIND_GROUP_VOICE,
                                 .ota_target_id = tg,
                                 .policy_target_id = tg,
                                 .ota_source_id = 2001,
                                 .observed_m = dsd_decode_now_mono_s()};
    (void)dsd_call_state_observe(&g_state, &call, DSD_CALL_BOUNDARY_BEGIN);
    dmr_sm_note_lc_identity(&g_opts, &g_state, 0, DSD_CALL_KIND_GROUP_VOICE, tg, 2001U);
}

static int
dmr_scan_stays_for_a_parked_call(void) {
    int rc = 0;
    for (int site = 0; site < 3; ++site) {     // XPT, a Capacity Plus rest channel, a Tier III control channel
        for (int kind = 0; kind < 4; ++kind) { // idle, a call set up, a call with voice, a call Hold does not want
            if (setup(2.0f)) {
                cleanup();
                return 1;
            }
            (void)dsd_engine_trunk_scan_control(&g_opts, &g_state, DSD_TRUNK_SCAN_CONTROL_HOLD_TOGGLE);
            cap_plus_map();
            if (site == 0) {
                xpt_csbk(0x0A);
            } else if (site == 1) {
                cap_plus_idle(1U);
            } else {
                aloha(1);
            }
            g_state.tg_hold = kind == 3 ? 99U : 0U;
            if (kind != 0) {
                parked_voice_lc(77U);
            }
            if (kind == 2) {
                test_accepted_voice_sync(&g_opts, &g_state, 0);
            }
            char label[96];
            DSD_SNPRINTF(label, sizeof label, "parked call: site %d, case %d", site, kind);
            rc |= expect(scan_left_dmr_target(20.0) == (kind == 0 || kind == 3), label);
            if (kind == 1 || kind == 2) {
                decode_clock_advance_ms(2600U);
                DSD_SNPRINTF(label, sizeof label, "parked call over: site %d, case %d", site, kind);
                rc |= expect(scan_left_dmr_target(30.0), label);
            }
            cleanup();
        }
    }

    // The per-visit cap: suspended while the parked call is the held talkgroup, not for another one.
    for (int held = 0; held <= 1; ++held) {
        if (setup(2.0f)) {
            cleanup();
            return 1;
        }
        g_opts.scan_max_visit_ms = 1000;
        (void)dsd_engine_trunk_scan_control(&g_opts, &g_state, DSD_TRUNK_SCAN_CONTROL_HOLD_TOGGLE);
        aloha(1);
        g_state.tg_hold = held ? 77U : 0U;
        parked_voice_lc(77U);
        test_accepted_voice_sync(&g_opts, &g_state, 0);
        (void)scan_left_dmr_target(22.0); // the visit's clock runs from here
        rc |= expect(scan_left_dmr_target(24.0) == !held,
                     held ? "a held parked call suspends the visit cap" : "another parked call ends at the visit cap");
        cleanup();
    }
    return rc;
}

/* A call heard on the parked XPT channel holds the receiver for two seconds after its voice, or its checked LC, whether
   it is identified or not and whatever came first; data does not; a status naming it retunes nothing. */
static int
dmr_parked_xpt_call_is_not_left(void) {
    static const char* const k_case[] = {"nothing heard",
                                         "a voice LC",
                                         "accepted voice alone",
                                         "data alone",
                                         "a voice LC before the site was known",
                                         "voice before a no-carrier pass",
                                         "a PI header before its call",
                                         "a PI header its vendor's checksum passed"};
    int rc = 0;
    for (int c = 0; c < 8; ++c) {
        if (setup(2.0f)) {
            cleanup();
            return 1;
        }
        dmr_sm_ctx_t* dmr = NULL;
        if (c == 4) {
            single_system_cold_start(0);
            dmr = dmr_sm_get_ctx();
            dmr_cold_start_first_probe(dmr);
            parked_voice_lc(77U);
            xpt_csbk(0x0B);
        } else {
            dmr = park_on_xpt(0x0A);
        }
        cap_plus_map();
        g_opts.trunk_tune_data_calls = 1;
        g_state.last_vc_sync_time = 0;
        if (c == 1) {
            parked_voice_lc(77U);
        } else if (c == 2 || c == 5) {
            test_accepted_voice_sync(&g_opts, &g_state, 0);
        } else if (c == 3) {
            dmr_sm_emit_data_sync(&g_opts, &g_state, 0);
        } else if (c >= 6) {
            g_state.dmr_pi_precall_rx[0] = (uint8_t)(c == 6);
            g_state.dmr_pi_precall_ev[0] =
                (uint8_t)(c == 6 ? DSD_CALL_KID_EVIDENCE_NONE : DSD_CALL_KID_EVIDENCE_UNCHECKED);
            g_state.dmr_pi_precall_m[0] = dsd_decode_now_mono_s();
        }
        if (c == 5) {
            noCarrier(&g_opts, &g_state);
            g_state.last_vc_sync_time = 0;
        }
        const int holds = c != 0 && c != 3;
        char label[128];
        if (holds) {
            g_state.tg_hold = 77U; // a Hold takes the receiver to its call, which is where it already is
            xpt_status_call(1, 77U);
            g_state.tg_hold = 0U;
            DSD_SNPRINTF(label, sizeof label, "%s: a status naming the parked channel tunes nothing", k_case[c]);
            rc |= expect(dmr->state != DMR_SM_TUNED && g_opts.trunk_is_tuned == 0, label);
        }
        xpt_status_call(3, 88U);
        DSD_SNPRINTF(label, sizeof label, "%s: a call elsewhere is %sfollowed", k_case[c], holds ? "not " : "");
        rc |= expect((dmr->state == DMR_SM_TUNED && g_frequency == 452000000L) == !holds, label);
        rc |= expect(dsd_frame_sync_hook_parked_voice_held(&g_opts, &g_state) == holds,
                     "and the symbol profile is held just as long");
        if (holds) {
            decode_clock_advance_ms(2100U);
            xpt_status_call(3, 88U);
            DSD_SNPRINTF(label, sizeof label, "%s: two seconds later it is", k_case[c]);
            rc |= expect(dmr->state == DMR_SM_TUNED && g_frequency == 452000000L, label);
        }
        cleanup();
    }
    return rc;
}

/* Where the receiver returns once the site changed: never to the XPT channel left. */
static int
dmr_xpt_return_moves_with_the_site(void) {
    int rc = 0;
    // The operator moves to B, where a grant is the first message of a Tier III site.
    if (setup(0.0f)) {
        cleanup();
        return 1;
    }
    single_system_cold_start(0);
    aloha(1);
    dmr_sm_ctx_t* dmr = dmr_sm_get_ctx();
    xpt_csbk(0x0B);
    rc |= expect(dmr->site_without_cc && !dmr->cc_confirmed, "an XPT site has no confirmed control channel");
    g_frequency = 453000000L;
    g_opts.rtlsdr_center_freq = 453000000U;
    dmr_sm_cold_start_note_retune(dmr, &g_opts, &g_state);
    rc |= expect(dmr->site_without_cc, "an operator move alone keeps the site");
    site_csbk(49, 0x00, 1, 0, DSD_SYNC_DMR_BS_DATA_POS, 1, 0U);
    rc |= expect(!dmr->site_without_cc && g_state.trunk_cc_freq == 453000000L && dmr->cc_freq_hz == 453000000L,
                 "another system's grant makes its carrier the return");
    cleanup();

    // A tuner that cannot say where it is: no return, and not the old control channel; then the site parks once it can.
    if (setup(0.0f)) {
        cleanup();
        return 1;
    }
    single_system_cold_start(0);
    aloha(1);
    dmr = dmr_sm_get_ctx();
    g_frequency = 453000000L;
    dmr_sm_cold_start_note_retune(dmr, &g_opts, &g_state);
    dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
    g_state.p25_cc_freq = 450000000L; // an earlier owner's name for the old channel
    g_query_failed = 1;
    const int queries = g_queries;
    for (int i = 0; i < 5; ++i) {
        xpt_csbk(0x0B);
    }
    rc |= expect(dmr->site_without_cc && g_state.trunk_cc_freq == 0 && g_state.p25_cc_freq == 0 && dmr->cc_freq_hz == 0
                     && !dmr->cc_confirmed,
                 "an unreadable frequency leaves no return");
    rc |= expect(g_queries - queries <= 1, "and is not read again by every burst");
    rc |= expect(probes_when_quiet(dmr) == 0, "nor hunted from");
    g_query_failed = 0;
    dmr->rx_query_retry_m = 0.0;
    dmr_preamble();
    rc |= expect(g_state.trunk_cc_freq == 0, "nor named by a message that is not the site's");
    xpt_csbk(0x0B);
    rc |= expect(g_state.trunk_cc_freq == 453000000L && dmr->cc_freq_hz == 453000000L, "until it is read");
    cleanup();

    // A replaced map forgets the parking as every return, unless another protocol owns it since.
    for (int owner = 0; owner <= 1; ++owner) {
        if (setup(0.0f)) {
            cleanup();
            return 1;
        }
        dmr = park_on_xpt(0x0B);
        g_state.p25_cc_freq = 451000000L;
        if (owner) {
            g_state.trunk_recovery_protocol = DSD_TRUNK_RECOVERY_NXDN;
        }
        dmr_sm_note_system_replaced(dmr, &g_state);
        const long want = owner ? 451000000L : 0L;
        rc |= expect(!dmr->site_without_cc && dmr->cc_freq_hz == 0 && g_state.trunk_cc_freq == want
                         && g_state.p25_cc_freq == want,
                     owner ? "another owner's return stays" : "the XPT parking is no return any more");
        cleanup();
    }
    return rc;
}

/* A grant of opcode @p o, feature set @p fid, for channel 2 (452 MHz in the harness's map) and TG @p tg, as a Tier III
   grant or a Connect Plus voice grant lays it out, received with sync @p sync, protected or not. */
static void
grant_csbk(uint8_t o, uint8_t fid, int pf, int sync, uint8_t tg) {
    uint8_t bits[196] = {0};
    uint8_t bytes[24] = {0};
    bytes[0] = (uint8_t)(0x80U | (pf ? 0x40U : 0U) | o);
    bytes[1] = fid;
    bytes[7] = tg;
    if (fid == 0x06) {
        bytes[8] = 0x20;
        bytes[9] = 2;
    } else {
        bytes[3] = 0x20;
        bytes[6] = tg;
    }
    for (int i = 0; i < 80; ++i) {
        bits[i] = (uint8_t)((bytes[i / 8] >> (7 - (i % 8))) & 1);
    }
    g_state.synctype = g_state.lastsynctype = sync;
    dmr_cspdu(&g_opts, &g_state, bits, bytes, 1, 0);
}

/* While the XPT rule stands, a grant or a clear of another system touches neither the tuner nor a followed XPT call. */
static int
dmr_other_system_leaves_xpt_calls_alone(void) {
    static const struct {
        uint8_t o;
        uint8_t fid;
        int pf;
        int sync;
    } k_grants[] = {{56, 0x00, 0, DSD_SYNC_DMR_BS_DATA_POS},
                    {49, 0x00, 0, DSD_SYNC_DMR_MS_DATA},
                    {0x03, 0x06, 1, DSD_SYNC_DMR_BS_DATA_POS}};

    int rc = 0;
    for (size_t i = 0; i < sizeof k_grants / sizeof k_grants[0]; ++i) {
        if (setup(2.0f)) {
            cleanup();
            return 1;
        }
        const dmr_sm_ctx_t* dmr = park_on_xpt(0x0B);
        cap_plus_map();
        g_opts.trunk_tune_data_calls = 1;
        g_state.last_vc_sync_time = 0;
        grant_csbk(k_grants[i].o, k_grants[i].fid, k_grants[i].pf, k_grants[i].sync, 77U);
        rc |= expect(dmr->site_without_cc && dmr->state != DMR_SM_TUNED && g_frequency == 451000000L,
                     "a grant that proves no other system does not leave the XPT site");
        cleanup();
    }
    for (int c = 0; c < 3; ++c) { // a Tier III clear of the call, a Connect Plus termination, a Tier III grant
        if (setup(2.0f)) {
            cleanup();
            return 1;
        }
        const dmr_sm_ctx_t* dmr = park_on_xpt(0x0B);
        cap_plus_map();
        g_state.last_vc_sync_time = 0;
        xpt_status_call(3, 77U);
        rc |= expect(dmr->state == DMR_SM_TUNED && g_frequency == 452000000L, "an XPT call is followed");
        test_accepted_voice_sync(&g_opts, &g_state, 0);
        g_state.dmrburstL = g_state.dmrburstR = 9;
        if (c == 0) {
            uint8_t bits[196] = {0};
            uint8_t bytes[24] = {0x80U | 46U};
            put_csbk_bits(bits, 0U, bytes[0], 8U);
            bits[31] = 1U; // a talkgroup's
            put_csbk_bits(bits, 32U, 77U, 24U);
            dmr_cspdu(&g_opts, &g_state, bits, bytes, 1, 0);
        } else if (c == 1) {
            site_csbk(0x0C, 0x06, 1, 0, DSD_SYNC_DMR_BS_DATA_POS, 1, 0U);
        } else {
            grant_csbk(49, 0x00, 0, DSD_SYNC_DMR_BS_DATA_POS, 88U); // another call on the followed slot
        }
        rc |= expect(dmr->state == DMR_SM_TUNED && g_frequency == 452000000L && dmr->slots[0].voice_active
                         && dmr->vc_tg == 77,
                     "another system's message on a followed XPT call ends nothing");
        cleanup();
    }
    return rc;
}

/* What counts for a parked call's stay: the wanted call's own voice, through a loss of its signal and a heal, and not
   data, nor the bookkeeping of a call whose voice is over. */
static int
dmr_scan_parked_call_evidence(void) {
    int rc = 0;
    for (int c = 0; c < 5; ++c) {
        if (setup(c == 2 ? 0.5f : 2.0f)) {
            cleanup();
            return 1;
        }
        const dmr_sm_ctx_t* dmr = dmr_sm_get_ctx();
        aloha(1);
        g_opts.trunk_tune_data_calls = 1;
        int stays = 1;
        if (c != 4) {
            parked_voice_lc(77U);
        }
        if (c == 0) { // the signal goes: the tail runs on
            test_accepted_voice_sync(&g_opts, &g_state, 0);
            noCarrier(&g_opts, &g_state);
            decode_clock_advance_ms(1000U);
        } else if (c == 1) { // data alone does not carry the call on
            test_accepted_voice_sync(&g_opts, &g_state, 0);
            for (int i = 0; i < 5; ++i) {
                decode_clock_advance_ms(600U);
                dmr_sm_emit_data_sync(&g_opts, &g_state, 0);
            }
            stays = 0;
        } else if (c == 2) { // half a second of hangtime, whatever still updates the call's record
            test_accepted_voice_sync(&g_opts, &g_state, 0);
            decode_clock_advance_ms(700U);
            (void)dsd_call_state_update_media(&g_state, 0, 1, dsd_decode_now_mono_s());
            stays = 0;
        } else if (c == 3) { // a loss heals into another epoch of the same transmission: its header holds again
            decode_clock_advance_ms(100U);
            (void)dsd_call_state_end_ex(&g_state, 0, dsd_decode_now_mono_s(), DSD_CALL_END_SYNC_LOSS);
            decode_clock_advance_ms(100U);
            parked_voice_lc(77U);
        } else { // named while the machine had begun to hunt, still on the channel
            dmr_sm_ctx_t* hunting = dmr_sm_get_ctx();
            hunting->state = DMR_SM_HUNTING;
            parked_voice_lc(77U);
            hunting->state = DMR_SM_ON_CC;
        }
        char label[64];
        DSD_SNPRINTF(label, sizeof label, "parked call evidence, case %d", c);
        rc |= expect(dmr_sm_resident_call(dmr, &g_opts, &g_state) == stays, label);
        cleanup();
    }
    return rc;
}

/* Voice heard on one channel says nothing of the next: a probe elsewhere, or a scan target without a DMR machine. */
static int
dmr_heard_voice_stays_with_its_channel(void) {
    // Voice on the start frequency, which no tune of the machine's named, then the startup hunt's first probe.
    if (setup(12.0f)) {
        cleanup();
        return 1;
    }
    single_system_cold_start(0);
    g_opts.rigctl_sent_freq_hz = 0;
    test_accepted_voice_sync(&g_opts, &g_state, 0);
    int rc =
        expect(dsd_frame_sync_hook_parked_voice_held(&g_opts, &g_state), "voice holds the start frequency's profile");
    dmr_cold_start_first_probe(dmr_sm_get_ctx());
    rc |= expect(g_frequency == 451000000L && !dsd_frame_sync_hook_parked_voice_held(&g_opts, &g_state),
                 "the first probe starts without it");
    cleanup();

    if (setup(12.0f)) {
        cleanup();
        return 1;
    }
    single_system_cold_start(0);
    aloha(1);
    dmr_sm_ctx_t* dmr = dmr_sm_get_ctx();
    test_accepted_voice_sync(&g_opts, &g_state, 0);
    rc |= expect(dsd_frame_sync_hook_parked_voice_held(&g_opts, &g_state), "voice holds the parked channel's profile");
    expire_acquisition(dmr);
    rc |= expect(g_frequency == 451000000L && !dsd_frame_sync_hook_parked_voice_held(&g_opts, &g_state),
                 "a probe of another channel starts without it");
    cleanup();

    if (setup(12.0f)) {
        cleanup();
        return 1;
    }
    (void)dsd_engine_trunk_scan_control(&g_opts, &g_state, DSD_TRUNK_SCAN_CONTROL_HOLD_TOGGLE);
    aloha(1);
    rc |= expect(scan_left_dmr_target(20.0), "the scan goes on to a target without a DMR machine");
    dmr = dmr_sm_get_ctx(); // a conventional DMR row's voice, on the standalone machine
    dmr->heard_voice_m = dsd_decode_now_mono_s();
    dmr->heard_voice_hz = 0;
    dmr->heard_voice_generation = dsd_trunk_tuning_generation();
    dmr->cc_rx_freq_hz = 0;
    dmr->hangtime_s = 12.0;
    g_opts.rigctl_sent_freq_hz = 0;
    rc |= expect(!dsd_frame_sync_hook_parked_voice_held(&g_opts, &g_state), "where no DMR voice holds anything");
    g_opts.trunk_scan_enabled = 0;
    rc |= expect(dsd_frame_sync_hook_parked_voice_held(&g_opts, &g_state), "as it would for a DMR session");
    g_opts.trunk_scan_enabled = 1;
    cleanup();
    return rc;
}

/* A parked call is the transmission its LC opened, held by its own voice: what a stale burst, a terminator before any
   voice, a healing header or a forgotten colour code do to it. */
static int
dmr_parked_call_is_its_own_transmission(void) {
    int rc = 0;
    for (int c = 0; c < 6; ++c) {
        if (setup(c >= 3 ? 2.0f : 0.5f)) {
            cleanup();
            return 1;
        }
        const dmr_sm_ctx_t* dmr = dmr_sm_get_ctx();
        aloha(1);
        if (c == 5) {
            g_state.dmr_color_code = 7;
        }
        if (c == 3) {
            (void)dsd_receive_edit_parse(&g_opts.receive, DSD_RECEIVE_DCC, 1, "7", "", "", NULL, 0);
            g_state.dmr_color_code = 7;
        }
        int stays = 1;
        if (c == 4) { // joined late: its voice came before the LC inside it, and it ends right after
            dsd_call_observation call = {.protocol = DSD_SYNC_DMR_BS_VOICE_POS,
                                         .slot = 0,
                                         .kind = DSD_CALL_KIND_VOICE,
                                         .observed_m = dsd_decode_now_mono_s()};
            (void)dsd_call_state_observe(&g_state, &call, DSD_CALL_BOUNDARY_BEGIN);
            test_accepted_voice_sync(&g_opts, &g_state, 0);
            call.kind = DSD_CALL_KIND_GROUP_VOICE;
            call.ota_target_id = call.policy_target_id = 77U;
            (void)dsd_call_state_observe(&g_state, &call, DSD_CALL_BOUNDARY_CONTINUE);
            dmr_sm_note_lc_identity(&g_opts, &g_state, 0, DSD_CALL_KIND_GROUP_VOICE, 77U, 2001U);
            decode_clock_advance_ms(100U);
            (void)dsd_call_state_end_ex(&g_state, 0, dsd_decode_now_mono_s(), DSD_CALL_END_TERMINATOR);
            decode_clock_advance_ms(500U);
        } else {
            parked_voice_lc(77U);
        }
        if (c == 4) {
            // judged below
        } else if (c == 0) { // another call's LC, then a sync that brings no new voice
            test_accepted_voice_sync(&g_opts, &g_state, 0);
            decode_clock_advance_ms(600U);
            parked_voice_lc(88U);
            dmr_sm_emit_voice_sync(&g_opts, &g_state, 0);
        } else if (c == 1) { // over before its first voice
            decode_clock_advance_ms(100U);
            (void)dsd_call_state_end_ex(&g_state, 0, dsd_decode_now_mono_s(), DSD_CALL_END_TERMINATOR);
            decode_clock_advance_ms(100U);
            stays = 0;
        } else if (c == 2) { // a healing header is no voice: the tail still runs from the last
            test_accepted_voice_sync(&g_opts, &g_state, 0);
            decode_clock_advance_ms(200U);
            (void)dsd_call_state_end_ex(&g_state, 0, dsd_decode_now_mono_s(), DSD_CALL_END_SYNC_LOSS);
            decode_clock_advance_ms(100U);
            parked_voice_lc(77U);
            decode_clock_advance_ms(300U);
            stays = 0;
        } else if (c == 5) { // another repeater answers on the frequency
            test_accepted_voice_sync(&g_opts, &g_state, 0);
            (void)dsd_call_state_end_ex(&g_state, 0, dsd_decode_now_mono_s(), DSD_CALL_END_TERMINATOR);
            g_state.dmr_color_code = 8;
            stays = 0;
        } else { // admitted by its colour code, which the loss of its signal forgets
            test_accepted_voice_sync(&g_opts, &g_state, 0);
            noCarrier(&g_opts, &g_state);
            decode_clock_advance_ms(500U);
        }
        char label[64];
        DSD_SNPRINTF(label, sizeof label, "a parked call's own transmission, case %d", c);
        rc |= expect(dmr_sm_resident_call(dmr, &g_opts, &g_state) == stays, label);
        cleanup();
    }
    return rc;
}

/* A wanted parked call keeps the recovery's probes off through its hangtime, and data keeps nothing. */
static int
dmr_no_probe_leaves_a_parked_call(void) {
    if (setup(6.0f)) {
        cleanup();
        return 1;
    }
    aloha(1);
    dmr_sm_ctx_t* dmr = dmr_sm_get_ctx();
    parked_voice_lc(77U);
    test_accepted_voice_sync(&g_opts, &g_state, 0);
    dmr->cc_acquiring = 1;
    dmr->cc_acquire_start_m = dsd_decode_now_mono_s();
    const int tunes = g_cc_tunes;
    for (int i = 0; i < 5; ++i) {
        decode_clock_advance_ms(1000U);
        dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
    }
    int rc = expect(g_cc_tunes == tunes, "no probe within the parked call's hangtime");
    for (int i = 0; i < 5; ++i) {
        decode_clock_advance_ms(1000U);
        dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
    }
    rc |= expect(g_cc_tunes > tunes, "the recovery goes on after it");
    cleanup();
    return rc;
}

/* The busy view of a call on the parked XPT channel, at rest after a startup hunt or not: a held call being set up is
   held already, a higher priority takes the receiver past the dwell, and data never keeps it. */
static int
dmr_parked_xpt_busy_view(void) {
    int rc = 0;
    for (int at_rest = 0; at_rest <= 1; ++at_rest) {
        for (int c = 0; c < 3; ++c) {
            if (setup(2.0f)) {
                cleanup();
                return 1;
            }
            dmr_sm_ctx_t* dmr = NULL;
            if (at_rest) {
                dmr = park_on_xpt(0x0B);
            } else {
                xpt_csbk(0x0B);
                dmr = dmr_sm_get_ctx();
            }
            cap_plus_map();
            g_opts.trunk_tune_data_calls = 1;
            g_state.last_vc_sync_time = 0;
            parked_voice_lc(77U);
            int follows = 0;
            if (c == 0) { // Hold on the call just named, which a status shows elsewhere as well
                g_state.tg_hold = 77U;
                xpt_status_call(3, 77U);
            } else if (c == 1) { // data alone for longer than any window
                for (int i = 0; i < 8; ++i) {
                    decode_clock_advance_ms(600U);
                    dmr_sm_emit_data_sync(&g_opts, &g_state, 0);
                }
                xpt_status_call(3, 88U);
                follows = 1;
            } else { // a preempting group of higher priority
                dsd_tg_policy_entry row;
                (void)dsd_tg_policy_make_exact_entry(88U, "A", "high", DSD_TG_POLICY_SOURCE_IMPORTED, &row);
                row.priority = 70;
                row.preempt = 1;
                (void)dsd_tg_policy_upsert_exact(&g_state, &row, DSD_TG_POLICY_UPSERT_REPLACE_FIRST);
                for (int i = 0; i < 6; ++i) {
                    test_accepted_voice_sync(&g_opts, &g_state, 0);
                    decode_clock_advance_ms(200U);
                }
                xpt_status_call(3, 88U);
                follows = 1;
            }
            char label[64];
            DSD_SNPRINTF(label, sizeof label, "parked XPT busy view: at rest %d, case %d", at_rest, c);
            rc |= expect((dmr->state == DMR_SM_TUNED && g_frequency == 452000000L) == follows, label);
            cleanup();
        }
    }
    return rc;
}

/* A wanted call on the parked channel holds it against a Capacity Plus rest channel announced elsewhere, until its time
   is up; one lost and heard again before any LC is still the held call. */
static int
dmr_parked_call_defers_a_rest_move(void) {
    if (setup(2.0f)) {
        cleanup();
        return 1;
    }
    cap_plus_map();
    cap_plus_idle(1U);
    const dmr_sm_ctx_t* dmr = dmr_sm_get_ctx();
    parked_voice_lc(77U);
    test_accepted_voice_sync(&g_opts, &g_state, 0);
    cap_plus_idle(4U);
    int rc = expect(g_frequency == 451000000L && dmr->state == DMR_SM_ON_CC, "the rest channel waits for the call");
    decode_clock_advance_ms(2100U);
    cap_plus_idle(4U);
    rc |= expect(g_frequency == 453000000L, "and the next status moves to it");
    cleanup();

    if (setup(2.0f)) {
        cleanup();
        return 1;
    }
    xpt_csbk(0x0B);
    cap_plus_map();
    dmr = dmr_sm_get_ctx();
    g_state.last_vc_sync_time = 0;
    g_state.tg_hold = 77U;
    parked_voice_lc(77U);
    for (int n = 0; n < 12; ++n) { // a long call: its LC is older than a setup may take
        test_accepted_voice_sync(&g_opts, &g_state, 0);
        decode_clock_advance_ms(200U);
    }
    (void)dsd_call_state_end_ex(&g_state, 0, dsd_decode_now_mono_s(), DSD_CALL_END_SYNC_LOSS);
    dmr_sm_tick_ctx(dmr_sm_get_ctx(), &g_opts, &g_state);
    decode_clock_advance_ms(100U);
    test_accepted_voice_sync(&g_opts, &g_state, 0); // a burst is synced before its voice reopens the call
    const dsd_call_observation again = {.protocol = DSD_SYNC_DMR_BS_VOICE_POS,
                                        .slot = 0,
                                        .kind = DSD_CALL_KIND_VOICE,
                                        .observed_m = dsd_decode_now_mono_s()};
    (void)dsd_call_state_observe(&g_state, &again, DSD_CALL_BOUNDARY_CONTINUE);
    rc |= expect(dmr_sm_resident_call(dmr, &g_opts, &g_state), "a healed call is held by the burst that healed it");
    xpt_status_call(3, 77U);
    rc |= expect(dmr->state != DMR_SM_TUNED && g_frequency == 451000000L,
                 "a held call heard again is not left for itself");
    dmr_sm_tick_ctx(dmr_sm_get_ctx(), &g_opts, &g_state);
    (void)dsd_call_state_end_ex(&g_state, 0, dsd_decode_now_mono_s(), DSD_CALL_END_TERMINATOR);
    decode_clock_advance_ms(1800U); // past the last voice before the loss
    rc |= expect(dmr_sm_resident_call(dmr, &g_opts, &g_state), "and has its tail, though it ends right after");
    cleanup();
    return rc;
}

/* DMR mono plays one slot: on a parked XPT channel the wanted call's, whichever slot it is on. */
static int
dmr_parked_xpt_mono_slot(void) {
    if (setup(2.0f)) {
        cleanup();
        return 1;
    }
    xpt_csbk(0x0B);
    g_opts.dmr_mono = 1;
    int rc = expect(g_state.dmr_mono_slot == 0, "mono starts on slot 1");
    for (int slot = 1; slot >= 0; --slot) {
        dsd_call_observation call = {.protocol = DSD_SYNC_DMR_BS_VOICE_POS,
                                     .slot = (uint8_t)slot,
                                     .kind = DSD_CALL_KIND_GROUP_VOICE,
                                     .ota_target_id = 77U,
                                     .policy_target_id = 77U,
                                     .ota_source_id = 2001U,
                                     .observed_m = dsd_decode_now_mono_s()};
        (void)dsd_call_state_observe(&g_state, &call, DSD_CALL_BOUNDARY_BEGIN);
        dmr_sm_note_lc_identity(&g_opts, &g_state, slot, DSD_CALL_KIND_GROUP_VOICE, 77U, 2001U);
        rc |= expect(g_state.dmr_mono_slot == slot, "mono plays the wanted parked call's slot");
        g_state.dmr_confidence_voice_open[slot] = 1;
        test_accepted_voice_sync(&g_opts, &g_state, slot);
        (void)dsd_call_state_end_ex(&g_state, (uint8_t)slot, dsd_decode_now_mono_s(), DSD_CALL_END_TERMINATOR);
        decode_clock_advance_ms(100U); // the next call starts within this one's hangtime
    }
    g_state.dmr_mono_slot = 1;
    aloha(1);
    rc |= expect(g_state.dmr_mono_slot == 0, "the site's end gives mono its default slot back");
    cleanup();
    return rc;
}

/* A replaced map or a RadioReference apply, then Return to CC in the same drain: the XPT channel is no return any more. */
static int
dmr_replaced_system_command_forgets_the_parking(void) {
    int rc = 0;
    for (int rr = 0; rr <= 1; ++rr) {
        if (setup(0.0f)) {
            cleanup();
            return 1;
        }
        const dmr_sm_ctx_t* dmr = park_on_xpt(0x0B);
        parked_voice_lc(77U);
        test_accepted_voice_sync(&g_opts, &g_state, 0);
        g_state.dmr_mono_slot = 1;
        dsd_app_frontend_runtime_start(&g_opts, &g_state);
        if (rr) {
            dsd_app_rr_apply_payload apply;
            DSD_MEMSET(&apply, 0, sizeof apply);
            apply.trunking = 1;
            apply.decode_mode = (int32_t)DSDCFG_MODE_DMR;
            rc |= expect(dsd_app_command_set_rr_apply(&apply) > 0, "RR apply queued");
        } else {
            rc |=
                expect(dsd_app_command_set_string(DSD_APP_CMD_IMPORT_CHANNEL_MAP, g_channels) > 0, "map import queued");
        }
        rc |= expect(dsd_app_command_action(DSD_APP_CMD_RETURN_CC) > 0, "return queued");
        const int returns = g_returns;
        const int tunes = g_cc_tunes;
        g_frequency = 453000000L; // turned by hand, which nothing announced
        (void)dsd_app_drain_cmds(&g_opts, &g_state);
        rc |= expect(!dmr->site_without_cc && g_state.trunk_cc_freq != 451000000L && g_state.p25_cc_freq != 451000000L
                         && g_returns == returns && g_cc_tunes == tunes && !dmr_sm_voice_heard(&g_opts, &g_state, 2.0)
                         && g_state.dmr_mono_slot == 0,
                     rr ? "an RR apply leaves no XPT return" : "a map import leaves no XPT return");
        aloha(1);
        rc |= expect(g_state.trunk_cc_freq == 453000000L, "and the new system's control channel is where the rig is");
        dsd_app_frontend_runtime_stop();
        cleanup();
    }
    return rc;
}

/* P25 took the receiver from a DMR call, and owns recovery when it is back: a DMR call heard then is the parked
   channel's, not the old follow's. Nor does a message that ends no rule name the parked channel a TSCC. */
static int
dmr_parked_call_after_a_foreign_follow(int first) {
    if (setup(2.0f)) {
        cleanup();
        return 1;
    }
    single_system_cold_start(1);
    aloha(1);
    xpt_csbk(0x0B);
    dmr_sm_ctx_t* dmr = dmr_sm_get_ctx();
    cap_plus_map();
    const long home = g_frequency;
    g_state.last_vc_sync_time = 0;
    xpt_status_call(3, 66U);
    int rc = expect(dmr->state == DMR_SM_TUNED, "an XPT call is followed");
    g_state.trunk_vc_freq[0] = g_state.trunk_vc_freq[1] = 453000000L; // P25 takes the receiver
    g_state.trunk_recovery_protocol = DSD_TRUNK_RECOVERY_P25;
    g_opts.trunk_is_tuned = 0; // and brings it back
    g_state.trunk_vc_freq[0] = g_state.trunk_vc_freq[1] = 0;
    g_frequency = home;
    g_state.last_vc_sync_time = 0;
    if (first == 2) { // a PI header, whose status comes before its call
        g_state.dmr_pi_precall_rx[0] = 1U;
        g_state.dmr_pi_precall_m[0] = dsd_decode_now_mono_s();
        decode_clock_advance_ms(60U);
        xpt_status_call(3, 88U);
        rc |=
            expect(dmr->state != DMR_SM_TUNED && g_frequency == home, "a call its PI announces on return is not left");
    }
    if (first == 1) { // the first thing heard there is voice, not yet named, else the call's LC
        test_accepted_voice_sync(&g_opts, &g_state, 0);
        dsd_call_snapshot call;
        rc |= expect(dmr->state != DMR_SM_TUNED
                         && (dsd_call_state_get(&g_state, 0, &call) <= 0 || call.ota_target_id != 66U),
                     "voice heard on return is not the old grant's");
    }
    parked_voice_lc(77U);
    xpt_status_call(3, 88U);
    rc |= expect(dmr->state != DMR_SM_TUNED && g_frequency == home, "the call heard on return is not left");
    g_opts.audio_in_type = AUDIO_IN_RTL; // a radio input, whose centre names the channel
    g_opts.rtlsdr_center_freq = (uint32_t)home;
    site_csbk(25, 0x68, 1, 0, DSD_SYNC_DMR_BS_DATA_POS, 1, 0U);
    rc |= expect(dmr->site_without_cc && dmr_t3_cc_confirmed_hz(&g_state) == 0
                     && (g_state.rx_id.valid & DSD_RXID_CC_FREQ) == 0U,
                 "an XPT channel is no control channel");
    aloha(1); // which one that ends the rule does name
    rc |= expect(!dmr->site_without_cc && dmr_t3_cc_confirmed_hz(&g_state) == home
                     && (g_state.rx_id.valid & DSD_RXID_CC_FREQ) != 0U,
                 "a Tier III control channel is one");
    cleanup();
    return rc;
}

static int
dmr_parked_pi_after_a_foreign_follow(void) {
    return dmr_parked_call_after_a_foreign_follow(2);
}

/* What a replaced system leaves to the next one: no PI an old follow would bring back, no unfinished return to its
   parking, and no channel no one could read; and a follow is no one else's for a grant only shown. */
static int
dmr_replaced_system_starts_over(void) {
    int rc = 0;
    for (int c = 0; c < 4; ++c) {
        if (setup(2.0f)) {
            cleanup();
            return 1;
        }
        single_system_cold_start(0);
        dmr_sm_ctx_t* dmr = dmr_sm_get_ctx();
        cap_plus_map();
        aloha(1);
        xpt_csbk(0x0B);
        g_state.last_vc_sync_time = 0;
        if (c == 0) { // the PI came during the old follow, which ends after the system was replaced
            g_state.last_vc_sync_time = 0;
            xpt_status_call(3, 66U);
            decode_clock_advance_ms(100U);
            g_state.dmr_pi_precall_rx[0] = 1U;
            g_state.dmr_pi_precall_m[0] = dsd_decode_now_mono_s();
            decode_clock_advance_ms(100U);
            dmr_sm_note_system_replaced(dmr, &g_state);
            g_opts.trunk_is_tuned = 0;
            g_state.trunk_vc_freq[0] = g_state.trunk_vc_freq[1] = 0;
            dmr_sm_retire_superseded_follow(&g_opts, &g_state);
            rc |= expect(!dmr_sm_voice_heard(&g_opts, &g_state, 2.0), "a replaced system's PI stays gone");
        } else if (c == 1) { // replaced while the return to the parking was being listened to
            dmr_sm_begin_cc_acquisition(dmr, &g_opts, &g_state, g_state.trunk_cc_freq, 0U);
            g_frequency = 454000000L; // turned by hand
            dmr_sm_note_system_replaced(dmr, &g_state);
            aloha(1);
            rc |= expect(dmr->cc_confirmed && dmr->cc_freq_hz == 454000000L && g_state.trunk_cc_freq == 454000000L,
                         "the new system's control channel is confirmed at once");
        } else if (c == 2) { // not the machine's to forget: trunking off during a follow, and a grant shown meanwhile
            xpt_status_call(3, 66U);
            g_state.p25_vc_freq[0] = g_state.p25_vc_freq[1] = 452000000L; // as every accepted tune names it
            g_opts.trunk_enable = 0;
            g_state.trunk_vc_freq[0] = g_state.trunk_vc_freq[1] = 453000000L;
            g_opts.trunk_enable = 1;
            dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
            rc |= expect(dmr->state == DMR_SM_TUNED && !dmr_sm_foreign_follow(&g_opts, &g_state),
                         "a grant only shown takes no follow over");
        } else { // another system, on a channel the rig cannot name just now
            g_frequency = 453000000L;
            g_query_failed = 1;
            site_csbk(49, 0x00, 1, 0, DSD_SYNC_DMR_BS_DATA_POS, 1, 0U);
            rc |=
                expect(g_state.trunk_cc_freq == 0 && dmr->cc_freq_hz == 0, "a site change no one can place names none");
            g_query_failed = 0;
            dmr->rx_query_retry_m = 0.0;
            aloha(1);
            rc |= expect(g_state.trunk_cc_freq == 453000000L && dmr->cc_confirmed, "until it is read");
        }
        cleanup();
    }
    return rc;
}

/* A channel only shown while trunking was off is no return of the system trunked next: while the machine has no control
   channel of its own, a Tier III or Connect Plus grant returns to where it was heard. One the machine confirmed stays. */
static int
dmr_shown_channel_is_no_return(void) {
    int rc = 0;
    for (int c = 0; c < 4; ++c) { // Tier III on RTL and on rigctl, Connect Plus, a confirmed control channel
        if (setup(2.0f)) {
            cleanup();
            return 1;
        }
        single_system_cold_start(0);
        dmr_sm_ctx_t* dmr = dmr_sm_get_ctx();
        cap_plus_map();
        g_opts.use_rigctl = c == 1;
        g_opts.audio_in_type = c == 1 ? AUDIO_IN_UDP : AUDIO_IN_RTL;
        if (c == 3) {
            aloha(1);
        } else {
            g_opts.trunk_enable = 0;
            xpt_csbk(0x0B);
            dmr_sm_note_system_replaced(dmr, &g_state); // an import, which tunes its system's channel
        }
        rc |= expect(g_state.trunk_cc_freq == 450000000L, "the channel heard is shown");
        g_frequency = 451000000L;
        g_opts.rtlsdr_center_freq = 451000000U;
        dmr_sm_cold_start_note_retune(dmr, &g_opts, &g_state);
        g_opts.trunk_enable = 1;
        grant_csbk(c == 2 ? 0x03 : 49, c == 2 ? 0x06 : 0x00, 0, DSD_SYNC_DMR_BS_DATA_POS, 88U);
        rc |= expect(dmr->state == DMR_SM_TUNED, "the grant heard there is followed");
        rc |= expect(g_state.trunk_cc_freq == (c == 3 ? 450000000L : 451000000L),
                     c == 3 ? "a confirmed control channel stays the return" : "and returns to where it was heard");
        cleanup();
    }
    return rc;
}

/* A follow another machine's tune took the receiver from is no follow: the first XPT message after that machine's return
   is judged where the receiver is parked. One the other machine only talked about stands. */
static int
dmr_superseded_follow_is_dropped(void) {
    if (setup(0.0f)) {
        cleanup();
        return 1;
    }
    single_system_cold_start(1);
    aloha(1);
    dmr_sm_ctx_t* dmr = dmr_sm_get_ctx();
    const long home = g_state.trunk_cc_freq;
    dmr_sm_emit_group_grant_slot(&g_opts, &g_state, 452000000L, 2, 0, 1001, 2001);
    g_state.trunk_recovery_protocol = DSD_TRUNK_RECOVERY_P25; // a grant P25 named and did not follow
    dmr_preamble();
    int rc = expect(dmr->state == DMR_SM_TUNED && g_state.trunk_recovery_protocol == DSD_TRUNK_RECOVERY_DMR,
                    "an owner's name alone supersedes no follow");
    g_state.trunk_vc_freq[0] = g_state.trunk_vc_freq[1] = 453000000L; // P25 follows elsewhere
    g_frequency = 453000000L;
    const int returns = g_returns;
    g_state.trunk_sm_force_release = 1; // a release of the old follow the tuner deferred
    dmr->t_tune_m -= 30.0;
    dmr_sm_tick_ctx(dmr, &g_opts, &g_state);
    rc |= expect(g_returns == returns && g_frequency == 453000000L && g_state.trunk_sm_force_release == 0,
                 "the DMR deadlines take nothing from the other machine's call");
    dmr->state = DMR_SM_TUNED;
    dmr->vc_freq_hz = 452000000L;
    g_state.trunk_recovery_protocol = DSD_TRUNK_RECOVERY_P25;
    dmr_preamble();
    rc |= expect(dmr->state == DMR_SM_ON_CC && g_opts.trunk_is_tuned == 1 && g_returns == returns
                     && g_state.trunk_vc_freq[0] == 453000000L
                     && g_state.trunk_recovery_protocol == DSD_TRUNK_RECOVERY_P25,
                 "a superseded follow goes without touching the other machine's");
    g_opts.trunk_is_tuned = 0; // P25 returned
    g_state.trunk_vc_freq[0] = g_state.trunk_vc_freq[1] = 0;
    g_frequency = home;
    xpt_csbk(0x0B);
    rc |= expect(dmr->site_without_cc && g_state.trunk_cc_freq == home, "and the site heard next is parked on");
    cleanup();
    return rc;
}

static int g_unconfirmed;

static int
sent_freq_unconfirmed(const dsd_opts* opts) {
    (void)opts;
    return g_unconfirmed;
}

/* The parking the frontends read goes with its scan target; a rig moved by hand parks where it is now; a PI header
   holds the symbol profile no longer than the hangtime. */
static int
dmr_xpt_parking_is_the_targets_own(void) {
    if (setup(0.5f)) {
        cleanup();
        return 1;
    }
    (void)dsd_engine_trunk_scan_control(&g_opts, &g_state, DSD_TRUNK_SCAN_CONTROL_HOLD_TOGGLE);
    xpt_csbk(0x0A);
    int rc = expect(g_state.dmr_xpt_parked == 1U, "an XPT target publishes its parking");
    rc |= expect(scan_left_dmr_target(20.0) && g_state.dmr_xpt_parked == 0U, "which the next target does not have");
    cleanup();

    if (setup(0.5f)) {
        cleanup();
        return 1;
    }
    single_system_cold_start(0);
    aloha(1);
    dmr_sm_ctx_t* dmr = dmr_sm_get_ctx();
    dsd_rigctl_query_hooks_set((dsd_rigctl_query_hooks){.get_current_freq_hz = current_frequency,
                                                        .sent_freq_unconfirmed = sent_freq_unconfirmed});
    g_frequency = 452000000L; // the rig's own knob, which nothing announces
    xpt_csbk(0x0B);
    rc |= expect(dmr->cc_freq_hz == 452000000L, "a site heard first is read where the rig is");
    dmr_sm_note_receiver_unknown(dmr);
    dmr->site_without_cc = 0;
    const int first = g_queries;
    xpt_csbk(0x0B);
    rc |= expect(g_queries - first == 1, "with one read");
    g_query_failed = 1;
    dmr->rx_read_m -= 30.0;
    xpt_csbk(0x0B);
    rc |= expect(dmr->cc_freq_hz == 452000000L, "a failed read keeps what was read before");
    g_query_failed = 0;
    dmr->rx_query_retry_m = 0.0;
    g_frequency = 451000000L; // turned again on the same site: noticed once the reading is old
    dmr->rx_read_m -= 30.0;
    xpt_csbk(0x0B);
    rc |= expect(dmr->cc_freq_hz == 451000000L, "an old reading is taken anew");
    g_frequency = 453000000L;
    dmr->rx_read_m -= 30.0;
    g_unconfirmed = 1; // the client's last tune stays contradicted until the next one
    const int queries = g_queries;
    parked_voice_lc(77U); // heard before the move was noticed: the other channel's
    g_state.dmr_pi_precall_rx[1] = 1U;
    g_state.dmr_pi_precall_m[1] = dsd_decode_now_mono_s();
    decode_clock_advance_ms(10U);
    for (int i = 0; i < 5; ++i) {
        xpt_csbk(0x0B);
    }
    rc |= expect(dmr->cc_freq_hz == 453000000L && g_state.trunk_cc_freq == 453000000L,
                 "a rig moved by hand parks where it is");
    rc |= expect(g_queries - queries <= 1, "and is read once, not by every message");
    rc |= expect(!dmr_sm_resident_call(dmr, &g_opts, &g_state) && !dmr_sm_voice_heard(&g_opts, &g_state, 2.0),
                 "without the calls of the channel left");
    parked_voice_lc(77U);
    rc |= expect(dmr_sm_resident_call(dmr, &g_opts, &g_state), "and with those heard there");
    g_opts.trunk_enable = 0; // monitoring: the channel shown follows the knob as well
    g_frequency = 452000000L;
    dmr->rx_read_m -= 30.0;
    xpt_csbk(0x0B);
    rc |= expect(g_state.trunk_cc_freq == 452000000L, "a monitored XPT channel shows where the rig is");
    g_opts.trunk_enable = 1;
    g_unconfirmed = 0;
    decode_clock_advance_ms(3000U); // past the call heard above, so only the PI header can hold
    g_state.dmr_pi_precall_rx[0] = 1U;
    g_state.dmr_pi_precall_m[0] = dsd_decode_now_mono_s() - 0.2;
    rc |= expect(dsd_frame_sync_hook_parked_voice_held(&g_opts, &g_state), "a PI header holds within the hangtime");
    g_state.dmr_pi_precall_m[0] = dsd_decode_now_mono_s() - 1.0;
    rc |=
        expect(!dsd_frame_sync_hook_parked_voice_held(&g_opts, &g_state), "a PI header's hold ends with the hangtime");
    cleanup();
    return rc;
}

int
main(void) {
    (void)dsd_test_unsetenv("DSD_NEO_DMR_HANGTIME");
    (void)dsd_test_unsetenv("DSD_NEO_DMR_GRANT_TIMEOUT");
    dsd_neo_config_init();
    int rc = held_call_return(0.0f);
    rc |= held_call_return(2.0f);
    rc |= hunt_and_reacquire();
    rc |= pending_and_failed_probes();
    rc |= dmr_probe_judges_its_carrier_once_landed();
    rc |= dmr_grant_follow_judges_its_carrier_once_landed();
    rc |= dmr_status_and_data_follows_judge_their_carrier_once_landed();
    rc |= dmr_rigctl_probe_judged_from_the_confirmed_frequency();
    rc |= dmr_deferred_mapped_probe_is_retried();
    rc |= dmr_probe_drops_the_back_retry();
    rc |= dmr_deferred_candidate_probe_is_retried();
    rc |= dmr_hunt_takes_announced_not_withdrawn_tscc();
    rc |= cap_plus_rest_recovery();
    rc |= switch_while_probe_pending();
    rc |= standalone_recovery();
    rc |= heartbeat_and_single_candidate();
    rc |= busy_cap_plus_rest();
    rc |= pending_probe_dwell();
    rc |= watchdog_ownership_thread();
    rc |= watchdog_call_skip_phases();
    rc |= user_block_mutes_queued_voice();
    rc |= probe_grant_and_missing_anchor();
    rc |= cap_plus_idle_preserves_hangtime();
    rc |= hunt_fade_and_avoids();
    rc |= pending_probe_timeout();
    rc |= pending_park_timeout();
    rc |= visit_hook_defers_tuning_until_decoder_unwinds();
    rc |= list_departure_yields_a_continuous_dmr_carrier();
    rc |= dmr_cold_start_hunts_the_map();
    rc |= dmr_aloha_needs_last_block();
    rc |= dmr_live_cc_at_start_never_hunts();
    rc |= dmr_cold_start_holds_validated_content();
    rc |= dmr_owner_named_without_confirmation_keeps_hunting();
    rc |= dmr_xpt_site_stays_in_place();
    rc |= dmr_other_system_ends_the_xpt_rule();
    rc |= dmr_other_messages_leave_the_xpt_rule();
    rc |= dmr_assembled_mbc_ends_the_xpt_rule();
    rc |= dmr_actionable_excluded_messages();
    rc |= dmr_xpt_heard_elsewhere_changes_nothing();
    rc |= dmr_xpt_free_repeater_candidate();
    rc |= run_on_test_decode_clock(dmr_scan_stays_for_a_parked_call);
    rc |= run_on_test_decode_clock(dmr_parked_xpt_call_is_not_left);
    rc |= dmr_xpt_return_moves_with_the_site();
    rc |= dmr_superseded_follow_is_dropped();
    rc |= dmr_other_system_leaves_xpt_calls_alone();
    rc |= run_on_test_decode_clock(dmr_scan_parked_call_evidence);
    rc |= dmr_heard_voice_stays_with_its_channel();
    rc |= run_on_test_decode_clock(dmr_parked_call_is_its_own_transmission);
    rc |= run_on_test_decode_clock(dmr_no_probe_leaves_a_parked_call);
    rc |= run_on_test_decode_clock(dmr_parked_xpt_busy_view);
    rc |= dmr_parked_call_after_a_foreign_follow(0);
    rc |= dmr_parked_call_after_a_foreign_follow(1);
    rc |= run_on_test_decode_clock(dmr_parked_pi_after_a_foreign_follow);
    rc |= run_on_test_decode_clock(dmr_replaced_system_starts_over);
    rc |= run_on_test_decode_clock(dmr_shown_channel_is_no_return);
    rc |= run_on_test_decode_clock(dmr_parked_xpt_mono_slot);
    rc |= dmr_replaced_system_command_forgets_the_parking();
    rc |= run_on_test_decode_clock(dmr_parked_call_defers_a_rest_move);
    rc |= run_on_test_decode_clock(dmr_xpt_parking_is_the_targets_own);
    rc |= dmr_named_owner_settles_a_probe_in_flight();
    rc |= dmr_abandoned_carrier_gets_a_window();
    rc |= dmr_windows_hold_on_validated_content();
    rc |= dmr_operator_move_drops_attribution();
    rc |= dmr_status_naming_the_alias_returns_at_once();
    rc |= run_on_test_decode_clock(dmr_status_follow_is_owned);
    rc |= dmr_xpt_retries_its_own_frequency();
    rc |= run_on_test_decode_clock(dmr_operator_move_settles_a_superseded_probe);
    rc |= dmr_rigctl_read_once_per_generation();
    rc |= dmr_follow_after_a_move_stands();
    rc |= dmr_followed_carrier_and_untracked_settle();
    rc |= dmr_xpt_identified_on_a_probe_parks_there();
    rc |= dmr_status_followed_data_holds();
    rc |= dmr_status_follow_releases_to_the_announced_rest();
    rc |= dmr_settle_read_backs_off();
    rc |= dmr_stop_with_probe_in_flight();
    rc |= dmr_stop_after_deadline_then_late_success();
    rc |= dmr_one_row_map_retries_a_failed_probe();
    rc |= dmr_cold_start_followed_grant_stands();
    rc |= dmr_grant_from_idle_disarms_the_window();
    rc |= dmr_settle_waits_for_a_tune_in_flight();
    rc |= dmr_settle_tune_deadline();
    rc |= dmr_stop_trunking_off_parks_at_once();
    rc |= dmr_operator_moves();
    rc |= ft_cold_start_hands_dmr_over();
    return rc;
}
