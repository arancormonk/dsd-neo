// SPDX-License-Identifier: GPL-3.0-or-later
/* Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com> */

#include <assert.h>
#include <dsd-neo/app_control/commands.h>
#include <dsd-neo/app_control/frontend_runtime.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/init.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/p25p2_playout.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/core/talkgroup_policy.h>
#include <dsd-neo/core/voice_chain.h>
#include <dsd-neo/dsp/frame_sync.h>
#include <dsd-neo/dsp/speech_agc.h>
#include <dsd-neo/engine/frame_processing.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/protocol/p25/p25_cc_candidates.h>
#include <dsd-neo/protocol/p25/p25_frequency.h>
#include <dsd-neo/protocol/p25/p25_sm_watchdog.h>
#include <dsd-neo/protocol/p25/p25_trunk_sm.h>
#include <dsd-neo/protocol/p25/p25_vpdu.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/decode_mode.h>
#include <dsd-neo/runtime/trunk_cc_candidates.h>
#include <dsd-neo/runtime/trunk_tuning_hooks.h>
#include <dsd-neo/runtime/udp_audio_hooks.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../src/app_control/commands_internal.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/state_fwd.h"
#include "speech_synth.h"
#include "test_env.h"
#include "test_support.h"

#define CC_A 851000000L
#define CC_B 852000000L
#define VC   853000000L

static dsd_trunk_tune_result tune_result;
static int early_completion;
/* Decode time cc_tune() lets pass after it publishes an early completion, 0 for none. */
static uint64_t early_completion_delay_ns;
static uint64_t last_request;
static long last_freq;
static int last_sps;
static int cc_calls;
static int vc_calls;
static int return_calls;

static dsd_trunk_tune_result
cc_tune(dsd_opts* opts, dsd_state* state, long hz, int sps, uint64_t request_id) {
    (void)opts;
    (void)state;
    cc_calls++;
    last_freq = hz;
    last_sps = sps;
    last_request = request_id;
    if (early_completion) {
        dsd_trunk_tuning_request_publish(request_id, early_completion > 0 ? DSD_TRUNK_TUNE_RESULT_OK
                                                                          : DSD_TRUNK_TUNE_RESULT_FAILED);
        assert(!dsd_trunk_tuning_frame_is_current(dsd_trunk_tuning_generation()));
        if (early_completion_delay_ns != 0U) {
            dsd_decode_clock_test_set_ns(dsd_decode_now_mono_ns() + early_completion_delay_ns);
        }
    }
    return tune_result;
}

static dsd_trunk_tune_result
vc_tune(dsd_opts* opts, dsd_state* state, long hz, int sps, uint64_t request_id) {
    (void)opts;
    (void)state;
    (void)sps;
    (void)request_id;
    vc_calls++;
    last_freq = hz;
    return DSD_TRUNK_TUNE_RESULT_OK;
}

static dsd_trunk_tune_result
return_cc(dsd_opts* opts, dsd_state* state, uint64_t request_id) {
    (void)opts;
    (void)request_id;
    return_calls++;
    last_freq = state->p25_cc_freq;
    assert(state->p25_cc_freq == state->trunk_cc_freq);
    return DSD_TRUNK_TUNE_RESULT_OK;
}

/* Returns 0, or -1 when the decode-mode preset does not apply. The state is initialized either way, so the caller
 * frees it. */
static int
try_setup(dsd_opts* opts, dsd_state* state) {
    initOpts(opts);
    initState(state);
    dsd_app_frontend_runtime_start(opts, state);
    state->cli_argc_effective = 0;
    state->cli_argv = NULL;
    if (dsd_apply_decode_mode_preset(DSDCFG_MODE_TDMA, DSD_DECODE_PRESET_PROFILE_CLI, opts, state) != 0) {
        DSD_FPRINTF(stderr, "setup: the TDMA decode-mode preset did not apply\n");
        return -1;
    }
    opts->verbose = 0;
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->rtlsdr_center_freq = CC_A;
    opts->trunk_enable = 1;
    opts->trunk_tune_group_calls = 1;
    state->p25_cc_freq = state->trunk_cc_freq = CC_A;
    state->synctype = state->lastsynctype = DSD_SYNC_P25P1_POS;
    state->p25_cc_is_tdma = 0;
    state->p2_wacn = 0xBEE00;
    state->p2_sysid = 0x37D;
    state->nac = 0x123;
    state->p2_cc = 0x123;
    state->p2_rfssid = 1;
    state->p2_siteid = 1;
    state->trunk_lcn_freq[0] = CC_A;
    state->lcn_freq_count = 1;
    state->p25_iden_tdma[1].base_freq = VC / 5;
    state->p25_iden_tdma[1].chan_spac = 100;
    state->p25_iden_tdma[1].chan_type = 3;
    state->p25_iden_tdma[1].trust = 2;
    state->p25_iden_tdma[1].populated = 1;
    state->p25_iden_tdma[1].wacn = state->p2_wacn;
    state->p25_iden_tdma[1].sysid = state->p2_sysid;
    state->p25_chan_tdma_explicit[1] = 2;
    state->p25_sys_is_tdma = 1;
    state->trunk_chan_map[0x1000] = VC;
    state->trunk_chan_map[0x1001] = VC;
    p25_sm_init_ctx(p25_sm_get_ctx(), opts, state);
    p25_sm_get_ctx()->config.cc_grace_s = 30.0;
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    early_completion = 0;
    early_completion_delay_ns = 0U;
    cc_calls = vc_calls = return_calls = 0;
    dsd_trunk_tuning_requests_reset();
    const dsd_trunk_tuning_hooks hooks = {vc_tune, cc_tune, return_cc, NULL};
    dsd_trunk_tuning_hooks_set(hooks);
    return 0;
}

static void
setup(dsd_opts* opts, dsd_state* state) {
    assert(try_setup(opts, state) == 0);
}

/* Select @p hz as the control channel the way a frontend does. Returns 0, or -1 when the command is not queued or
 * not drained. */
static int
try_select_cc(dsd_opts* opts, dsd_state* state, uint32_t hz) {
#ifdef USE_RADIO
    if (dsd_app_command_set_u32(DSD_APP_CMD_RTL_SET_FREQ, hz) != DSD_APP_COMMAND_SUBMIT_QUEUED) {
        DSD_FPRINTF(stderr, "select_cc: the RTL frequency command for %u Hz was not queued\n", (unsigned)hz);
        return -1;
    }
    if (dsd_app_drain_cmds(opts, state) != 1) {
        DSD_FPRINTF(stderr, "select_cc: the RTL frequency command for %u Hz was not drained\n", (unsigned)hz);
        return -1;
    }
#else
    (void)p25_sm_select_control_channel(p25_sm_get_ctx(), opts, state, (long)hz);
#endif
    return 0;
}

static void
select_cc(dsd_opts* opts, dsd_state* state, uint32_t hz) {
    assert(try_select_cc(opts, state, hz) == 0);
}

/* The status line a selection through the frequency entry leaves, in MHz (issue #670). Without a radio build there is
 * no entry command, and the selection is called directly. */
static void
expect_cc_toast(const dsd_state* state, const char* want) {
#ifdef USE_RADIO
    if (strcmp(state->ui_msg, want) != 0) {
        DSD_FPRINTF(stderr, "toast: got \"%s\", want \"%s\"\n", state->ui_msg, want);
        assert(0);
    }
#else
    (void)state;
    (void)want;
#endif
}

static void
start_voice(dsd_opts* opts, dsd_state* state) {
    p25_sm_ctx_t* ctx = p25_sm_get_ctx();
    for (int slot = 0; slot < 2; slot++) {
        p25_sm_event_t grant = p25_sm_ev_group_grant(0x1000 + slot, VC, 1200 + slot, 300 + slot, 0);
        p25_sm_event(ctx, opts, state, &grant);
        p25_sm_event_t ptt = p25_sm_ev_ptt_call(slot, 1200 + slot, 0, 300 + slot, 1, 0);
        p25_sm_event(ctx, opts, state, &ptt);
        dsd_call_snapshot call;
        assert(dsd_call_state_get(state, (uint8_t)slot, &call) == 1);
        assert(call.phase == DSD_CALL_PHASE_ACTIVE);
    }
    assert(ctx->vc_is_tdma == 1);
    state->synctype = state->lastsynctype = DSD_SYNC_P25P2_POS;
    state->p25_sm_force_release = 1;
    state->payload_mi = state->payload_miR = 42;
    state->audio_out_temp_buf[0] = 1.0f;
    state->audio_out_temp_bufR[0] = 1.0f;
}

static void
acquire_cc(dsd_opts* opts, dsd_state* state) {
    state->nac = 0x456;
    state->p2_cc = 0x456;
    state->p2_rfssid = 2;
    state->p2_siteid = 3;
    state->synctype = state->lastsynctype = DSD_SYNC_P25P1_POS;
    state->p25_last_cc_msg_time_m = dsd_decode_now_mono_s() + 0.001;
    p25_sm_event_t sync = {0};
    sync.type = P25_SM_EV_CC_SYNC;
    p25_sm_event(p25_sm_get_ctx(), opts, state, &sync);
    assert(!p25_sm_get_ctx()->cc_sync_pending);
    assert(p25_sm_get_ctx()->expected_cc_nac == 0x456);
}

/* Issue #967: a control channel selected before its type is learned, in a session that decodes Phase 2 alone: the decoder
 * is timed for the rate the engine's tune asks of the radio. */
static void
test_selection_of_an_unknown_type_under_f2(dsd_opts* opts, dsd_state* state) {
    setup(opts, state);
    opts->frame_p25p1 = 0;
    state->p25_cc_is_tdma = 2;
    select_cc(opts, state, CC_B);
    assert(cc_calls == 1);
    assert(state->symbol_timing_symbol_rate_hz == 6000);
    assert(state->sps_hunt_idx == DSD_FRAME_SYNC_SPS_PROFILE_6000_4);
    freeState(state);
}

/* Issue #575: the codes the carrier on air decoded. A control channel the user picks (a frequency entry under P25
 * trunking) is the system's own, so the pick keeps them, accepted or refused, as automatic trunk following does. The
 * Phase 2 seed's proof goes only with the seed: an accepted pick resets the site's identity (p2_cc), a refused one
 * leaves it. */
static void
seed_carrier_codes(dsd_state* state) {
    state->dmr_color_code = 5U;
    state->nxdn_last_ran = 9U;
    state->nxdn_last_ran_stand_in = 1U;
    state->dpmr_color_code = 33;
    state->p2_cc_verified = 1U;
    state->p2_proven_nac = 0x293;
}

static void
expect_carrier_codes_kept(const dsd_state* state) {
    assert(state->dmr_color_code == 5U && state->nxdn_last_ran == 9U && state->nxdn_last_ran_stand_in == 1U);
    assert(state->dpmr_color_code == 33);
    assert(state->p2_cc_verified == (state->p2_cc != 0U ? 1U : 0U));
    assert(state->p2_proven_nac == (state->p2_cc != 0U ? 0x293 : -1));
}

/* A CTCSS tone the analog tap published before the selection. */
static void
seed_received_tone(dsd_state* state) {
    state->analog_rx.carrier_open = 1;
    state->analog_rx.tone_state = DSD_ANALOG_TONE_STATE_LOCKED;
    state->analog_rx.tone_kind = DSD_ANALOG_TONE_KIND_CTCSS;
    state->analog_rx.ctcss_tenths_hz = 1000;
}

static int
received_tone_kept(const dsd_state* state, uint32_t seeded_generation) {
    return state->analog_rx.tone_state == DSD_ANALOG_TONE_STATE_LOCKED && state->analog_rx.ctcss_tenths_hz == 1000
           && state->analog_rx.generation == seeded_generation;
}

/* Quiet speech through both slots' voice chains, as decoded speech, until each slot's speech AGC has lifted its gain. */
static void
teach_voice_level(dsd_opts* opts, dsd_state* state) {
    enum { TEACH = 3 * 8000 };

    static float speech[TEACH];
    dsd_test_speech_params sp;
    dsd_test_speech_defaults(&sp, 61U);
    sp.level_dbfs = -45.0;
    assert(dsd_test_synth_speech(speech, TEACH, 8000, &sp) == 0);
    const float saved_gain = opts->audio_gain;
    const float saved_gain_r = opts->audio_gainR;
    opts->audio_gain = 0.0f;
    opts->audio_gainR = 0.0f;
    const dsd_voice_frame_info learn = {(uint8_t)DSD_VOICE_MEDIA_SPEECH, 1U, 1U, 0U};
    float frame[DSD_VOICE_FRAME_SAMPLES];
    for (int slot = 0; slot < 2; slot++) {
        for (int off = 0; off + DSD_VOICE_FRAME_SAMPLES <= TEACH; off += DSD_VOICE_FRAME_SAMPLES) {
            DSD_MEMCPY(frame, speech + off, sizeof frame);
            dsd_voice_chain_run(opts, state, slot, frame, &learn);
        }
        const dsd_speech_agc* agc = dsd_voice_level_agc(state, slot);
        assert(agc && agc->learned.commits > 0 && agc->learned.gain_db > 3.0f);
    }
    opts->audio_gain = saved_gain;
    opts->audio_gainR = saved_gain_r;
}

static void
test_selection(dsd_opts* opts, dsd_state* state, int voice, int cc_type) {
    setup(opts, state);
    if (voice) {
        start_voice(opts, state);
    }
    state->p25_cc_is_tdma = cc_type;
    assert(p25_cc_add_candidate(state, CC_A + 25000, 1) == 1);
    dsd_trunk_cc_candidates_set_cooldown(state, CC_A + 25000, 900.0);
    state->p25_pending_announcement_count = 1;
    state->p25_secondary_cc_count = 1;
    state->p25_cc_eval_freq = CC_A + 25000;
    state->p25_last_cc_msg_time_m = 42.0;
    const uint32_t grants = p25_sm_get_ctx()->grant_count;
    const uint32_t releases = p25_sm_get_ctx()->release_count;
    const uint64_t generation = dsd_trunk_tuning_generation();
    seed_carrier_codes(state);
    seed_received_tone(state);
    const uint32_t tone_generation = state->analog_rx.generation;
    teach_voice_level(opts, state);
    state->symbol_timing_symbol_rate_hz = 1234;
    select_cc(opts, state, CC_B);
    expect_cc_toast(state, "Applied: P25 control channel -> 852.000000 MHz");
    /* The user left the channel: both slots' digital voice starts at the start gain on the next one (issue #518). */
    for (int slot = 0; slot < 2; slot++) {
        const dsd_speech_agc* agc = dsd_voice_level_agc(state, slot);
        assert(agc && agc->learned.commits == 0 && fabsf(agc->learned.gain_db - DSD_VOICE_LEVEL_START_GAIN_DB) < 1e-6f);
    }
    expect_carrier_codes_kept(state);
#ifdef USE_RADIO
    /* An accepted entry is a new channel whichever branch took it (issue #671): the tone heard on the old one goes. */
    assert(!received_tone_kept(state, tone_generation));
    /* Selecting the system's control channel keeps the session: the calls heard next are still the system's. */
    assert(state->operator_tuned == 0U);
    assert(state->analog_rx.tone_state != DSD_ANALOG_TONE_STATE_LOCKED && state->analog_rx.ctcss_tenths_hz == 0);
#else
    (void)tone_generation;
#endif
    assert(cc_calls == 1 && last_freq == CC_B && return_calls == 0);
    assert(last_sps
           == dsd_opts_compute_sps_rate(opts, cc_type == 1 ? 6000 : 4800, dsd_opts_current_input_timing_rate(opts)));
    assert(state->samplesPerSymbol == last_sps);
    assert(state->symbol_timing_symbol_rate_hz == (cc_type == 1 ? 6000 : 4800)); /* issue #1027 */
    assert(state->sps_hunt_idx
           == (cc_type == 1 ? DSD_FRAME_SYNC_SPS_PROFILE_6000_4 : DSD_FRAME_SYNC_SPS_PROFILE_4800_4));
    assert(p25_sm_get_ctx()->grant_count == grants && p25_sm_get_ctx()->release_count == releases);
    assert(opts->trunk_enable == 1 && opts->trunk_is_tuned == 0);
    assert(state->p25_cc_freq == CC_B && state->trunk_cc_freq == CC_B && opts->rtlsdr_center_freq == CC_B);
    assert(state->p25_vc_freq[0] == 0 && state->p25_vc_freq[1] == 0);
    assert(state->trunk_lcn_freq[0] == CC_B && state->lcn_freq_count == 1);
    assert(state->p2_wacn == 0xBEE00 && state->p2_sysid == 0x37D);
    assert(state->p2_cc == 0 && state->nac == 0 && p25_sm_get_ctx()->expected_cc_nac == 0);
    assert(state->p2_rfssid == 0 && state->p2_siteid == 0);
    assert(state->p25_iden_tdma[1].base_freq == VC / 5 && state->p25_iden_tdma[1].trust == 2);
    assert(state->trunk_chan_map[0x1000] == VC && state->p25_sys_is_tdma == 1);
    assert(dsd_trunk_cc_candidates_peek(state)->count == 0);
    assert(state->p25_pending_announcement_count == 0 && state->p25_secondary_cc_count == 0);
    assert(!state->p25_sm_force_release && !state->payload_mi && !state->payload_miR);
    assert(fabsf(state->audio_out_temp_buf[0]) < 0.0001f && fabsf(state->audio_out_temp_bufR[0]) < 0.0001f);
    assert(!dsd_trunk_tuning_frame_is_current(generation));
    if (voice) {
        for (int slot = 0; slot < 2; slot++) {
            dsd_call_snapshot call;
            assert(dsd_call_state_get(state, (uint8_t)slot, &call) == 1 && call.phase == DSD_CALL_PHASE_ENDED);
            assert(state->event_history_s[slot].Event_History_Items[1].target_id == (uint32_t)(1200 + slot));
        }
    }
    acquire_cc(opts, state);
    start_voice(opts, state);
    p25_sm_release(p25_sm_get_ctx(), opts, state, "test-return");
    assert(return_calls == 1 && last_freq == CC_B);
    freeState(state);
}

static int blasts;

static void
count_blast(const dsd_opts* opts, dsd_state* state, size_t bytes, const void* data) {
    (void)opts;
    (void)state;
    (void)bytes;
    (void)data;
    blasts++;
}

/* Frames the P25 Phase 2 playout queued for both slots' calls, one per slot, playable on the UDP output. */
static void
queue_voice(dsd_opts* opts, dsd_state* state) {
    opts->audio_out = 1;
    opts->audio_out_type = 8;
    opts->floating_point = 0;
    opts->pulse_digi_rate_out = 8000;
    opts->slot1_on = opts->slot2_on = 1;
    for (int slot = 0; slot < 2; slot++) {
        state->p25_crypto_state[slot] = DSD_P25_CRYPTO_CLEAR;
        state->p25_p2_audio_allowed[slot] = 1;
        state->mbe_short_silenced[slot] = 0;
    }
    for (int i = 0; i < 160; i++) {
        state->s_l[i] = 1000;
        state->s_r[i] = 2000;
    }
    dsd_p25p2_playout_reset(state, -1);
    dsd_p25p2_playout_stage(opts, state, 0, 0, 1U, NULL);
    dsd_p25p2_playout_stage(opts, state, 1, 0, 1U, NULL);
    assert(dsd_p25p2_playout_level(state, 0) == 1 && dsd_p25p2_playout_level(state, 1) == 1);
    blasts = 0;
    dsd_udp_audio_hooks_set((dsd_udp_audio_hooks){.blast = count_blast});
}

/* A manual control-channel selection abandons the voice channel with what the P25 Phase 2 playout holds: the queued
 * frames are discarded, not played after the move, and a no-carrier that follows before any other Phase 2 window finds
 * nothing to play either (issue #651). */
static void
test_selection_discards_queued_voice(dsd_opts* opts, dsd_state* state) {
    setup(opts, state);
    start_voice(opts, state);
    queue_voice(opts, state);
    select_cc(opts, state, CC_B);
    assert(state->p25_cc_freq == CC_B);
    assert(dsd_p25p2_playout_level(state, 0) == 0 && dsd_p25p2_playout_level(state, 1) == 0);
    assert(blasts == 0);
    noCarrier(opts, state);
    assert(blasts == 0);
    dsd_udp_audio_hooks_set((dsd_udp_audio_hooks){0});
    freeState(state);
}

/* A talkgroup hold set while the P25 Phase 2 playout holds frames of calls on other talkgroups, then the carrier drops
 * before another emission: the no-carrier pass ends the calls before it drains, and the frames play under the hold,
 * so they stay silent (issue #651). */
static void
test_no_carrier_honours_a_new_hold(dsd_opts* opts, dsd_state* state) {
    setup(opts, state);
    start_voice(opts, state);
    queue_voice(opts, state);
    const uint32_t held = 4321U;
    assert(dsd_app_command_submit(DSD_APP_CMD_TG_HOLD_SET, &held, sizeof held) == DSD_APP_COMMAND_SUBMIT_QUEUED);
    assert(dsd_app_drain_cmds(opts, state) == 1);
    assert(state->tg_hold == held);
    noCarrier(opts, state);
    assert(blasts == 0);
    assert(dsd_p25p2_playout_level(state, 0) == 0 && dsd_p25p2_playout_level(state, 1) == 0);
    dsd_udp_audio_hooks_set((dsd_udp_audio_hooks){0});
    freeState(state);

    /* A hold no command set: the no-carrier pass takes the verdict before it ends the calls. */
    setup(opts, state);
    start_voice(opts, state);
    queue_voice(opts, state);
    state->tg_hold = held;
    noCarrier(opts, state);
    assert(blasts == 0);
    dsd_udp_audio_hooks_set((dsd_udp_audio_hooks){0});
    freeState(state);

    /* The watchdog holds the tick guard as the carrier drops: that pass ends the calls without draining, and the next
       one drains under the verdict the hold command left. */
    setup(opts, state);
    start_voice(opts, state);
    queue_voice(opts, state);
    assert(dsd_app_command_submit(DSD_APP_CMD_TG_HOLD_SET, &held, sizeof held) == DSD_APP_COMMAND_SUBMIT_QUEUED);
    assert(dsd_app_drain_cmds(opts, state) == 1);
    assert(p25_sm_tick_guard_try_enter());
    noCarrier(opts, state);
    p25_sm_tick_guard_leave();
    assert(dsd_p25p2_playout_level(state, 0) == 1);
    noCarrier(opts, state);
    assert(blasts == 0);
    assert(dsd_p25p2_playout_level(state, 0) == 0);
    dsd_udp_audio_hooks_set((dsd_udp_audio_hooks){0});
    freeState(state);
}

/* Return to CC leaves the voice channel with what the P25 Phase 2 playout holds: the queued frames are discarded, not
 * played on the control channel, and a no-carrier that follows before any other Phase 2 window finds nothing to play
 * (issue #651). */
static void
test_return_to_cc_discards_queued_voice(dsd_opts* opts, dsd_state* state) {
    setup(opts, state);
    start_voice(opts, state);
    queue_voice(opts, state);
    assert(dsd_app_command_submit(DSD_APP_CMD_RETURN_CC, NULL, 0) == DSD_APP_COMMAND_SUBMIT_QUEUED);
    assert(dsd_app_drain_cmds(opts, state) == 1);
    assert(p25_sm_get_ctx()->state != P25_SM_TUNED);
    assert(dsd_p25p2_playout_level(state, 0) == 0 && dsd_p25p2_playout_level(state, 1) == 0);
    assert(blasts == 0);
    noCarrier(opts, state);
    assert(blasts == 0);
    dsd_udp_audio_hooks_set((dsd_udp_audio_hooks){0});
    freeState(state);
}

/* The allow list turned on while the P25 Phase 2 playout holds frames of calls on unlisted talkgroups, then the calls
 * end before another emission (the no-carrier pass, with the watchdog holding the tick guard, ends them without
 * draining): the next pass drains them under the allow list the command left, so they stay silent (issue #651). */
static void
test_allow_list_mutes_queued_voice(dsd_opts* opts, dsd_state* state) {
    setup(opts, state);
    start_voice(opts, state);
    queue_voice(opts, state);
    assert(opts->trunk_use_allow_list == 0);
    assert(dsd_app_command_submit(DSD_APP_CMD_TRUNK_WLIST_TOGGLE, NULL, 0) == DSD_APP_COMMAND_SUBMIT_QUEUED);
    assert(dsd_app_drain_cmds(opts, state) == 1);
    assert(opts->trunk_use_allow_list == 1);
    assert(p25_sm_tick_guard_try_enter());
    noCarrier(opts, state);
    p25_sm_tick_guard_leave();
    dsd_call_snapshot call;
    assert(dsd_call_state_get(state, 0, &call) == 1 && call.phase != DSD_CALL_PHASE_ACTIVE);
    assert(dsd_p25p2_playout_level(state, 0) == 1);
    noCarrier(opts, state);
    assert(blasts == 0);
    assert(dsd_p25p2_playout_level(state, 0) == 0 && dsd_p25p2_playout_level(state, 1) == 0);
    dsd_udp_audio_hooks_set((dsd_udp_audio_hooks){0});
    freeState(state);
}

/* The carrier drops while the P25 Phase 2 playout holds the calls' last frames: they play, both slots side by side,
 * before the no-carrier reset empties the queues (issue #651). */
static void
test_no_carrier_plays_queued_voice(dsd_opts* opts, dsd_state* state) {
    setup(opts, state);
    start_voice(opts, state);
    queue_voice(opts, state);
    noCarrier(opts, state);
    assert(blasts == 1);
    assert(dsd_p25p2_playout_level(state, 0) == 0 && dsd_p25p2_playout_level(state, 1) == 0);
    dsd_udp_audio_hooks_set((dsd_udp_audio_hooks){0});
    freeState(state);
}

static void
test_rejected(dsd_opts* opts, dsd_state* state, dsd_trunk_tune_result result) {
    setup(opts, state);
    start_voice(opts, state);
    tune_result = result;
    const p25_sm_ctx_t before = *p25_sm_get_ctx();
    seed_carrier_codes(state);
    seed_received_tone(state);
    const uint32_t tone_generation = state->analog_rx.generation;
    select_cc(opts, state, CC_B);
    expect_cc_toast(state, result == DSD_TRUNK_TUNE_RESULT_DEFERRED
                               ? "Deferred; retry: P25 control channel -> 852.000000 MHz"
                               : "Failed: P25 control channel -> 852.000000 MHz");
    expect_carrier_codes_kept(state);
    assert(received_tone_kept(state, tone_generation)); // a refused entry leaves the receiver, and its tone, as it was
    const p25_sm_ctx_t* after = p25_sm_get_ctx();
    assert(after->state == before.state && after->vc_freq_hz == before.vc_freq_hz);
    assert(after->cc_tune_request_id == before.cc_tune_request_id && after->cc_sync_pending == before.cc_sync_pending);
    assert(after->expected_cc_nac == before.expected_cc_nac && after->grant_count == before.grant_count);
    assert(fabs(after->t_tune_m - before.t_tune_m) < 0.0001);
    assert(fabs(after->t_cc_sync_m - before.t_cc_sync_m) < 0.0001);
    for (int slot = 0; slot < 2; slot++) {
        assert(after->slots[slot].voice_active == before.slots[slot].voice_active);
        assert(after->slots[slot].target_id == before.slots[slot].target_id);
        assert(fabs(after->slots[slot].last_active_m - before.slots[slot].last_active_m) < 0.0001);
    }
    assert(state->p25_cc_freq == CC_A && state->p2_siteid == 1 && state->nac == 0x123);
    assert(opts->trunk_is_tuned == 1 && state->p25_vc_freq[0] == VC);
    dsd_call_snapshot call;
    assert(dsd_call_state_get(state, 0, &call) == 1 && call.phase == DSD_CALL_PHASE_ACTIVE);
    freeState(state);
}

/* test_pending() runs on the TEST decode clock. Its retunes complete at PENDING_T0_NS, and the decoder thread reaches
 * the state machine PENDING_DELAY_NS later, the way a busy or preempted decoder thread does. */
#define PENDING_T0_NS    1234500000000ULL
#define PENDING_DELAY_NS 1000000000ULL

/* A retune the backend completes inside the tune call (@p early) or later. The decode clock steps between the
 * completion and the state machine seeing it, and the control channel acquisition still starts at the completion. */
static void
test_pending(dsd_opts* opts, dsd_state* state, int early, int fail) {
    dsd_decode_clock_use_test(PENDING_T0_NS);
    setup(opts, state);
    start_voice(opts, state);
    tune_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    early_completion = 0;
    if (early) {
        early_completion = fail ? -1 : 1;
        early_completion_delay_ns = PENDING_DELAY_NS;
    }
    select_cc(opts, state, CC_B);
    /* A retune that completed inside the call is applied; one still in flight, or failed later, is pending. */
    expect_cc_toast(state, early && !fail ? "Applied: P25 control channel -> 852.000000 MHz"
                                          : "Accepted (pending): P25 control channel -> 852.000000 MHz");
    p25_sm_ctx_t* ctx = p25_sm_get_ctx();
    const uint64_t request = last_request;
    assert(ctx->cc_sync_pending);
    if (early && !fail) {
        assert(!ctx->cc_tune_pending); // wrapper observes completion before returning
    } else {
        assert(ctx->cc_tune_pending && ctx->cc_tune_request_id == request);
    }
    if (!early) {
        assert(!dsd_trunk_tuning_frame_is_current(dsd_trunk_tuning_generation()));
        ctx->t_cc_sync_m = dsd_decode_now_mono_s() - 100.0;
        p25_sm_tick_ctx(ctx, opts, state);
        assert(ctx->cc_tune_pending && cc_calls == 1);
        dsd_trunk_tuning_request_publish(request, fail ? DSD_TRUNK_TUNE_RESULT_FAILED : DSD_TRUNK_TUNE_RESULT_OK);
        dsd_decode_clock_test_set_ns(PENDING_T0_NS + PENDING_DELAY_NS);
    }
    assert(dsd_decode_now_mono_ns() == PENDING_T0_NS + PENDING_DELAY_NS);
    if (fail) {
        tune_result = DSD_TRUNK_TUNE_RESULT_FAILED;
    }
    p25_sm_tick_ctx(ctx, opts, state);
    assert(!ctx->cc_tune_pending && state->p25_cc_freq == CC_B);
    if (fail) {
        assert(ctx->state == P25_SM_HUNTING);
        assert(!dsd_trunk_tuning_frame_is_current(dsd_trunk_tuning_generation()));
        assert(last_freq == CC_B && cc_calls == 2);
        tune_result = DSD_TRUNK_TUNE_RESULT_OK;
        ctx->t_hunt_try_m = 0.0;
        p25_sm_tick_ctx(ctx, opts, state);
        assert(last_freq == CC_B && cc_calls == 3);
    } else {
        double completed_m = 0.0;
        assert(dsd_trunk_tuning_request_status(request, &completed_m) == DSD_TRUNK_TUNE_RESULT_OK);
        assert(fabs(completed_m - (double)PENDING_T0_NS / 1e9) < 1e-9);
        assert(fabs(ctx->t_cc_tune_m - completed_m) < 1e-9);
        assert(ctx->state == P25_SM_ON_CC && ctx->cc_sync_pending);
        p25_sm_tick_ctx(ctx, opts, state);
        assert(cc_calls == 1);
        // The acquisition grace runs out a full grace after the completion, not after the state machine saw it.
        const uint64_t grace_ns = (uint64_t)(ctx->config.cc_grace_s * 1e9);
        dsd_decode_clock_test_set_ns(PENDING_T0_NS + grace_ns - (PENDING_DELAY_NS / 2U));
        p25_sm_tick_ctx(ctx, opts, state);
        assert(ctx->state == P25_SM_ON_CC && ctx->cc_sync_pending && cc_calls == 1);
        dsd_decode_clock_test_set_ns(PENDING_T0_NS + grace_ns + (PENDING_DELAY_NS / 2U));
        p25_sm_tick_ctx(ctx, opts, state);
        assert(cc_calls == 2 && last_freq == CC_B);
        assert(ctx->cc_acquisition_origin == P25_SM_CC_ACQUISITION_HUNT_PROBE);
    }
    const uint64_t generation = dsd_trunk_tuning_generation();
    dsd_trunk_tuning_request_publish(request, DSD_TRUNK_TUNE_RESULT_FAILED);
    assert(dsd_trunk_tuning_generation() == generation);
    freeState(state);
    dsd_decode_clock_use_system();
}

static void
test_superseded_completion(dsd_opts* opts, dsd_state* state) {
    setup(opts, state);
    tune_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    select_cc(opts, state, CC_B);
    const uint64_t older = last_request;
    select_cc(opts, state, CC_B + 25000);
    const uint64_t newer = last_request;
    assert(newer != older);
    dsd_trunk_tuning_request_publish(older, DSD_TRUNK_TUNE_RESULT_OK);
    p25_sm_tick_ctx(p25_sm_get_ctx(), opts, state);
    assert(p25_sm_get_ctx()->cc_tune_pending && p25_sm_get_ctx()->cc_tune_request_id == newer);
    assert(state->p25_cc_freq == CC_B + 25000);
    assert(!dsd_trunk_tuning_frame_is_current(dsd_trunk_tuning_generation()));
    dsd_trunk_tuning_request_publish(newer, DSD_TRUNK_TUNE_RESULT_OK);
    p25_sm_tick_ctx(p25_sm_get_ctx(), opts, state);
    assert(!p25_sm_get_ctx()->cc_tune_pending && state->p25_cc_freq == CC_B + 25000);
    const uint64_t generation = dsd_trunk_tuning_generation();
    dsd_trunk_tuning_request_publish(older, DSD_TRUNK_TUNE_RESULT_FAILED);
    assert(dsd_trunk_tuning_frame_is_current(generation));
    freeState(state);
}

static void
test_overrides(dsd_opts* opts, dsd_state* state) {
    setup(opts, state);
    state->p2_hardset = 1;
    opts->mod_cli_lock = 1;
    opts->mod_qpsk = 1;
    opts->mod_c4fm = 0;
    DSD_SNPRINTF(opts->chan_in_file, sizeof(opts->chan_in_file), "user.csv");
    state->trunk_lcn_freq[1] = CC_A + 25000;
    state->trunk_lcn_freq[2] = CC_A + 50000;
    state->lcn_freq_count = 3;
    assert(dsd_state_trunk_lcn_avoid_set(state, 1, 1) == 0);
    state->p25_bandplan_row_count = 1;
    state->p25_bandplan_rows[0].iden = 1;
    state->p25_bandplan_rows[0].is_tdma = 1;
    state->p25_bandplan_rows[0].entry = state->p25_iden_tdma[1];
    state->keyloader = 0;
    state->R = 0x12345;
    const dsd_tg_policy_entry group = {.id_start = 1200, .id_end = 1200, .mode = "A", .name = "test"};
    assert(dsd_tg_policy_append_exact(state, &group) == 0);
    select_cc(opts, state, CC_B);
    assert(state->p2_cc == 0x123 && state->p2_hardset == 1);
    assert(opts->mod_cli_lock == 1 && opts->mod_qpsk == 1 && opts->mod_c4fm == 0);
    assert(state->trunk_lcn_freq[0] == CC_A && state->p25_bandplan_row_count == 1);
    assert(state->trunk_lcn_freq[1] == CC_A + 25000 && state->trunk_lcn_freq[2] == CC_A + 50000);
    assert(state->lcn_freq_count == 3);
    assert(dsd_state_trunk_lcn_avoid_get(state, 1) == 1);
    dsd_tg_policy_lookup lookup;
    assert(state->R == 0x12345);
    assert(dsd_tg_policy_lookup_id(state, 1200, &lookup) == 0 && lookup.match == DSD_TG_POLICY_MATCH_EXACT);
    assert(p25_update_system_identity(state, 0xBEE00, 0x37D) == 1);
    assert(state->p25_iden_tdma[1].base_freq == VC / 5 && state->trunk_chan_map[0x1000] == VC);
    assert(p25_update_system_identity(state, 0xBEE00, 0x123) == 1);
    assert(state->p25_iden_tdma[1].populated == 0);
    assert(state->trunk_chan_map[0x1000] == 0 && state->p25_bandplan_row_count == 1);
    freeState(state);
}

/* Reports a failed cache check. The cache checks are counted rather than asserted so that test_cache() removes its
 * cache files and their directory before a failure ends the test. */
static int
cache_check(int ok, const char* what) {
    if (!ok) {
        DSD_FPRINTF(stderr, "FAIL: manual CC cache: %s\n", what);
        return 1;
    }
    return 0;
}

/* Write a P25 CC cache file naming @p freq at @p path, the file @p name in @p dir. @p path is empty on a failure to
 * build it. Returns 0 on success. */
static int
write_cc_cache_file(char* path, size_t path_size, const char* dir, const char* name, long freq) {
    if (dsd_test_path_join(path, path_size, dir, name) != 0) {
        path[0] = '\0';
        return cache_check(0, "build a cache file path");
    }
    FILE* fp = dsd_fopen_private(path, "w");
    if (!fp) {
        return cache_check(0, "open a cache file");
    }
    DSD_FPRINTF(fp, "cc %ld\n", freq);
    return cache_check(fclose(fp) == 0, "write a cache file");
}

/* With the cache in @p dir, a manual selection loads no disk candidates until its site is known, and then only that
 * site's. Returns the number of failed checks. */
static int
check_cache_loads_selected_site(dsd_opts* opts, dsd_state* state, const char* dir) {
    if (cache_check(dsd_test_setenv("DSD_NEO_CACHE_DIR", dir, 1) == 0, "set DSD_NEO_CACHE_DIR")
        || cache_check(dsd_test_setenv("DSD_NEO_CC_CACHE", "1", 1) == 0, "set DSD_NEO_CC_CACHE")) {
        return 1;
    }
    dsd_neo_config_init();
    if (cache_check(try_setup(opts, state) == 0, "set up the P25 trunk state")
        || cache_check(try_select_cc(opts, state, CC_B) == 0, "select the manual control channel")) {
        freeState(state);
        return 1;
    }
    const long no_neighbor = 0;
    p25_cc_record_neighbor_frequencies(opts, state, &no_neighbor, 1);
    int failed = cache_check(state->p25_cc_cache_loaded == 0, "no load before the site is known");
    noCarrier(opts, state);
    p25_cc_record_neighbor_frequencies(opts, state, &no_neighbor, 1);
    failed += cache_check(state->p25_cc_cache_loaded == 0, "no load after the carrier is lost");
    const dsd_trunk_cc_candidates* none = dsd_trunk_cc_candidates_peek(state);
    failed += cache_check(none && none->count == 0, "no candidates from the system-wide file");
    state->p2_rfssid = 2;
    state->p2_siteid = 3;
    p25_cc_record_neighbor_frequencies(opts, state, &no_neighbor, 1);
    const dsd_trunk_cc_candidates* cc = dsd_trunk_cc_candidates_peek(state);
    failed += cache_check(state->p25_cc_cache_loaded && cc && cc->count == 1 && cc->candidates[0] == CC_B + 25000,
                          "the selected site's file loads its candidate");
    freeState(state);
    return failed;
}

static void
test_cache(dsd_opts* opts, dsd_state* state) {
    char dir[DSD_TEST_PATH_MAX];
    char legacy[DSD_TEST_PATH_MAX];
    char site[DSD_TEST_PATH_MAX];
    assert(dsd_test_mkdtemp(dir, sizeof(dir), "dsdneo_manual_cc"));
    int failed = write_cc_cache_file(legacy, sizeof(legacy), dir, "p25_cc_BEE00_37D.txt", CC_A);
    failed += write_cc_cache_file(site, sizeof(site), dir, "p25_cc_BEE00_37D_R002_S003.txt", CC_B + 25000);
    if (failed == 0) {
        failed = check_cache_loads_selected_site(opts, state, dir);
    }
    /* Loading leaves both files in place. */
    const int legacy_removed = remove(legacy) == 0;
    const int site_removed = remove(site) == 0;
    const int dir_removed = dsd_test_rmdir(dir) == 0;
    assert(failed == 0);
    assert(legacy_removed && site_removed);
    assert(dir_removed);
}

static void
test_secondary_lcn_reseed(dsd_opts* opts, dsd_state* state) {
    setup(opts, state);
    state->trunk_lcn_freq[1] = CC_A + 25000;
    state->trunk_lcn_freq[2] = CC_A + 50000;
    state->lcn_freq_count = 3;
    assert(dsd_state_trunk_lcn_avoid_set(state, 1, 1) == 0);
    select_cc(opts, state, CC_B);
    assert(state->trunk_lcn_freq[1] == 0 && state->trunk_lcn_freq[2] == 0);
    assert(state->lcn_avoid_count == 0 && dsd_state_trunk_lcn_avoid_get(state, 1) == 0);
    acquire_cc(opts, state);
    // Native SCCB implicit: the two downlink channels use the preserved IDEN/map.
    unsigned long long mac[24] = {0};
    mac[1] = 0x79;
    mac[2] = 2;
    mac[3] = 3;
    mac[4] = 0x10;
    mac[5] = 0;
    mac[6] = 1;
    mac[7] = 0x10;
    mac[8] = 2;
    mac[9] = 1;
    process_MAC_VPDU(opts, state, 0, P25_MAC_PDU_ACTIVE, mac);
    assert(state->lcn_freq_count == 3);
    assert(state->trunk_lcn_freq[1] == VC && state->trunk_lcn_freq[2] == VC + 12500);
    freeState(state);
}

#ifdef USE_RADIO
static void
test_quiet_p25_command(dsd_opts* opts, dsd_state* state) {
    for (int type = 0; type <= 1; type++) {
        setup(opts, state);
        state->p25_cc_is_tdma = type;
        state->synctype = DSD_SYNC_NONE;
        noCarrier(opts, state);
        assert(state->lastsynctype == DSD_SYNC_NONE);
        assert(opts->trunk_is_tuned == 0 && state->p25_cc_is_tdma == type);
        select_cc(opts, state, CC_B);
        assert(cc_calls == 1 && state->p25_cc_freq == CC_B);
        acquire_cc(opts, state);
        start_voice(opts, state);
        p25_sm_release(p25_sm_get_ctx(), opts, state, "quiet-test-return");
        assert(return_calls == 1 && last_freq == CC_B);
        freeState(state);
    }
}

static void
test_quiet_generic_command(dsd_opts* opts, dsd_state* state) {
    const int syncs[] = {DSD_SYNC_DMR_BS_DATA_POS, DSD_SYNC_NXDN_POS, DSD_SYNC_EDACS_POS, DSD_SYNC_X2TDMA_DATA_POS};
    for (unsigned i = 0; i < sizeof(syncs) / sizeof(syncs[0]); i++) {
        setup(opts, state);
        state->synctype = DSD_SYNC_NONE;
        state->lastsynctype = syncs[i];
        noCarrier(opts, state);
        assert(state->p25_cc_is_tdma == 2 && state->lastsynctype == DSD_SYNC_NONE);
        select_cc(opts, state, CC_B);
        assert(cc_calls == 0 && state->p25_cc_freq == CC_A);
        freeState(state);
    }
}

/*
 * Issue #903: an explicit change of P25 control channel through the frequency entry moves the tuning generation, so
 * the next system's calls are not remembered under the saved system the session started, unless it selects that
 * system's own control channel. A return to the control channel from a followed call keeps it.
 */
static void
test_selection_tuning_generation(dsd_opts* opts, dsd_state* state) {
    setup(opts, state);
    dsd_engine_note_run_start(opts, state);
    select_cc(opts, state, CC_A);
    expect_cc_toast(state, "Applied: P25 control channel -> 851.000000 MHz");
    assert(dsd_state_tuning_moved(state) == 0);
    select_cc(opts, state, CC_B);
    expect_cc_toast(state, "Applied: P25 control channel -> 852.000000 MHz");
    assert(state->operator_tuned == 0U && dsd_state_tuning_moved(state) == 1);
    freeState(state);

    setup(opts, state);
    start_voice(opts, state);
    dsd_engine_note_run_start(opts, state);
    assert(dsd_app_command_submit(DSD_APP_CMD_RETURN_CC, NULL, 0) == DSD_APP_COMMAND_SUBMIT_QUEUED);
    assert(dsd_app_drain_cmds(opts, state) == 1);
    assert(return_calls + cc_calls > 0 && p25_sm_get_ctx()->state != P25_SM_TUNED);
    assert(dsd_state_tuning_moved(state) == 0);
    freeState(state);
}

static void
test_command_scope(dsd_opts* opts, dsd_state* state) {
    setup(opts, state);
    opts->trunk_scan_enabled = 1;
    select_cc(opts, state, CC_B);
    assert(cc_calls == 0 && state->p25_cc_freq == CC_A);
    opts->trunk_scan_enabled = 0;
    select_cc(opts, state, 0);
    assert(cc_calls == 0);
    select_cc(opts, state, (uint32_t)DSD_TRUNK_FREQ_MAX_HZ + 1U); // one past the trunk ceiling, on every platform
    assert(cc_calls == 0 && state->p25_cc_freq == CC_A);
    /* The entry carries a uint32_t to the selection on every build (issue #671), whose ceiling names the cause; the
       status stays failed. */
    expect_cc_toast(state, "Above 2147.483647 MHz, the trunking limit");
    select_cc(opts, state, UINT32_MAX);
    assert(cc_calls == 0 && state->p25_cc_freq == CC_A);
    select_cc(opts, state, (uint32_t)DSD_TRUNK_FREQ_MAX_HZ); // the ceiling itself is a control channel
    assert(cc_calls == 1 && state->p25_cc_freq == DSD_TRUNK_FREQ_MAX_HZ);
    cc_calls = 0;
    state->p25_cc_freq = state->trunk_cc_freq = CC_A;
    opts->trunk_enable = 0;
    select_cc(opts, state, CC_B);
    assert(cc_calls == 0 && state->p25_cc_freq == CC_A);
    opts->scanner_mode = 1;
    select_cc(opts, state, CC_B);
    assert(cc_calls == 0);
    opts->scanner_mode = 0;
    opts->trunk_enable = 1;
    state->synctype = state->lastsynctype = DSD_SYNC_DMR_BS_DATA_POS;
    select_cc(opts, state, CC_B);
    assert(cc_calls == 0 && state->p25_cc_freq == CC_A);
    state->synctype = DSD_SYNC_NONE;
    noCarrier(opts, state); // Generic trunk activity retires the old P25 evidence.
    assert(state->p25_cc_is_tdma == 2 && state->lastsynctype == DSD_SYNC_NONE);
    select_cc(opts, state, CC_B); // mixed -ft without P25 evidence stays generic
    assert(cc_calls == 0);
    assert(dsd_apply_decode_mode_preset(DSDCFG_MODE_P25P1, DSD_DECODE_PRESET_PROFILE_CLI, opts, state) == 0);
    select_cc(opts, state, CC_B);
    assert(cc_calls == 1 && state->p25_cc_freq == CC_B);
    freeState(state);
}
#endif

int
main(void) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts && state);
    for (int voice = 0; voice < 2; voice++) {
        for (int type = -1; type <= 1; type++) {
            test_selection(opts, state, voice, type);
        }
    }
    test_selection_discards_queued_voice(opts, state);
    test_selection_of_an_unknown_type_under_f2(opts, state);
    test_no_carrier_plays_queued_voice(opts, state);
    test_no_carrier_honours_a_new_hold(opts, state);
    test_allow_list_mutes_queued_voice(opts, state);
    test_return_to_cc_discards_queued_voice(opts, state);
    test_rejected(opts, state, DSD_TRUNK_TUNE_RESULT_FAILED);
    test_rejected(opts, state, DSD_TRUNK_TUNE_RESULT_DEFERRED);
    test_pending(opts, state, 0, 0);
    test_pending(opts, state, 1, 0);
    test_pending(opts, state, 0, 1);
    test_pending(opts, state, 1, 1);
    test_superseded_completion(opts, state);
    test_overrides(opts, state);
    test_secondary_lcn_reseed(opts, state);
    test_cache(opts, state);
#ifdef USE_RADIO
    test_quiet_p25_command(opts, state);
    test_quiet_generic_command(opts, state);
    test_command_scope(opts, state);
    test_selection_tuning_generation(opts, state);
#endif
    dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){0});
    dsd_trunk_tuning_requests_reset();
    free(state);
    free(opts);
    return 0;
}
