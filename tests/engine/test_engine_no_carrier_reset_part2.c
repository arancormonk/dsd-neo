// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* ENGINE_NO_CARRIER_RESET cases: typed, untyped and trunk scan moves, visit caps, the live loop. */

#include <dsd-neo/core/analog_tone.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/channel_mode.h>
#include <dsd-neo/core/file_io.h>
#include <dsd-neo/core/keyring.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/scan_profile.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/core/vocoder.h>
#include <dsd-neo/engine/channel_scan.h>
#include <dsd-neo/engine/frame_processing.h>
#include <dsd-neo/engine/scan_voice_gate.h>
#include <dsd-neo/engine/trunk_scan.h>
#include <dsd-neo/engine/trunk_tuning.h>
#include <dsd-neo/io/rtl_stream_c.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/sockets.h>
#include <dsd-neo/protocol/dmr/dmr.h>
#include <dsd-neo/protocol/dmr/dmr_trunk_sm.h>
#include <dsd-neo/runtime/analog_channel.h>
#include <dsd-neo/runtime/analog_tones.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/decode_mode.h>
#include <dsd-neo/runtime/rtl_stream_metrics_hooks.h>
#include <dsd-neo/runtime/scan_mode.h>
#include <dsd-neo/runtime/scan_options.h>
#include <dsd-neo/runtime/trunk_scan_hooks.h>
#include <dsd-neo/runtime/trunk_tuning_hooks.h>

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "dmr_block_crypto.h"
#include "dmr_mbc_test_support.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "dsd-neo/io/rtl_stream_fwd.h"
#include "no_carrier_reset_fixture.h"
#include "test_env.h"
#include "test_support.h"

#if defined(USE_RADIO) && defined(DSD_NEO_TEST_RTL_WRAP)
#include <dsd-neo/engine/manual_tune.h>
#include <dsd-neo/io/control.h>
#include <dsd-neo/runtime/frame_sync_hooks.h>
#include "checked_media_test_support.h"
#include "manual_tune_pending.h"
#include "scan_owner.h"
#include "scan_quiet.h"
#include "scan_step_untyped.h"
#endif

#ifdef DSD_NEO_TEST_RTL_WRAP
#include <dsd-neo/core/channel_label.h>
#endif

#if defined(USE_RADIO) && defined(DSD_NEO_TEST_RTL_WRAP)
/* The dual-slot decoder hearing direct mode (an MS sync: both slots' voice and LCs on lane 0) behaves as main: no voice
   hold, as on -fr. After a carrier boundary held both slots, a direct-mode frame plays as it came before any LC, burst A
   included (decoded before dmrMS() marks dsd_state::dmr_ms_mode); a repeater frame is still held. */
static int
test_dmr_direct_mode_has_no_voice_hold(char frame[4][24]) {
    char as_it_came[49] = {0};
    int rc = expect_true("direct mode: a fresh decoder records the frame as it came",
                         dmr_hold_fresh_frame(dmr_hold_no_key, frame, as_it_came));
    for (int direct = 0; direct <= 1; direct++) {
        dsd_opts* opts = NULL;
        dsd_state* state = NULL;
        if (init_test_runtime(&opts, &state) != 0) {
            return 1;
        }
        dmr_hold_no_key(opts, state);
        dmr_enc_class_hold(state);
        FILE* recording = tmpfile();
        if (recording == NULL) {
            free_test_runtime(opts, state);
            return 1;
        }
        opts->floating_point = 1;
        opts->dmr_stereo = 1;
        opts->errorbars = 0;
        opts->mbe_out_f = recording;
        state->synctype = direct ? DSD_SYNC_DMR_MS_VOICE : DSD_SYNC_DMR_BS_VOICE_POS;
        state->dmr_ms_mode = 0;
        state->currentslot = 0;
        processMbeFrame(opts, state, DSD_VOICE_PROTOCOL_DMR, NULL, frame, NULL);
        char recorded[49] = {0};
        int ok = fseek(recording, 0, SEEK_SET) == 0;
        opts->mbe_in_f = recording;
        ok = ok && readAmbe2450Data(opts, state, recorded) == 0;
        opts->mbe_in_f = opts->mbe_out_f = NULL;
        (void)fclose(recording);
        if (direct) {
            rc |=
                expect_true("direct mode: after a carrier boundary the frame plays as it came, no hold",
                            ok && state->mbe_slot_muted[0] == 0U && memcmp(recorded, as_it_came, sizeof recorded) == 0);
        } else {
            rc |= expect_true("repeater mode: after a carrier boundary the frame is held",
                              !ok && state->mbe_slot_muted[0] == 1U);
        }
        free_test_runtime(opts, state);
    }
    return rc;
}

/* Direct-mode traffic has no hold, so its checked LCs end none either: a direct-mode slot 2 header (folded onto lane 0)
   leaves both slots' holds the carrier boundary armed, and repeater slot 1 voice heard after it on the same carrier is
   still held until its own LC or PI. */
static int
test_dmr_direct_mode_lc_keeps_the_repeater_holds(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    dmr_hold_no_key(opts, state);
    dmr_enc_class_hold(state);
    uint8_t bits[96];
    DSD_MEMSET(bits, 0, sizeof bits);
    dmr_hop_put_bits(bits, 24U, 101U, 24U);
    dmr_hop_put_bits(bits, 48U, 3003U, 24U);
    uint32_t errors = 0U;
    state->synctype = DSD_SYNC_DMR_MS_VOICE;
    state->lastsynctype = DSD_SYNC_DMR_MS_VOICE;
    state->dmr_ms_mode = 1;
    state->currentslot = 1;
    dmr_flco(opts, state, bits, 1U, &errors, 1U);
    int rc = expect_true("direct mode: a checked slot 2 header ends neither repeater hold",
                         state->dmr_enc_class_held[0] == 1U && state->dmr_enc_class_held[1] == 1U);
    /* Nor does a direct-mode PI header naming a cipher the decoder knows (RC4). */
    uint8_t pi[10] = {0x21U, 0x10U, 0x05U, 0x11U, 0x22U, 0x33U, 0x44U, 0x00U, 0x01U, 0x2FU};
    state->currentslot = 1;
    dmr_pi(opts, state, pi, 1U, 0U);
    rc |= expect_true("direct mode: a checked slot 2 PI header ends neither repeater hold",
                      state->dmr_enc_class_held[0] == 1U && state->dmr_enc_class_held[1] == 1U);
    free_test_runtime(opts, state);
    return rc;
}

/* Without trunking the single-slot decoder (-fr) decodes both slots on one lane, where crypto and call state can mix
   across slots, as on main: the DMR voice hold does not apply there, so after a carrier boundary held both slots, lane
   0's frame plays as it came before any LC says. A slot 2 PI header stays on slot 2's fields (index 1), as on main: only
   LCs are folded onto lane 0. */
static int
test_dmr_mono_has_no_voice_hold(char frame[4][24]) {
    char as_it_came[49] = {0};
    int rc = expect_true("-fr: a fresh decoder records the frame as it came",
                         dmr_hold_fresh_frame(dmr_hold_no_key, frame, as_it_came));
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    dmr_hold_no_key(opts, state);
    opts->dmr_mono = 1;
    opts->trunk_enable = 0;
    state->dmr_stereo = 0;
    state->dmr_ms_mode = 0;
    state->dmr_mono_slot = 0;
    dmr_enc_class_hold(state);
    char recorded[49] = {0};
    rc |= expect_true("-fr: after a carrier boundary lane 0's frame plays as it came, no hold",
                      dmr_hop_record_frame(opts, state, frame, recorded) && state->mbe_slot_muted[0] == 0U
                          && memcmp(recorded, as_it_came, sizeof recorded) == 0);
    dmr_hop_pi_header_on(opts, state, 1, 0x21U);
    rc |= expect_true("-fr: a slot 2 PI header keys slot 2's fields, not lane 0's",
                      state->payload_algidR == 0x21 && state->payload_algid == 0);
    free_test_runtime(opts, state);
    return rc;
}

/* An AES-OFB data packet on slot 1 decrypts with the IV its header's MI expands to, apart from slot 1's voice: the
   voice IV, MI and frame counter (aes_iv, payload_mi, DMRvcL) an AES call on slot 1 is keyed by stay as they were. */
static int
test_dmr_packet_aes_keeps_the_voice_iv(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    const int kid = 0x33;
    state->currentslot = 0;
    state->data_ks_start[0] = 0;
    state->data_block_poc[0] = 28;
    state->data_byte_ctr[0] = 48;
    state->payload_algid = 4;
    state->payload_keyid = kid;
    state->payload_mi = 0x11223344ULL;
    const unsigned long long words[2] = {0x0001020304050607ULL, 0x08090A0B0C0D0E0FULL};
    for (int i = 0; i < 2; i++) {
        state->rkey_array[kid + (i == 0 ? 0x000 : 0x101)] = words[i];
        state->rkey_array_loaded[kid + (i == 0 ? 0x000 : 0x101)] = 1U;
    }
    DSD_MEMSET(state->aes_iv, 0xEE, sizeof(state->aes_iv));
    state->DMRvcL = 5;
    dmr_block_crypto_ctx ctx;
    dmr_block_crypto_load_ctx(state, 0U, 48U, &ctx);
    int rc = expect_true("packet AES: the packet decrypts", dmr_block_crypto_decrypt_payload(state, 0U, &ctx, 0) == 1);
    int iv_kept = 1;
    for (size_t i = 0; i < sizeof(state->aes_iv); i++) {
        iv_kept &= state->aes_iv[i] == 0xEEU;
    }
    rc |= expect_true("packet AES: the voice IV, MI and frame counter stay",
                      iv_kept && state->DMRvcL == 5 && state->payload_mi == 0x11223344ULL);
    free_test_runtime(opts, state);
    return rc;
}

/* The hold's edges: what keys or ends it, per slot, on the single-slot decoder, and the one judge of a trunk move. */
static int
test_dmr_hold_edges(void) {
    char frame[4][24];
    int rc = expect_true("an active voice frame", dmr_hop_active_frame(frame) == 0);
    rc |= test_dmr_hold_forced_key_plays(frame);
    rc |= test_dmr_hold_vendor_keys_play(frame);
    rc |= test_dmr_hold_pi_naming_no_cipher(frame);
    rc |= test_dmr_hold_failed_embedded_lc(frame);
    rc |= test_dmr_hold_failed_embedded_lc_privacy_bit(frame);
    rc |= test_dmr_hold_unread_lc_shape(frame);
    rc |= test_dmr_hold_unread_lc_classifies_the_slot(frame);
    rc |= test_dmr_hold_per_slot();
    rc |= test_dmr_hold_mono_trunked_slot2_header(frame);
    rc |= test_dmr_mono_trunked_lc_stays_on_its_slot();
    rc |= test_dmr_composite_cc_grant_holds_nothing(frame);
    rc |= test_dmr_hold_kirisun_pi_naming_no_cipher(frame);
    rc |= test_dmr_hold_hytera_pi_and_lc(frame);
    rc |= test_dmr_hold_unknown_cipher(frame);
    rc |= test_dmr_hold_heal_keeps_hold(frame);
    rc |= test_dmr_hold_ends_on_the_checked_word(frame);
    rc |= test_dmr_mono_has_no_voice_hold(frame);
    rc |= test_dmr_hold_checked_clear_lc_drops_the_forced_fallback(frame);
    rc |= test_dmr_hold_checked_clear_lc_drops_an_unusable_pi_cipher(frame);
    rc |= test_dmr_direct_mode_has_no_voice_hold(frame);
    rc |= test_dmr_direct_mode_lc_keeps_the_repeater_holds();
    rc |= test_dmr_hold_checked_clear_lc_drops_an_unusable_kirisun_cipher(frame);
    rc |= test_dmr_hold_kirisun_clear_lc_reaches_the_call(frame);
    rc |= test_dmr_enc_lockout_needs_a_checked_lc();
    rc |= test_dmr_packet_aes_keeps_the_voice_iv();
    return rc;
}

/* A trunked follow that leaves the carrier (a voice channel followed from another without a release, a move) forgets
   the left calls' DMR privacy, as a release does; a grant on the carrier the receiver is on keeps it. The DMR machine
   judges the leave (dmr_sm_note_carrier_tune() and its follows), never the engine's tune by its reading of the tuner,
   which can disagree with it on a composite control channel (test_dmr_composite_cc_grant_holds_nothing()). */
int
test_trunk_follow_forgets_dmr_call_privacy(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    dsd_trunk_tuning_requests_reset();
    opts->trunk_enable = opts->use_rigctl = 1;
    opts->audio_in_type = AUDIO_IN_NULL;
    opts->setmod_bw = 0;
    g_rigctl_setfreq_ok = 1;
    const long vc1 = 943187500L;
    const long vc2 = 943212500L;
    int rc = expect_true("the first follow",
                         dsd_engine_trunk_tune_to_freq_request(opts, state, vc1, 0, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    seed_dmr_basic_privacy_call(state, 70ULL);
    rc |= expect_true("a grant on the same carrier",
                      dsd_engine_trunk_tune_to_freq_request(opts, state, vc1, 0, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    rc |= expect_true("keeps the call's privacy bit", state->dmr_so == 0x40U && state->dmr_fid == 0x10U);
    rc |= expect_true("the next voice channel, with no release",
                      dsd_engine_trunk_tune_to_freq_request(opts, state, vc2, 0, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    /* A tune no DMR machine made (another trunk machine's, P25 or NXDN, under -fa or a mixed setup) is judged by the
       engine's reading of the tuner: it forgets what decrypts and holds the next carrier's voice. The FID stays for
       the rows of the calls it leaves. */
    rc |= expect_true("a tune another trunk machine made holds both slots' voice",
                      state->dmr_enc_class_held[0] == 1U && state->dmr_enc_class_held[1] == 1U);
    rc |= expect_true("a voice channel hop: no privacy bit is left, the FID stays for the machine",
                      state->dmr_so == 0U && state->dmr_soR == 0U && state->dmr_enc_class[0] == DMR_ENC_CLASS_NONE
                          && state->dmr_fid == 0x10U && state->dmr_fidR == 0x10U);
    uint32_t keyed_from = 0U;
    rc |= expect_true("a voice channel hop: an unnamed call keys from no left talkgroup",
                      !keyring_dmr_tg_autoload_apply(state, 0U, 0U, &keyed_from) && state->K == 70ULL);
    /* The DMR machine's own tune (dmr_sm_tune_to_freq()) is the machine's to judge: the engine's tune leaves the call's
       privacy and the hold alone, whatever its reading of the tuner (test_dmr_composite_cc_grant_holds_nothing()). */
    seed_dmr_basic_privacy_call(state, 70ULL);
    state->dmr_enc_class_held[0] = state->dmr_enc_class_held[1] = 0U;
    dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){.tune_to_freq_request = dsd_engine_trunk_tune_to_freq_request});
    rc |= expect_true("a DMR machine's tune", dmr_sm_tune_to_freq(opts, state, vc1, NULL) == DSD_TRUNK_TUNE_RESULT_OK);
    dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){0});
    dsd_trunk_tuning_requests_reset();
    rc |= expect_true("the engine leaves a DMR machine's tune to the machine's judgement",
                      state->dmr_so == 0x40U && state->dmr_fid == 0x10U && state->dmr_enc_class_held[0] == 0U
                          && state->dmr_enc_class_held[1] == 0U);
    g_rigctl_setfreq_ok = 0;
    free_test_runtime(opts, state);
    rc |= test_dmr_trunk_hop_leaves_no_call_crypto();
    rc |= test_dmr_rest_move_leaves_no_call_crypto();
    rc |= test_dmr_voice_held_until_the_call_says();
    rc |= test_dmr_hold_edges();
    return rc;
}

/* Issue #644: a -Y row is confirmed on air only by the landing the scan confirmed last, and every later tune
   attempt or displacement takes that away, whatever frequency the receiver may still be on. */
int
test_untyped_row_confirmed_only_by_its_landing(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    if (setup_untyped_keyed_list(opts, state, 995012500, 996012500) != 0) {
        free_test_runtime(opts, state);
        return 1;
    }
    /* The stream started on its source before the scan landed anything: a later start on it is a reopen. */
    dsd_engine_note_stream_source(opts, state, 0);
    rc |= confirmed_rows_are("never landed", state, 0, 0);
    rc |= expect_true("lands row 0", land_untyped_row(opts, state, 0));
    rc |= confirmed_rows_are("row 0 landed", state, 1, 0);
    /* A stream gap stays on the carrier. */
    dsd_engine_carrier_boundary(opts, state, DSD_CARRIER_BOUNDARY_STREAM_GAP, 0);
    rc |= confirmed_rows_are("a stream gap keeps it", state, 1, 0);

    /* A step still pending: neither the row left nor the row tuned, until it lands. */
    g_rtl_timeout_outstanding = 1;
    g_rtl_tune_result = RTL_STREAM_TUNE_TIMEOUT;
    rc |= expect_true("steps into a timeout", dsd_engine_scan_untyped_enter_row(opts, state, 1, (double)time(NULL))
                                                  == DSD_UNTYPED_STEP_PENDING);
    g_rtl_timeout_outstanding = 0;
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    rc |= confirmed_rows_are("a pending step", state, 0, 0);
    land_outstanding_tune(&g_retune_in_flight, DSD_TRUNK_TUNE_RESULT_OK);
    rc |= expect_true("the pending step lands", dsd_engine_scan_untyped_poll(opts, state) == DSD_MANUAL_TUNE_LANDED);
    rc |= confirmed_rows_are("the pending step landed", state, 0, 1);

    /* A failed step, and one a front end moved for before another refused it. */
    g_rtl_tune_result = RTL_STREAM_TUNE_FAILED;
    rc |= expect_true("a refused step",
                      dsd_engine_scan_untyped_enter_row(opts, state, 0, (double)time(NULL)) == DSD_UNTYPED_STEP_FAILED);
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    rc |= confirmed_rows_are("a refused step", state, 0, 0);
    rc |= expect_true("lands row 1 again", land_untyped_row(opts, state, 1));
    opts->use_rigctl = 1;
    opts->rigctl_sockfd = DSD_INVALID_SOCKET;
    opts->setmod_bw = 0;
    g_rigctl_setfreq_ok = 1;
    g_rtl_tune_result = RTL_STREAM_TUNE_FAILED;
    rc |= expect_true("a partial step", dsd_engine_scan_untyped_enter_row(opts, state, 0, (double)time(NULL))
                                            == DSD_UNTYPED_STEP_FAILED_MOVED);
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    rc |= confirmed_rows_are("a partial step", state, 0, 0);
    opts->use_rigctl = 0;
    g_rigctl_setfreq_ok = 0;

    /* The operator's tune, a stream reopen, a rewrite of the row, another list and the pause each displace it. */
    rc |= expect_true("lands row 0 again", land_untyped_row(opts, state, 0));
    dsd_engine_carrier_boundary(opts, state, DSD_CARRIER_BOUNDARY_TUNE, 0);
    rc |= confirmed_rows_are("a manual tune", state, 0, 0);
    rc |= expect_true("lands row 0 after the tune", land_untyped_row(opts, state, 0));
    dsd_engine_note_stream_source(opts, state, 0);
    rc |= confirmed_rows_are("a stream reopen on the same source", state, 0, 0);
    rc |= expect_true("lands row 0 after the reopen", land_untyped_row(opts, state, 0));
    state->trunk_lcn_freq[0] = 997012500;
    rc |= confirmed_rows_are("the row rewritten in place", state, 0, 0);
    state->trunk_lcn_freq[0] = 995012500;
    rc |= confirmed_rows_are("the row's frequency put back", state, 1, 0);
    const uint64_t list_rev = state->lcn_list_rev;
    state->lcn_list_rev = list_rev + 1U;
    rc |= confirmed_rows_are("another list", state, 0, 0);
    state->lcn_list_rev = list_rev;
    state->lcn_scan_paused = 1U;
    state->lcn_scan_resume_pending = 1U;
    rc |= confirmed_rows_are("a resume pending", state, 0, 0);
    state->lcn_scan_paused = 0U;
    state->lcn_scan_resume_pending = 0U;
    rc |= confirmed_rows_are("the resume flags cleared", state, 1, 0);
    /* A walk's tune still pending: the movement is outstanding, whatever landing is still recorded. */
    dsd_engine_manual_tune_note_lcn_cycle(state, 4242U, 996012500U, 995012500U, 1, 1, 1);
    rc |= confirmed_rows_are("a walk pending", state, 0, 0);
    dsd_engine_manual_tune_supersede(state);
    while (dsd_engine_manual_tune_poll(NULL, NULL) != DSD_MANUAL_TUNE_NONE) {}
    rc |= confirmed_rows_are("the walk dropped", state, 1, 0);
    g_rtl_timeout_outstanding = 1;
    g_rtl_tune_result = RTL_STREAM_TUNE_TIMEOUT;
    rc |= expect_true("walks into a timeout",
                      dsd_engine_channel_scan_walk_row(opts, state, 1, 1) == DSD_SCAN_WALK_PENDING);
    g_rtl_timeout_outstanding = 0;
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    rc |= confirmed_rows_are("a walk tuned", state, 0, 0);
    land_outstanding_tune(&g_retune_in_flight, DSD_TRUNK_TUNE_RESULT_OK);
    rc |= expect_true("the walk lands", dsd_engine_scan_untyped_poll(opts, state) == DSD_MANUAL_TUNE_LANDED);
    rc |= confirmed_rows_are("the walk landed", state, 0, 1);
    (void)dsd_engine_channel_scan_pause(opts, state, 1);
    rc |= confirmed_rows_are("a pause", state, 0, 0);
    free_test_runtime(opts, state);
    return rc;
}

static int
frame_was(const char* tag, int frame, const char* label, unsigned long long rkey) {
    if (frame >= FAKE_FRAMES_MAX || strcmp(g_frame_label[frame], label) != 0 || g_frame_rkey[frame] != rkey) {
        DSD_FPRINTF(stderr, "%s: frame %d decoded under \"%s\", rkey %llu (want \"%s\", %llu)\n", tag, frame,
                    frame < FAKE_FRAMES_MAX ? g_frame_label[frame] : "?",
                    frame < FAKE_FRAMES_MAX ? g_frame_rkey[frame] : 0ULL, label, rkey);
        return 1;
    }
    return 0;
}

/* Issue #834 R1: a sync the live loop's hunt returns is no activity to a scan quiet check: frames whose protocol's gate
   checked nothing (YSF, D-STAR and DMR syncs alike) move no activity sequence and leave nothing pending once each ends.
   A frame its gate passed (PROVEN) moves it once a frame, and one that left a PARTIAL verdict holds the check back for
   its hold. With the setting off nothing moves (one load). */
int
test_live_loop_counts_only_checked_frames(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    /* The PARTIAL holds run on the decode clock: frozen, a host pause cannot end one before it is looked at. */
    dsd_decode_clock_use_test(FROZEN_DECODE_T0_NS);
    dsd_engine_scan_owner* owner = dsd_engine_scan_owner_ensure(state);
    int rc = expect_true("a scan owner", owner != NULL);
    static const int k_types[] = {DSD_SYNC_YSF_POS, DSD_SYNC_DSTAR_VOICE_POS, DSD_SYNC_DMR_BS_DATA_POS};
    for (size_t i = 0; owner && i < sizeof k_types / sizeof k_types[0]; i++) {
        for (int on = 0; on <= 1; on++) {
            opts->scan_skip_silent = on;
            g_frame_sync_type = k_types[i];
            const uint64_t before = owner->activity_seq;
            run_synced_frames(opts, state, 2, -1);
            const uint64_t rejected = owner->activity_seq - before;
            const int left_pending = owner->frame_pending != 0U || owner->pending_until_m > 0.0;
            run_synced_frames_noting(opts, state, 2, -1, DSD_CONTENT_EVIDENCE_PROVEN, 0U);
            const uint64_t proven = owner->activity_seq - before - rejected;
            run_synced_frames_noting(opts, state, 2, -1, DSD_CONTENT_EVIDENCE_PARTIAL, 160U);
            const int partial_holds = owner->pending_until_m > dsd_decode_now_mono_s();
            if (rejected != 0U || left_pending || proven != (on ? 3U : 0U) || partial_holds != on
                || owner->frame_pending != 0U || owner->activity_seq - before != proven) {
                DSD_FPRINTF(stderr,
                            "FAIL #834: sync type %d with skip-silent %d: rejected frames moved %llu (pending %d), "
                            "proven ones %llu, partial ones hold %d\n",
                            k_types[i], on, (unsigned long long)rejected, left_pending, (unsigned long long)proven,
                            partial_holds);
                rc = 1;
            }
            dsd_engine_scan_quiet_pending_reset(state);
        }
    }
    /* A stream gap cuts what was waited for: its carrier boundary drops the wait. */
    opts->scan_skip_silent = 1;
    run_synced_frames_noting(opts, state, 0, -1, DSD_CONTENT_EVIDENCE_PARTIAL, 160U);
    const int held = owner && owner->pending_until_m > 0.0;
    dsd_engine_carrier_boundary(opts, state, DSD_CARRIER_BOUNDARY_STREAM_GAP, 0);
    rc |= expect_true("a stream gap drops a pending verdict", held && owner->pending_until_m < 1e-9);
    g_frame_sync_type = DSD_SYNC_NXDN_POS;
    opts->scan_skip_silent = 0;
    free_test_runtime(opts, state);
    dsd_decode_clock_use_system();
    return rc;
}

/* Issue #834: a provisional P25 sync (a tolerant word, held until its NID or window verdict) is activity to a scan quiet
   check only once that verdict passed, as any sync is (R1): its frame's PROVEN note comes from behind the verdict. A
   noise near-miss whose verdict fails is put back everywhere else, and must not end a silent channel's quiet check:
   frames 1 and 3 fail, frame 2 passes, so the sequence moves once with skip-silent on, for every kind of candidate, and
   no frame is left pending. With the setting off it stays. */
int
test_live_loop_provisional_syncs_move_the_quiet_sequence_on_their_verdict(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    dsd_engine_scan_owner* owner = dsd_engine_scan_owner_ensure(state);
    int rc = expect_true("a scan owner", owner != NULL);

    static const struct {
        int candidate;
        int sync_type;
    } k_kinds[] = {{1, DSD_SYNC_P25P1_POS}, {2, DSD_SYNC_P25P1_NEG}, {3, DSD_SYNC_P25P2_POS}};

    for (size_t i = 0; owner && i < sizeof k_kinds / sizeof k_kinds[0]; i++) {
        for (int on = 0; on <= 1; on++) {
            opts->scan_skip_silent = on;
            g_frame_candidate = k_kinds[i].candidate;
            g_frame_sync_type = k_kinds[i].sync_type;
            DSD_MEMSET(g_frame_candidate_passes, 0, sizeof g_frame_candidate_passes);
            g_frame_candidate_passes[2] = 1;
            g_frame_candidate_frames = 0;
            const uint64_t before = owner->activity_seq;
            run_synced_frames(opts, state, 3, -1);
            if (g_frame_candidate_frames != 3 || owner->activity_seq != before + (on ? 1U : 0U)
                || owner->frame_pending != 0U) {
                DSD_FPRINTF(
                    stderr,
                    "FAIL #834: candidate kind %d with skip-silent %d: %d provisional frames moved the sequence "
                    "by %llu (frame left pending %u)\n",
                    k_kinds[i].candidate, on, g_frame_candidate_frames,
                    (unsigned long long)(owner->activity_seq - before), (unsigned)owner->frame_pending);
                rc = 1;
            }
        }
    }
    g_frame_candidate = 0;
    DSD_MEMSET(g_frame_candidate_passes, 0, sizeof g_frame_candidate_passes);
    g_frame_sync_type = DSD_SYNC_NXDN_POS;
    opts->scan_skip_silent = 0;
    free_test_runtime(opts, state);
    return rc;
}

/* Issue #671 (B22, through the live loop): a scan stops on a busy row, so a row whose tune timed out usually lands and
   syncs at once, inside one reception. The live loop's synced-frames pass must end that reception as the landing comes,
   before another frame decodes, so the outer pass commits the row and the frames after the landing decode under the new
   row's name and keys, not for a whole reception under the row left. */
int
test_legacy_step_landing_ends_the_reception_on_it(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    /* The 1 s hangtime runs on the decode clock, and a frame boundary past it yields: frozen, a host pause between the
       landing and the frames cannot cut the reception. */
    dsd_decode_clock_use_test(FROZEN_DECODE_T0_NS);
    if (setup_untyped_keyed_list(opts, state, 995012500, 996012500) != 0
        || dsd_state_trunk_lcn_name_set(state, 0U, "ALPHA") != 0
        || dsd_state_trunk_lcn_name_set(state, 1U, "BRAVO") != 0) {
        free_test_runtime(opts, state);
        dsd_decode_clock_use_system();
        return 1;
    }
    /* Row 0 lands at once: the reception on it decodes under ALPHA and its keys. */
    state->last_cc_sync_time = dsd_decode_time() - 11;
    noCarrier(opts, state);
    run_synced_frames(opts, state, 1, -1);
    rc |= expect_true("mid-reception-row-0-frames", g_frame_count == 2);
    rc |= frame_was("mid-reception-row-0", 0, "ALPHA", 999ULL);

    /* Row 1's tune times out. The hunt syncs, and the controller lands row 1 while frame 1 decodes; the hunt goes on
       finding sync, now on row 1. */
    (void)step_into_a_timed_out_tune(opts, state);
    rc |= expect_true("mid-reception-row-1-pending", g_retune_in_flight.active && state->lcn_freq_roll == 1);
    /* The reception's syncs keep the hangtime anchor fresh (a DMR or P25 hunt stamps it on raw syncs): only the
       landing ends it. */
    state->last_cc_sync_time = dsd_decode_time();
    run_synced_frames(opts, state, 6, 1);
    if (g_frame_count != 2) {
        DSD_FPRINTF(stderr, "mid-reception: %d frames decoded in the reception the landing came in (want 2)\n",
                    g_frame_count);
    }
    rc |= expect_true("mid-reception-ends-at-the-landing", g_frame_count == 2 && state->synctype == DSD_SYNC_NONE);
    rc |= frame_was("mid-reception-before-landing", 1, "ALPHA", 999ULL);

    /* The outer pass commits the row; the next reception decodes under BRAVO, whose list row carries no keys. */
    rc |= expect_true("mid-reception-outer-pass-commits",
                      dsd_engine_scan_untyped_poll(opts, state) == DSD_MANUAL_TUNE_LANDED && state->lcn_freq_roll == 2);
    run_synced_frames(opts, state, 1, -1);
    rc |= expect_true("mid-reception-next-reception-frames", g_frame_count == 2);
    rc |= frame_was("mid-reception-after-landing", 0, "BRAVO", 0ULL);
    rc |= frame_was("mid-reception-after-landing", 1, "BRAVO", 0ULL);
    free_test_runtime(opts, state);
    dsd_decode_clock_use_system();
    return rc;
}

/* Issue #671 (N8, N10), through the real untyped step. A step's tune staged before a pause never commits after it, but
   its landing still moved the receiver, so the carrier boundary runs for the move. A resume of the paused list whose
   row tune times out stays paused, naming no row, until the tune lands: a reception heard meanwhile decodes under no
   row's name or keys, and a second resume tunes nothing. The landing ends that reception, commits the row and only
   then publishes the scan. A resume's late failure leaves the scan paused, with the reason on the status line. */
int
test_untyped_resume_waits_for_its_row(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    if (setup_untyped_keyed_list(opts, state, 976012500, 977012500) != 0
        || dsd_state_trunk_lcn_name_set(state, 0U, "ALPHA") != 0
        || dsd_state_trunk_lcn_name_set(state, 1U, "BRAVO") != 0) {
        free_test_runtime(opts, state);
        return 1;
    }
    (void)step_into_a_timed_out_tune(opts, state);
    rc |= expect_true("pause-staged-step-pending", g_retune_in_flight.active && state->lcn_freq_roll == 0);
    (void)dsd_engine_channel_scan_pause(opts, state, 0);
    uint32_t carrier_seq = state->carrier_seq;
    land_outstanding_tune(&g_retune_in_flight, DSD_TRUNK_TUNE_RESULT_OK);
    rc |= expect_true("pause-staged-step-landing-taken",
                      dsd_engine_scan_untyped_poll(opts, state) == DSD_MANUAL_TUNE_LANDED);
    rc |= expect_true("pause-staged-step-commits-nothing", state->lcn_freq_roll == 0 && state->rkey_array[9] == 0ULL);
    rc |= expect_true("pause-staged-step-landing-runs-the-boundary", state->carrier_seq == carrier_seq + 1U);
    rc |= expect_true("pause-staged-step-stays-paused", opts->scanner_mode == 0 && state->lcn_scan_paused == 1);

    /* The resume's row (row 0, from the kept cursor) times out. */
    g_rtl_timeout_outstanding = 1;
    g_rtl_tune_result = RTL_STREAM_TUNE_TIMEOUT;
    rc |= expect_true("resume-times-out", dsd_engine_channel_scan_resume(opts, state) == DSD_SCAN_RESUME_PENDING
                                              && g_rtl_tune_freq == 976012500U);
    g_rtl_timeout_outstanding = 0;
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    rc |= expect_true("resume-pending-stays-paused",
                      opts->scanner_mode == 0 && state->lcn_scan_paused == 1 && state->lcn_scan_resume_pending == 1
                          && state->operator_tuned == 1 && state->lcn_freq_roll == 0 && state->rkey_array[9] == 0ULL);
    const int tune_calls = g_rtl_tune_calls;
    rc |=
        expect_true("resume-again-tunes-nothing", dsd_engine_channel_scan_resume(opts, state) == DSD_SCAN_RESUME_PENDING
                                                      && g_rtl_tune_calls == tune_calls && g_retune_in_flight.active);
    run_synced_frames(opts, state, 1, -1);
    rc |= expect_true("resume-pending-reception-frames", g_frame_count == 2);
    rc |= frame_was("resume-pending-reception", 0, "", 0ULL);
    rc |= frame_was("resume-pending-reception", 1, "", 0ULL);

    /* The row lands while a reception decodes: it ends there, still unnamed, and the outer pass commits the row. */
    run_synced_frames(opts, state, 6, 1);
    rc |= expect_true("resume-landing-ends-the-reception", g_frame_count == 2 && state->synctype == DSD_SYNC_NONE);
    rc |= frame_was("resume-landing-reception", 1, "", 0ULL);
    rc |= expect_true("resume-landing-polled", dsd_engine_scan_untyped_poll(opts, state) == DSD_MANUAL_TUNE_LANDED);
    rc |= expect_true("resume-landing-publishes-the-scan",
                      opts->scanner_mode == 1 && state->lcn_scan_paused == 0 && state->lcn_scan_resume_pending == 0
                          && state->operator_tuned == 0 && state->lcn_freq_roll == 1);
    run_synced_frames(opts, state, 1, -1);
    rc |= frame_was("resume-landed-reception", 0, "ALPHA", 999ULL);

    /* Paused again, the next resume's row (row 1) times out and fails late. */
    (void)dsd_engine_channel_scan_pause(opts, state, 0);
    rc |= expect_true("pause-leaves-the-row-keys", state->rkey_array[9] == 0ULL && opts->scanner_mode == 0);
    g_rtl_timeout_outstanding = 1;
    g_rtl_tune_result = RTL_STREAM_TUNE_TIMEOUT;
    rc |= expect_true("resume-row-1-times-out", dsd_engine_channel_scan_resume(opts, state) == DSD_SCAN_RESUME_PENDING
                                                    && g_rtl_tune_freq == 977012500U);
    g_rtl_timeout_outstanding = 0;
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    g_rtl_last_applied_hz = 976012500U;
    state->ui_msg[0] = '\0';
    /* A transmission heard on the manual frequency while the row was outstanding: the receiver never left it. */
    const dsd_call_observation heard = {.protocol = DSD_SYNC_ANALOG, .slot = 0U, .kind = DSD_CALL_KIND_VOICE};
    rc |= expect_true("resume-pending-call-heard", dsd_call_state_observe(state, &heard, DSD_CALL_BOUNDARY_BEGIN) == 1);
    land_outstanding_tune(&g_retune_in_flight, DSD_TRUNK_TUNE_RESULT_FAILED);
    rc |=
        expect_true("resume-late-failure-polled", dsd_engine_scan_untyped_poll(opts, state) == DSD_MANUAL_TUNE_FAILED);
    dsd_call_snapshot heard_call;
    rc |= expect_true("resume-late-failure-keeps-the-call-heard",
                      dsd_call_state_get(state, 0U, &heard_call) > 0 && heard_call.phase == DSD_CALL_PHASE_ACTIVE);
    rc |= expect_true("resume-late-failure-stays-paused",
                      opts->scanner_mode == 0 && state->lcn_scan_paused == 1 && state->lcn_scan_resume_pending == 0
                          && state->operator_tuned == 1 && state->lcn_freq_roll == 1);
    if (strcmp(state->ui_msg, "Scan stays paused: tune to 977.012500 MHz failed") != 0) {
        DSD_FPRINTF(stderr, "resume late failure toast: \"%s\"\n", state->ui_msg);
    }
    rc |= expect_true("resume-late-failure-says-why",
                      strcmp(state->ui_msg, "Scan stays paused: tune to 977.012500 MHz failed") == 0);

    /* A resume whose row lands at once runs at once. */
    rc |= expect_true("resume-lands-at-once", dsd_engine_channel_scan_resume(opts, state) == DSD_SCAN_RESUME_LANDED
                                                  && opts->scanner_mode == 1 && state->lcn_freq_roll == 2
                                                  && g_rtl_tune_freq == 977012500U);
    free_test_runtime(opts, state);
    return rc;
}

/* Issue #666: an untyped list of @p count rows (up to 3, from 961.0125 MHz in 1 MHz steps) named ALPHA, BRAVO, CHARLIE,
   row 0 keyed as setup_untyped_keyed_list() keys it, and row @p avoided (-1: none) avoided. */
static int
setup_untyped_named_list(dsd_opts* opts, dsd_state* state, int count, int avoided) {
    static const char* const k_names[] = {"ALPHA", "BRAVO", "CHARLIE"};
    if (setup_untyped_keyed_list(opts, state, 961012500, 962012500) != 0) {
        return -1;
    }
    state->trunk_lcn_freq[2] = 963012500;
    state->lcn_freq_count = count;
    for (int row = 0; row < count; row++) {
        if (dsd_state_trunk_lcn_name_set(state, (size_t)row, k_names[row]) != 0) {
            return -1;
        }
    }
    return avoided >= 0 ? dsd_state_trunk_lcn_avoid_set(state, (size_t)avoided, 1) : 0;
}

/* The timed untyped step, due now. */
void
untyped_step_now(dsd_opts* opts, dsd_state* state) {
    state->last_cc_sync_time = time(NULL) - 11;
    noCarrier(opts, state);
}

/* A group call on slot 0 for talkgroup @p tg, never rendered: its label is resolved when it ends. */
int
open_unrendered_call(dsd_state* state, uint32_t tg) {
    dsd_call_observation call = {0};
    call.protocol = DSD_SYNC_NXDN_POS;
    call.slot = 0U;
    call.kind = DSD_CALL_KIND_GROUP_VOICE;
    call.ota_target_id = tg;
    call.policy_target_id = tg;
    call.ota_source_id = 4242U;
    call.observed_m = dsd_decode_now_mono_s();
    return dsd_call_state_observe(state, &call, DSD_CALL_BOUNDARY_BEGIN) == 1 ? 0 : 1;
}

/* The label the history row of talkgroup @p tg's call carries ("?" with no row). */
const char*
history_label_of(const dsd_state* state, uint32_t tg) {
    for (int i = 0; i < DSD_EVENT_HISTORY_LEN; i++) {
        const Event_History* row = &state->event_history_s[0].Event_History_Items[i];
        if (row->target_id == tg && row->channel_label_resolved) {
            return row->channel_label;
        }
    }
    return "?";
}

int
expect_label(const char* tag, const char* got, const char* want) {
    if (strcmp(got, want) != 0) {
        DSD_FPRINTF(stderr, "%s: label \"%s\" (want \"%s\")\n", tag, got, want);
        return 1;
    }
    return 0;
}

int
expect_live_label(const char* tag, const dsd_opts* opts, const dsd_state* state, const char* want) {
    char label[DSD_CHANNEL_LABEL_SIZE];
    (void)dsd_channel_label_current(opts, state, label, sizeof label);
    return expect_label(tag, label, want);
}

/* One step's outgoing call (issue #666, N1): the list of @p count rows with @p avoided avoided steps @p before times,
   a call opens, never rendered, and the next step lands on another row. The carrier boundary ends the call, which takes
   the label of the row it was heard on: @p want. */
static int
untyped_outgoing_call_case(const char* what, int count, int avoided, int before, const char* want) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    if (setup_untyped_named_list(opts, state, count, avoided) != 0) {
        free_test_runtime(opts, state);
        return 1;
    }
    for (int i = 0; i < before; i++) {
        untyped_step_now(opts, state);
    }
    const int heard = state->lcn_freq_roll - 1;
    rc |= expect_case(what, "the call opens", open_unrendered_call(state, 5101U) == 0);
    untyped_step_now(opts, state);
    rc |= expect_case(what, "the step landed on another row", state->lcn_freq_roll - 1 != heard);
    dsd_call_snapshot ended;
    rc |= expect_case(what, "the call ended",
                      dsd_call_state_get(state, 0U, &ended) > 0 && ended.phase == DSD_CALL_PHASE_ENDED);
    rc |= expect_label(what, history_label_of(state, 5101U), want);
    free_test_runtime(opts, state);
    return rc;
}

/* Issue #666 (N1, B12's residual): the timed untyped step moved the cursor to the row it selected before its tune, and
   the outgoing call ends at the carrier boundary after that, so a call never rendered took the label of the row before
   the new cursor: a row the step skipped over (an avoided row), or none after a wrap. It takes the row heard. The
   adjacent step was already right (issue #671 commits the row after the boundary) and stays so. */
int
test_untyped_step_names_the_outgoing_call_after_the_row_heard(void) {
    int rc = 0;
    rc |= untyped_outgoing_call_case("outgoing call past an avoided row", 3, 1, 1, "ALPHA");
    rc |= untyped_outgoing_call_case("outgoing call across the wrap", 2, -1, 2, "BRAVO");
    rc |= untyped_outgoing_call_case("outgoing call to the adjacent row", 2, -1, 1, "ALPHA");
    return rc;
}

/* Issue #666 (N1): a step that has not landed -- its tune refused, or still pending -- leaves the receiver on the row
   heard, though it moved the cursor to the row it selected (past an avoided one), or past that row once its front end
   refused it (B1). Calls heard meanwhile are named after the row heard, and Avoid targets it; the landing then makes
   the new row the one heard. */
int
test_untyped_unlanded_step_keeps_the_row_heard(void) {
    int rc = 0;
    for (int pending = 0; pending <= 1; pending++) {
        const char* what = pending ? "pending step" : "refused step";
        dsd_opts* opts = NULL;
        dsd_state* state = NULL;
        if (init_test_runtime(&opts, &state) != 0) {
            return 1;
        }
        if (setup_untyped_named_list(opts, state, 3, 1) != 0) {
            free_test_runtime(opts, state);
            return 1;
        }
        untyped_step_now(opts, state);
        rc |= expect_case(what, "row 0 heard", dsd_state_lcn_heard_row(state) == 0 && state->lcn_freq_roll == 1);
        if (pending) {
            (void)step_into_a_timed_out_tune(opts, state);
        } else {
            g_rtl_tune_result = RTL_STREAM_TUNE_FAILED;
            untyped_step_now(opts, state);
            g_rtl_tune_result = RTL_STREAM_TUNE_OK;
        }
        rc |= expect_case(what, "the step tried row 2", g_rtl_tune_freq == 963012500U);
        rc |= expect_case(what, pending ? "the cursor is on the row it selected" : "the cursor passed the refused row",
                          state->lcn_freq_roll == (pending ? 2 : 3));
        rc |= expect_case(what, "row 0 is still the row heard", dsd_state_lcn_heard_row(state) == 0);
        rc |= expect_case(what, "and the row on air", dsd_engine_channel_scan_on_air_row(state) == 0);
        rc |= expect_live_label(what, opts, state, "ALPHA");
        if (pending) {
            land_outstanding_tune(&g_retune_in_flight, DSD_TRUNK_TUNE_RESULT_OK);
            rc |= expect_case(what, "the landing polls",
                              dsd_engine_scan_untyped_poll(opts, state) == DSD_MANUAL_TUNE_LANDED);
            rc |= expect_case(what, "the landing makes row 2 the row heard",
                              dsd_state_lcn_heard_row(state) == 2 && state->lcn_freq_roll == 3);
            rc |= expect_live_label(what, opts, state, "CHARLIE");
        }
        free_test_runtime(opts, state);
    }
    return rc;
}

/* Issue #666 (review gate G1): the first timed step on a list no step has landed on, its row refused at once or after
   it was pending. The refusal moved the cursor past row 0, and with no row recorded the row heard fell back to the row
   before the cursor: row 0, never tuned, which then named the calls and stood as the row on air for Avoid. There is
   no row heard until a step lands one. */
int
test_untyped_first_refusal_names_no_row(void) {
    int rc = 0;
    for (int late = 0; late <= 1; late++) {
        const char* what = late ? "late refusal" : "refusal";
        dsd_opts* opts = NULL;
        dsd_state* state = NULL;
        if (init_test_runtime(&opts, &state) != 0) {
            return 1;
        }
        if (setup_untyped_named_list(opts, state, 3, -1) != 0) {
            free_test_runtime(opts, state);
            return 1;
        }
        if (late) {
            (void)step_into_a_timed_out_tune(opts, state);
            land_outstanding_tune(&g_retune_in_flight, DSD_TRUNK_TUNE_RESULT_FAILED);
            rc |= expect_case(what, "the late failure polls",
                              dsd_engine_scan_untyped_poll(opts, state) == DSD_MANUAL_TUNE_FAILED);
        } else {
            g_rtl_tune_result = RTL_STREAM_TUNE_FAILED;
            untyped_step_now(opts, state);
            g_rtl_tune_result = RTL_STREAM_TUNE_OK;
        }
        rc |= expect_case(what, "the step tried row 0", g_rtl_tune_freq == 961012500U);
        rc |= expect_case(what, "the cursor passed row 0", state->lcn_freq_roll == 1);
        rc |= expect_case(what, "no row heard", dsd_state_lcn_heard_row(state) == -1);
        rc |= expect_case(what, "none on air", dsd_engine_channel_scan_on_air_row(state) == -1);
        rc |= expect_live_label(what, opts, state, "");
        untyped_step_now(opts, state);
        rc |= expect_case(what, "the next step lands row 1",
                          g_rtl_tune_freq == 962012500U && dsd_state_lcn_heard_row(state) == 1);
        rc |= expect_live_label(what, opts, state, "BRAVO");
        free_test_runtime(opts, state);
    }
    return rc;
}

/* Issue #666 (B3, B12): the timed untyped step records the row heard when a row with a frequency lands, never at a
   placeholder park, which leaves the receiver where it was. A list with nowhere else to go but the row heard (the
   other row a placeholder) is no other row to take rejected traffic to, though the cursor stands past the placeholder:
   it named the placeholder as the row on air, which made the row heard "another row". */
int
test_untyped_park_keeps_the_row_heard(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    if (setup_untyped_named_list(opts, state, 3, -1) != 0) {
        free_test_runtime(opts, state);
        return 1;
    }
    state->trunk_lcn_freq[1] = 0;
    rc |= expect_true("park-nothing-heard-yet", dsd_state_lcn_heard_row(state) == -1);
    untyped_step_now(opts, state);
    rc |= expect_true("park-row-0-heard", state->lcn_on_air_row == 0 && dsd_state_lcn_heard_row(state) == 0);
    const int tunes = g_rtl_tune_calls;
    untyped_step_now(opts, state);
    rc |= expect_true("park-parks-without-a-tune", g_rtl_tune_calls == tunes && state->lcn_freq_roll == 2);
    rc |= expect_true("park-keeps-row-0-heard",
                      dsd_state_lcn_heard_row(state) == 0 && dsd_engine_channel_scan_on_air_row(state) == 0);
    rc |= expect_live_label("park-keeps-the-label", opts, state, "ALPHA");
    /* Row 2 out of reach (avoided): only the row heard and the placeholder are left. */
    rc |= expect_true("park-avoid-row-2", dsd_state_trunk_lcn_avoid_set(state, 2U, 1) == 0);
    rc |= expect_true("park-no-other-row", dsd_engine_channel_scan_has_other_row(opts, state) == 0);
    rc |= expect_true("park-unavoid-row-2", dsd_state_trunk_lcn_avoid_set(state, 2U, 0) == 0);
    rc |= expect_true("park-row-2-is-another-row", dsd_engine_channel_scan_has_other_row(opts, state) == 1);
    untyped_step_now(opts, state);
    rc |= expect_true("park-then-row-2-heard", g_rtl_tune_freq == 963012500U && state->lcn_freq_roll == 3
                                                   && dsd_state_lcn_heard_row(state) == 2);
    free_test_runtime(opts, state);
    return rc;
}

/* Issue #666 (B1): a row its front end refuses (here the RTL tune; a rigctl peer answering RPRT -1 for a frequency out
   of its band is the field case) held the timed untyped step for good. The step left the cursor on it, so every later
   step retried it and the rows after it were never visited. The cursor now moves past a refused row, and only the
   cursor: the row heard, its name and its keys stay with the row the receiver is still on. A deferred tune is no
   refusal, so its row is tried again. */
int
test_untyped_step_passes_a_refused_row(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    if (setup_untyped_named_list(opts, state, 3, -1) != 0) {
        free_test_runtime(opts, state);
        return 1;
    }
    untyped_step_now(opts, state);
    rc |= expect_true("refused-row-a-lands", state->lcn_freq_roll == 1 && dsd_state_lcn_heard_row(state) == 0);

    g_rtl_tune_result = RTL_STREAM_TUNE_DEFERRED;
    untyped_step_now(opts, state);
    rc |= expect_true("refused-row-deferred-tries-x", g_rtl_tune_freq == 962012500U);
    rc |= expect_true("refused-row-deferred-keeps-the-cursor", state->lcn_freq_roll == 1);

    g_rtl_tune_result = RTL_STREAM_TUNE_FAILED;
    untyped_step_now(opts, state);
    rc |= expect_true("refused-row-x-tried-again", g_rtl_tune_freq == 962012500U);
    rc |= expect_true("refused-row-x-passed", state->lcn_freq_roll == 2);
    rc |=
        expect_true("refused-row-a-still-heard", dsd_state_lcn_heard_row(state) == 0 && state->rkey_array[9] == 999ULL);
    rc |= expect_live_label("refused-row-a-still-named", opts, state, "ALPHA");

    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    untyped_step_now(opts, state);
    if (g_rtl_tune_freq != 963012500U) {
        DSD_FPRINTF(stderr, "refused row: the next step tuned %u Hz (want 963012500 Hz)\n", g_rtl_tune_freq);
    }
    rc |= expect_true("refused-row-b-reached", g_rtl_tune_freq == 963012500U && state->lcn_freq_roll == 3
                                                   && dsd_state_lcn_heard_row(state) == 2);
    rc |= expect_live_label("refused-row-b-named", opts, state, "CHARLIE");
    free_test_runtime(opts, state);
    return rc;
}

/* Issue #666 (F8): the timed untyped step is forward navigation, so it drops the row a refused Previous left to retry,
   even when its own row is refused: the next Previous then starts before the row heard again, not before the row an
   earlier Previous was refused on. */
int
test_untyped_step_drops_a_previous_retry(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    if (setup_untyped_named_list(opts, state, 3, -1) != 0) {
        free_test_runtime(opts, state);
        return 1;
    }
    untyped_step_now(opts, state);
    dsd_state_lcn_back_retry_note(state, 2);
    rc |= expect_true("previous-retry-noted", dsd_state_lcn_back_retry_row(state) == 2);
    /* A step that lands writes the row heard, which drops the retry anyway; a refused one writes nothing. */
    g_rtl_tune_result = RTL_STREAM_TUNE_FAILED;
    untyped_step_now(opts, state);
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    rc |= expect_true("previous-retry-step-refused", g_rtl_tune_freq == 962012500U && state->lcn_freq_roll == 2
                                                         && dsd_state_lcn_heard_row(state) == 0);
    rc |= expect_true("previous-retry-dropped", dsd_state_lcn_back_retry_row(state) == -1);
    free_test_runtime(opts, state);
    return rc;
}

/* Issue #666 (N2): an untyped resume whose row tune the controller deferred behind another owner's said the tune
   failed. It says the tune was deferred, as a typed list's resume does, and the scan stays paused on its cursor. */
int
test_untyped_resume_says_a_deferral(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    if (setup_untyped_named_list(opts, state, 3, -1) != 0) {
        free_test_runtime(opts, state);
        return 1;
    }
    untyped_step_now(opts, state);
    (void)dsd_engine_channel_scan_pause(opts, state, 0);
    rc |= expect_true("deferred-resume-paused", state->lcn_scan_paused == 1 && state->lcn_freq_roll == 1);
    g_rtl_tune_result = RTL_STREAM_TUNE_DEFERRED;
    state->ui_msg[0] = '\0';
    const int resumed = dsd_engine_channel_scan_resume(opts, state);
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    rc |=
        expect_true("deferred-resume-tried-row-1", resumed == DSD_SCAN_RESUME_REFUSED && g_rtl_tune_freq == 962012500U);
    rc |= expect_true("deferred-resume-stays-paused", opts->scanner_mode == 0 && state->lcn_scan_paused == 1
                                                          && state->lcn_scan_resume_pending == 0
                                                          && state->lcn_freq_roll == 1);
    rc |= expect_label("deferred-resume-says-so", state->ui_msg,
                       "Scan stays paused: tune to 962.012500 MHz deferred; retry");
    free_test_runtime(opts, state);
    return rc;
}

/* Final review, Important 2 (B4 through the live loop): a frequency entry whose RTL wait timed out names the frequency
   asked for while the receiver is still on the old carrier. When that carrier keeps sync (a control channel), the
   synced-frames pass never handed back to the outer loop, so a late failure stayed unreconciled: every frame went on
   decoding under the frequency the receiver never reached, and the failure toast waited for the sync to drop. The pass
   now ends the reception at the failure, and the outer pass puts the centre back and says so. */
int
test_entry_late_failure_ends_a_synced_reception(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    reset_rtl_profile_fakes();
    dsd_trunk_tuning_requests_reset();
    dsd_engine_manual_tune_supersede(state);
    while (dsd_engine_manual_tune_poll(NULL, NULL) != DSD_MANUAL_TUNE_NONE) {}
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->rtlsdr_center_freq = 980012500U;
    state->rtl_ctx = (RtlSdrContext*)state;
    g_rtl_last_applied_hz = 980012500U;
    /* The entry, as svc_rtl_tune_only() makes it: the RTL wait times out, and the tune is noted. */
    g_rtl_timeout_outstanding = 1;
    g_rtl_tune_result = RTL_STREAM_TUNE_TIMEOUT;
    uint64_t pending_id = 0U;
    rc |= expect_true("late-failure-entry-times-out",
                      io_control_set_freq_tagged(opts, state, 981012500U, &pending_id, NULL) == RTL_STREAM_TUNE_TIMEOUT
                          && pending_id != 0U && opts->rtlsdr_center_freq == 981012500U);
    g_rtl_timeout_outstanding = 0;
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    dsd_engine_manual_tune_note_pending(state, DSD_MANUAL_TUNE_ENTRY, pending_id, 981012500U, 980012500U, -1, 0U, 0U);
    state->ui_msg[0] = '\0';

    /* The old carrier keeps sync for 8 more frames; the tune fails while frame 2 decodes. */
    g_frame_land_result = DSD_TRUNK_TUNE_RESULT_FAILED;
    run_synced_frames(opts, state, 8, 2);
    if (g_frame_count != 3) {
        DSD_FPRINTF(stderr, "late failure: %d frames decoded in the reception (want 3)\n", g_frame_count);
    }
    rc |= expect_true("late-failure-ends-the-reception", g_frame_count == 3 && state->synctype == DSD_SYNC_NONE);
    /* The outer pass, before the hunt finds that sync again. */
    rc |= expect_true("late-failure-polled", dsd_engine_scan_untyped_poll(opts, state) == DSD_MANUAL_TUNE_FAILED);
    rc |= expect_true("late-failure-centre-back", opts->rtlsdr_center_freq == 980012500U);
    rc |= expect_true("late-failure-toast", strcmp(state->ui_msg, "Failed: frequency -> 981.012500 MHz") == 0);
    free_test_runtime(opts, state);
    return rc;
}

/* Issue #803 (T5, through the live loop): a RadioReference import's tune that timed out, noted as the import notes it.
   A control channel keeps sync, so the synced-frames pass must hand back to the outer pass at each outcome the import
   reports, or the report waits for the sync to drop and then comes out of nowhere. While frame 2 decodes, the tune
   lands, fails, is superseded by a newer tune, or its stream stops: the reception ends there, and the outer pass posts
   the landing, the failure (the centre back), or the drop. The owner's own tune (a trunk hunt's or a grant's, after an
   import that turned trunking on) is its continuation: while the import's tune is still in flight the reception goes on
   and nothing is said; when the controller lands the import's tune first (it runs its queue in order), the landing is
   what is said. */
enum {
    RR_SYNC_LANDS,
    RR_SYNC_FAILS,
    RR_SYNC_SUPERSEDED,
    RR_SYNC_STREAM_STOPS,
    RR_SYNC_OWNER_TUNES,
    RR_SYNC_OWNER_AFTER_LANDING,
    RR_SYNC_CASES,
};

static void
rr_sync_newer_tune(dsd_opts* opts, dsd_state* state) {
    (void)opts;
    dsd_engine_manual_tune_supersede(state); /* a command pumped between frames: another manual tune */
}

static void
rr_sync_stream_stops(dsd_opts* opts, dsd_state* state) {
    (void)opts;
    (void)state;
    g_session_generation_bump++; /* the stop moves the session, then fails the request it queued */
    land_outstanding_tune(&g_retune_in_flight, DSD_TRUNK_TUNE_RESULT_FAILED);
}

static void
rr_sync_owner_tunes(dsd_opts* opts, dsd_state* state) {
    /* Queued behind the import's tune, which is still in flight: it times out as well. */
    g_rtl_timeout_outstanding = 1;
    g_rtl_tune_result = RTL_STREAM_TUNE_TIMEOUT;
    (void)dsd_engine_trunk_tune_to_cc_request(opts, state, 982012500, 10, 0U);
    g_rtl_timeout_outstanding = 0;
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
}

static void
rr_sync_owner_tunes_after_landing(dsd_opts* opts, dsd_state* state) {
    (void)dsd_engine_trunk_tune_to_cc_request(opts, state, 982012500, 10, 0U); /* lands the import's tune first */
}

static const char*
rr_sync_want(int how) {
    switch (how) {
        case RR_SYNC_LANDS:
        case RR_SYNC_OWNER_AFTER_LANDING: return "Applied: RR import (P25 Phase 1) +trunking; tuned to 981.012500 MHz";
        case RR_SYNC_FAILS: return "Failed: RR import -> tune to 981.012500 MHz failed; mode applied";
        case RR_SYNC_SUPERSEDED: return "Interrupted: RR import -> tune to 981.012500 MHz; a newer tune took over";
        case RR_SYNC_STREAM_STOPS: return "Interrupted: RR import -> tune to 981.012500 MHz; the radio input stopped";
        default: return "Applied: RR import (P25 Phase 1) +trunking; tuning to 981.012500 MHz";
    }
}

static int
rr_sync_case(int how) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    reset_rtl_profile_fakes();
    dsd_trunk_tuning_requests_reset();
    dsd_engine_manual_tune_supersede(state);
    while (dsd_engine_manual_tune_poll(NULL, NULL) != DSD_MANUAL_TUNE_NONE) {}
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->rtlsdr_center_freq = 980012500U;
    state->rtl_ctx = (RtlSdrContext*)state;
    g_rtl_last_applied_hz = 980012500U;
    g_rtl_timeout_outstanding = 1;
    g_rtl_tune_result = RTL_STREAM_TUNE_TIMEOUT;
    uint64_t pending_id = 0U;
    rc |= expect_true("rr-import-tune-times-out",
                      io_control_set_freq_tagged(opts, state, 981012500U, &pending_id, NULL) == RTL_STREAM_TUNE_TIMEOUT
                          && pending_id != 0U);
    g_rtl_timeout_outstanding = 0;
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    DSD_SNPRINTF(state->ui_msg, sizeof state->ui_msg, "%s", rr_sync_want(RR_SYNC_OWNER_TUNES));
    state->ui_msg_expire = dsd_realtime_time() + 8;
    dsd_engine_manual_tune_note_rr_import(state, pending_id, 981012500U, 980012500U, rr_sync_want(RR_SYNC_FAILS),
                                          rr_sync_want(RR_SYNC_LANDS));

    /* The carrier keeps sync for 8 more frames; the outcome comes while frame 2 decodes. */
    g_frame_land_result = how == RR_SYNC_FAILS ? DSD_TRUNK_TUNE_RESULT_FAILED : DSD_TRUNK_TUNE_RESULT_OK;
    if (how == RR_SYNC_SUPERSEDED) {
        g_frame_land_action = rr_sync_newer_tune;
    } else if (how == RR_SYNC_STREAM_STOPS) {
        g_frame_land_action = rr_sync_stream_stops;
    } else if (how == RR_SYNC_OWNER_TUNES) {
        g_frame_land_action = rr_sync_owner_tunes;
    } else if (how == RR_SYNC_OWNER_AFTER_LANDING) {
        g_frame_land_action = rr_sync_owner_tunes_after_landing;
    }
    run_synced_frames(opts, state, 8, 2);
    g_frame_land_action = NULL;
    const int want_frames = how == RR_SYNC_OWNER_TUNES ? 9 : 3;
    if (g_frame_count != want_frames) {
        DSD_FPRINTF(stderr, "rr import case %d: %d frames decoded in the reception (want %d)\n", how, g_frame_count,
                    want_frames);
    }
    rc |= expect_true("rr-import-outcome-ends-the-reception", g_frame_count == want_frames);
    const int polled = dsd_engine_scan_untyped_poll(opts, state);
    int want_polled = DSD_MANUAL_TUNE_DROPPED;
    if (how == RR_SYNC_LANDS) {
        want_polled = DSD_MANUAL_TUNE_LANDED;
    } else if (how == RR_SYNC_FAILS) {
        want_polled = DSD_MANUAL_TUNE_FAILED;
    }
    const char* want = rr_sync_want(how);
    if (polled != want_polled || strcmp(state->ui_msg, want) != 0) {
        DSD_FPRINTF(stderr, "rr import case %d: polled %d, toast \"%s\" (want %d, \"%s\")\n", how, polled,
                    state->ui_msg, want_polled, want);
    }
    rc |= expect_true("rr-import-outcome-polled", polled == want_polled);
    rc |= expect_true("rr-import-outcome-posted", strcmp(state->ui_msg, want) == 0);
    if (how == RR_SYNC_FAILS) {
        rc |= expect_true("rr-import-failure-centre-back", opts->rtlsdr_center_freq == 980012500U);
    }
    g_session_generation_bump = 0U;
    land_outstanding_tunes(DSD_TRUNK_TUNE_RESULT_OK);
    free_test_runtime(opts, state);
    return rc;
}

int
test_rr_import_tune_outcome_ends_a_synced_reception(void) {
    int rc = 0;
    for (int how = 0; how < RR_SYNC_CASES; how++) {
        rc |= rr_sync_case(how);
    }
    return rc;
}

/* Final re-review, Minor 1: a running scan's step dropped before it landed (a newer tune of the receiver, a stream
   reopen) failed nothing. What replaced it decides the receiver, and the scan's windows stay as they are, as before a
   drop was reported; only a step that failed reopens them. */
int
test_running_step_dropped_keeps_the_windows(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    if (setup_untyped_keyed_list(opts, state, 989012500, 990012500) != 0) {
        free_test_runtime(opts, state);
        return 1;
    }
    opts->scan_voice_only = 1; /* the windows a failure would reopen */
    (void)step_into_a_timed_out_tune(opts, state);
    rc |= expect_true("dropped-step-pending", g_retune_in_flight.active && state->lcn_freq_roll == 0);
    state->last_cc_sync_time -= 5;
    const time_t deadline = state->last_cc_sync_time;
    dsd_engine_manual_tune_supersede(state);
    rc |= expect_true("dropped-step-polled", dsd_engine_scan_untyped_poll(opts, state) == DSD_MANUAL_TUNE_DROPPED);
    rc |= expect_true("dropped-step-keeps-the-windows", state->last_cc_sync_time == deadline);
    rc |= expect_true("dropped-step-scan-runs", opts->scanner_mode == 1 && state->lcn_freq_roll == 0);
    free_test_runtime(opts, state);
    return rc;
}

/* Final review, Important 1: a -Y resume of an untyped list waits on its row's tune, noted by the manual-tune record.
   Another tune of the receiver supersedes that record (a ledger tune, an RR import, a request_manual_tune()); before,
   the record went silently and the resume waited for good, "Resuming scan" with no way to resume. The record now reports
   the drop, and the engine loop's poll leaves the scan paused, saying why. */
int
test_untyped_resume_settles_when_its_row_tune_is_dropped(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    if (setup_untyped_keyed_list(opts, state, 978012500, 979012500) != 0) {
        free_test_runtime(opts, state);
        return 1;
    }
    (void)dsd_engine_channel_scan_pause(opts, state, 1);
    g_rtl_timeout_outstanding = 1;
    g_rtl_tune_result = RTL_STREAM_TUNE_TIMEOUT;
    rc |= expect_true("dropped-resume-pending", dsd_engine_channel_scan_resume(opts, state) == DSD_SCAN_RESUME_PENDING
                                                    && state->lcn_scan_resume_pending == 1);
    g_rtl_timeout_outstanding = 0;
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    state->ui_msg[0] = '\0';
    dsd_engine_manual_tune_supersede(state);
    rc |= expect_true("dropped-resume-polled", dsd_engine_scan_untyped_poll(opts, state) == DSD_MANUAL_TUNE_DROPPED);
    rc |= expect_true("dropped-resume-stays-paused", opts->scanner_mode == 0 && state->lcn_scan_paused == 1
                                                         && state->lcn_scan_resume_pending == 0
                                                         && state->operator_tuned == 1 && state->lcn_freq_roll == 0);
    rc |= expect_true("dropped-resume-says-why",
                      strcmp(state->ui_msg, "Scan stays paused: the resume to 978.012500 MHz was interrupted") == 0);
    /* The row's late landing then commits nothing. */
    land_outstanding_tune(&g_retune_in_flight, DSD_TRUNK_TUNE_RESULT_OK);
    rc |= expect_true("dropped-resume-late-landing", dsd_engine_scan_untyped_poll(opts, state) == DSD_MANUAL_TUNE_NONE
                                                         && opts->scanner_mode == 0 && state->lcn_freq_roll == 0);
    free_test_runtime(opts, state);
    return rc;
}

/* Gate review: a tune noted over a -Y resume's pending row tune, with no pause first (a live Airspy apply that moves the
   centre and times out), replaces the manual-tune record. Before, the row's drop went with it and the resume waited for
   good, Resume scan unavailable. The displaced row's drop is now reported ahead of the newer tune, and the scan stays
   paused, saying why. */
int
test_untyped_resume_settles_when_a_newer_tune_displaces_its_row(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    if (setup_untyped_keyed_list(opts, state, 976012500, 977012500) != 0) {
        free_test_runtime(opts, state);
        return 1;
    }
    (void)dsd_engine_channel_scan_pause(opts, state, 1);
    g_rtl_timeout_outstanding = 1;
    g_rtl_tune_result = RTL_STREAM_TUNE_TIMEOUT;
    rc |= expect_true("displaced-resume-pending", dsd_engine_channel_scan_resume(opts, state) == DSD_SCAN_RESUME_PENDING
                                                      && state->lcn_scan_resume_pending == 1);
    /* The newer tune, as svc_rtl_tune_only() makes it: its wait times out too, and it is noted. */
    const uint32_t prior_hz = opts->rtlsdr_center_freq;
    uint64_t pending_id = 0U;
    rc |= expect_true("displaced-newer-times-out",
                      io_control_set_freq_tagged(opts, state, 977512500U, &pending_id, NULL) == RTL_STREAM_TUNE_TIMEOUT
                          && pending_id != 0U);
    g_rtl_timeout_outstanding = 0;
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    dsd_engine_manual_tune_note_pending(state, DSD_MANUAL_TUNE_ENTRY, pending_id, 977512500U, prior_hz, -1, 0U, 0U);
    state->ui_msg[0] = '\0';
    rc |= expect_true("displaced-ends-a-reception", dsd_engine_manual_tune_settled_ready() == 1);
    rc |= expect_true("displaced-row-polled", dsd_engine_scan_untyped_poll(opts, state) == DSD_MANUAL_TUNE_DROPPED);
    rc |= expect_true("displaced-stays-paused", opts->scanner_mode == 0 && state->lcn_scan_paused == 1
                                                    && state->lcn_scan_resume_pending == 0 && state->operator_tuned == 1
                                                    && state->lcn_freq_roll == 0);
    rc |= expect_true("displaced-says-why",
                      strcmp(state->ui_msg, "Scan stays paused: the resume to 976.012500 MHz was interrupted") == 0);
    /* The newer tune is still awaited, and reported once, on its own. */
    rc |= expect_true("displaced-newer-awaited", dsd_engine_scan_untyped_poll(opts, state) == DSD_MANUAL_TUNE_NONE
                                                     && dsd_engine_manual_tune_settled_ready() == 0);
    dsd_engine_manual_tune_supersede(state);
    rc |= expect_true("displaced-newer-dropped", dsd_engine_scan_untyped_poll(opts, state) == DSD_MANUAL_TUNE_DROPPED);
    rc |=
        expect_true("displaced-newer-dropped-once", dsd_engine_scan_untyped_poll(opts, state) == DSD_MANUAL_TUNE_NONE);
    free_test_runtime(opts, state);
    return rc;
}

/* Final review, Minor 1: a tuner release pauses a -Y scan in place, forgetting the carrier it is on, while an untyped
   step's RTL tune is still in flight. The tune lands later and moves the receiver; the row commits nothing (its scan
   left), and the carrier boundary runs for the move, so nothing decoded on the old carrier carries into the new one. */
int
test_in_place_pause_over_a_step_in_flight_runs_the_boundary_at_its_landing(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    if (setup_untyped_keyed_list(opts, state, 974012500, 975012500) != 0) {
        free_test_runtime(opts, state);
        return 1;
    }
    (void)step_into_a_timed_out_tune(opts, state);
    rc |= expect_true("in-place-step-pending", g_retune_in_flight.active && state->lcn_freq_roll == 0);
    (void)dsd_engine_channel_scan_pause(opts, state, 1);
    const uint32_t carrier_seq = state->carrier_seq;
    land_outstanding_tune(&g_retune_in_flight, DSD_TRUNK_TUNE_RESULT_OK);
    const int guard_enters = g_guard_enters;
    rc |= expect_true("in-place-landing-polled", dsd_engine_scan_untyped_poll(opts, state) == DSD_MANUAL_TUNE_LANDED);
    /* Gate review: the scan no longer owns the tuner, so trunking may (t), with the watchdog ticking: the landing's
       boundary holds the P25 SM tick guard, as a tune's does, and lets it go: one hold for the record's settlement,
       one for the boundary. */
    rc |= expect_true("in-place-landing-guarded", g_guard_enters == guard_enters + 2 && !p25_tick_guard_is_held());
    rc |=
        expect_true("in-place-landing-commits-nothing", state->lcn_freq_roll == 0 && state->rkey_array[9] == 0ULL
                                                            && opts->scanner_mode == 0 && state->lcn_scan_paused == 1);
    rc |= expect_true("in-place-landing-runs-the-boundary", state->carrier_seq == carrier_seq + 1U);
    free_test_runtime(opts, state);
    return rc;
}

/* Issue #671: the rigctl leg moves and the RTL tune then times out. The receiver has left the row, so the outgoing
   boundary runs and the tone heard there goes at once, while the row itself waits for the RTL landing, whose own
   boundary and install then commit it. And an operator hold taken meanwhile does not undo the landing: it stops the
   rotation, but the receiver is on the row, so its name and keys follow. */
int
test_legacy_step_landing_after_a_rigctl_move_and_under_a_hold(void) {
    int rc = 0;
    for (int hold = 0; hold <= 1; hold++) {
        dsd_opts* opts = NULL;
        dsd_state* state = NULL;
        if (init_test_runtime(&opts, &state) != 0) {
            return 1;
        }
        /* Frequencies of their own per pass: the legacy legs' caches outlive the runtime. */
        const long int row0_hz = hold ? 997512500 : 997012500;
        if (setup_untyped_keyed_list(opts, state, row0_hz, hold ? 998512500 : 998012500) != 0) {
            free_test_runtime(opts, state);
            return 1;
        }
        const char* what = hold ? "rigctl-move-hold" : "rigctl-move";
        opts->use_rigctl = 1;
        opts->rigctl_sockfd = DSD_INVALID_SOCKET;
        opts->setmod_bw = 0;
        g_rigctl_setfreq_ok = 1;
        g_rigctl_setfreq_calls = 0;
        seed_rx_tone_publication(state, 1318);
        const uint32_t tone_generation = state->analog_rx.generation;
        const uint32_t carrier_seq = state->carrier_seq;
        const time_t deadline = step_into_a_timed_out_tune(opts, state);
        rc |= expect_case(what, "rigctl moved",
                          g_rigctl_setfreq_calls == 1 && g_rigctl_setfreq_freq == row0_hz && g_retune_in_flight.active);
        rc |= expect_case(what, "the outgoing boundary ran once", state->carrier_seq == carrier_seq + 1U);
        rc |= expect_case(what, "the tone went", rx_tone_publication_cleared(state, tone_generation));
        rc |= expect_case(what, "the row waits",
                          state->lcn_freq_roll == 0 && state->rkey_array[9] == 0ULL
                              && state->last_cc_sync_time == deadline);
        state->lcn_scan_hold = (uint8_t)hold;
        land_outstanding_tune(&g_retune_in_flight, DSD_TRUNK_TUNE_RESULT_OK);
        rc |= expect_case(what, "the landing is taken",
                          dsd_engine_scan_untyped_poll(opts, state) == DSD_MANUAL_TUNE_LANDED);
        rc |= expect_case(what, "the landing runs its own boundary", state->carrier_seq == carrier_seq + 2U);
        rc |= expect_case(what, "the row commits",
                          state->lcn_freq_roll == 1 && state->rkey_array[9] == 999ULL
                              && state->last_cc_sync_time > deadline);
        g_rigctl_setfreq_ok = 0;
        free_test_runtime(opts, state);
    }
    return rc;
}

/* A -Y list with no row to step to (every row avoided, or none at all) keeps the receiver where it is. The windows an
   expired voice gate or visit cap keeps closing must reopen as after an abandoned step: otherwise the voice gate, lapsed
   on the frequency on air, cuts every reception there after one frame, for good (issue #671). */
int
test_legacy_step_with_no_row_reopens_its_windows(void) {
    int rc = 0;
    for (int empty = 0; empty <= 1; empty++) {
        dsd_opts* opts = NULL;
        dsd_state* state = NULL;
        if (init_test_runtime(&opts, &state) != 0) {
            return 1;
        }
        const char* what = empty ? "empty-list" : "all-avoided";
        reset_rtl_profile_fakes();
        opts->scanner_mode = 1;
        mark_scan_list_imported(opts);
        opts->audio_in_type = AUDIO_IN_RTL;
        opts->trunk_hangtime = 1;
        opts->scan_voice_only = 1;
        state->rtl_ctx = (RtlSdrContext*)state;
        if (!empty) {
            state->trunk_lcn_freq[0] = 999012500;
            state->trunk_lcn_freq[1] = 999512500;
            state->lcn_freq_count = 2;
            (void)dsd_state_trunk_lcn_avoid_set(state, 0U, 1);
            (void)dsd_state_trunk_lcn_avoid_set(state, 1U, 1);
        }
        const double now_m = dsd_decode_now_mono_s();
        dsd_scan_voice_gate_note_retune(state, now_m - 30.0);
        state->scan_voice_gate_sync_m = now_m - 20.0; /* synced this visit; the qualify window long lapsed */
        rc |= expect_case(what, "the lapsed gate cuts receptions",
                          dsd_scan_voice_gate_should_step(opts, state, dsd_decode_now_mono_s()) == 1);
        state->last_cc_sync_time = time(NULL) - 11;
        noCarrier(opts, state);
        rc |= expect_case(what, "nothing is tuned", g_rtl_tune_calls == 0);
        rc |= expect_case(what, "the windows reopen",
                          dsd_scan_voice_gate_should_step(opts, state, dsd_decode_now_mono_s()) == 0
                              && state->last_cc_sync_time >= time(NULL) - 1);
        free_test_runtime(opts, state);
    }
    return rc;
}

void
seed_visit_anchor(dsd_state* state, double anchor_m) {
    dsd_scan_voice_gate_note_retune(state, anchor_m);
    state->scan_visit_roll_seen = state->lcn_freq_roll;
}

/*
 * The -Y per-visit cap (issue #507) through the real noCarrier() step. Every case here needs the
 * cap to be the only thing that could hop: the legacy -t 10 deadline is fresh, or the voice gate
 * is holding on media that keeps arriving. Frequencies are unique to this case because engine.c
 * caches its last tune in file statics that outlive free_test_runtime().
 */
int
test_visit_cap_scanner_hops(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    reset_rtl_profile_fakes();
    dsd_trunk_tuning_requests_reset();
    opts->scanner_mode = 1;
    mark_scan_list_imported(opts);
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->trunk_hangtime = 10;
    opts->scan_max_visit_ms = 2000;
    state->rtl_ctx = (RtlSdrContext*)state;
    state->trunk_lcn_freq[0] = 952012500;
    state->trunk_lcn_freq[1] = 953012500;
    state->trunk_lcn_freq[2] = 954012500;
    state->lcn_freq_count = 3;
    state->lcn_freq_roll = 0;
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;

    // Legacy hangtime mode: the -t 10 deadline is 10 s away, so nothing but the cap can move the
    // rotation. The visit is 5 s old against a 2 s cap, and the call open on the outgoing row has
    // to close as an explicit release rather than a sync loss -- the frequency moved under it.
    double now_m = dsd_decode_now_mono_s();
    state->last_cc_sync_time = time(NULL);
    seed_visit_anchor(state, now_m - 5.0);
    dsd_call_observation capped_call = {0};
    capped_call.protocol = DSD_SYNC_NXDN_POS;
    capped_call.slot = 0U;
    capped_call.kind = DSD_CALL_KIND_GROUP_VOICE;
    capped_call.ota_target_id = 7301U;
    capped_call.policy_target_id = 7301U;
    capped_call.ota_source_id = 8301U;
    capped_call.observed_m = now_m - 4.0;
    rc |= expect_true("visit-cap-legacy-seeds-call",
                      dsd_call_state_observe(state, &capped_call, DSD_CALL_BOUNDARY_BEGIN) == 1);
    g_rtl_tune_calls = 0;
    g_manual_tune_supersedes = 0;
    noCarrier(opts, state);
    rc |= expect_true("visit-cap-legacy-retuned", g_rtl_tune_calls > 0 && g_rtl_tune_freq == 952012500U);
    rc |= expect_true("visit-cap-legacy-step-supersedes-a-manual-tune", g_manual_tune_supersedes == 1);
    rc |= expect_true("visit-cap-legacy-advanced", state->lcn_freq_roll == 1);
    dsd_call_snapshot capped_snapshot;
    rc |= expect_true("visit-cap-legacy-retains-snapshot", dsd_call_state_get(state, 0U, &capped_snapshot) == 1);
    rc |= expect_true("visit-cap-legacy-ends-call", capped_snapshot.phase == DSD_CALL_PHASE_ENDED);
    rc |= expect_true("visit-cap-legacy-ends-call-explicitly",
                      capped_snapshot.end_reason == (uint8_t)DSD_CALL_END_EXPLICIT);
    // The hop anchors a fresh visit, so an immediate second pass has nothing to expire. The row it
    // moved to is reconciled first, so this tests the anchor and not the row change.
    state->scan_visit_roll_seen = state->lcn_freq_roll;
    g_rtl_tune_calls = 0;
    noCarrier(opts, state);
    rc |= expect_true("visit-cap-fresh-anchor-no-second-hop", g_rtl_tune_calls == 0 && state->lcn_freq_roll == 1);

    // Voice-gate mode with media still arriving: the gate holds the row for as long as voice keeps
    // coming, which is exactly the open-microphone case the cap exists for.
    opts->scan_voice_only = 1;
    opts->scan_voice_qualify_ms = 1000;
    opts->scan_voice_hold_ms = 2000;
    state->lcn_freq_roll = 1;
    state->last_cc_sync_time = time(NULL);
    now_m = dsd_decode_now_mono_s();
    seed_visit_anchor(state, now_m - 5.0);
    dsd_call_observation live_call = {0};
    live_call.protocol = DSD_SYNC_NXDN_POS;
    live_call.slot = 0U;
    live_call.kind = DSD_CALL_KIND_GROUP_VOICE;
    live_call.ota_target_id = 7302U;
    live_call.policy_target_id = 7302U;
    live_call.ota_source_id = 8302U;
    live_call.observed_m = now_m - 0.4;
    rc |= expect_true("visit-cap-gate-seeds-call",
                      dsd_call_state_observe(state, &live_call, DSD_CALL_BOUNDARY_BEGIN) == 1);
    rc |= expect_true("visit-cap-gate-seeds-media",
                      decoded_media(state, 0U, 1, now_m - 0.4) == 1 && decoded_media(state, 0U, 1, now_m) == 1);
    dsd_scan_voice_gate_tick(opts, state, 1, now_m);
    rc |=
        expect_true("visit-cap-gate-holds", dsd_scan_voice_gate_should_step(opts, state, dsd_decode_now_mono_s()) == 0);
    g_rtl_tune_calls = 0;
    noCarrier(opts, state);
    rc |= expect_true("visit-cap-gate-retuned", g_rtl_tune_calls > 0 && g_rtl_tune_freq == 953012500U);
    rc |= expect_true("visit-cap-gate-advanced", state->lcn_freq_roll == 2);
    opts->scan_voice_only = 0;

    // The operator hold suspends the cap: the receiver stays, the roll stands still, and the
    // legacy dwell anchor is left alone so the release grants a full window.
    state->lcn_scan_hold = 1;
    state->lcn_freq_roll = 2;
    state->last_cc_sync_time = time(NULL);
    const time_t held_dwell_anchor = state->last_cc_sync_time;
    now_m = dsd_decode_now_mono_s();
    seed_visit_anchor(state, now_m - 5.0);
    g_rtl_tune_calls = 0;
    noCarrier(opts, state);
    rc |= expect_true("visit-cap-hold-no-retune", g_rtl_tune_calls == 0);
    rc |= expect_true("visit-cap-hold-keeps-roll", state->lcn_freq_roll == 2);
    rc |= expect_true("visit-cap-hold-leaves-dwell-alone", state->last_cc_sync_time == held_dwell_anchor);
    state->lcn_scan_hold = 0;

    // Disabled (the default): an ancient anchor changes nothing, and the hangtime rule still
    // decides the rotation entirely on its own.
    opts->scan_max_visit_ms = 0;
    state->lcn_freq_roll = 2;
    state->last_cc_sync_time = time(NULL);
    now_m = dsd_decode_now_mono_s();
    seed_visit_anchor(state, now_m - 600.0);
    g_rtl_tune_calls = 0;
    noCarrier(opts, state);
    rc |= expect_true("visit-cap-disabled-no-retune", g_rtl_tune_calls == 0 && state->lcn_freq_roll == 2);
    state->last_cc_sync_time = time(NULL) - 11;
    g_rtl_tune_calls = 0;
    noCarrier(opts, state);
    rc |= expect_true("visit-cap-disabled-keeps-hangtime",
                      g_rtl_tune_calls > 0 && g_rtl_tune_freq == 954012500U && state->lcn_freq_roll == 3);

    // One usable row: a hop would land back on the same frequency, so the cap re-arms instead of
    // tearing down audio it would immediately have to rebuild.
    opts->scan_max_visit_ms = 2000;
    state->trunk_lcn_freq[0] = 955012500;
    state->lcn_freq_count = 1;
    state->lcn_freq_roll = 0;
    state->last_cc_sync_time = time(NULL);
    now_m = dsd_decode_now_mono_s();
    seed_visit_anchor(state, now_m - 5.0);
    g_rtl_tune_calls = 0;
    noCarrier(opts, state);
    rc |= expect_true("visit-cap-single-row-no-retune", g_rtl_tune_calls == 0 && state->lcn_freq_roll == 0);

    // Requirement 5 is a re-arm, not a freeze: the loop's tick slides the anchor while the rotation
    // has nowhere to go, so handing it a second row does not hop the instant that row appears.
    dsd_engine_scan_visit_tick(opts, state, dsd_decode_now_mono_s());
    state->trunk_lcn_freq[1] = 956012500;
    state->lcn_freq_count = 2;
    g_rtl_tune_calls = 0;
    noCarrier(opts, state);
    rc |= expect_true("visit-cap-rearmed-row-no-instant-hop", g_rtl_tune_calls == 0 && state->lcn_freq_roll == 0);

    // The cap's hop walks the avoid list exactly as the dwell's does: the avoided row is stepped
    // over in the same pass rather than costing a visit of its own.
    state->trunk_lcn_freq[2] = 957012500;
    state->lcn_freq_count = 3;
    rc |= expect_true("visit-cap-avoid-set", dsd_state_trunk_lcn_avoid_set(state, 1U, 1) == 0);
    state->lcn_freq_roll = 1;
    state->last_cc_sync_time = time(NULL);
    now_m = dsd_decode_now_mono_s();
    seed_visit_anchor(state, now_m - 5.0);
    g_rtl_tune_calls = 0;
    noCarrier(opts, state);
    rc |= expect_true("visit-cap-avoid-skips-row", g_rtl_tune_calls > 0 && g_rtl_tune_freq == 957012500U);
    rc |= expect_true("visit-cap-avoid-advanced-past", state->lcn_freq_roll == 3);

    // A failed hop must reopen the current row's windows so sync can be decoded again.
    // Also cover the preexisting voice-gate escape with the visit cap disabled.
    (void)dsd_state_trunk_lcn_avoid_clear(state);
    static const int failed_tunes[] = {RTL_STREAM_TUNE_TIMEOUT, RTL_STREAM_TUNE_DEFERRED, RTL_STREAM_TUNE_FAILED};
    for (int gate = 0; gate < 2; gate++) {
        opts->scan_max_visit_ms = gate ? 0 : 1000;
        opts->scan_voice_only = gate;
        for (size_t i = 0; i < sizeof failed_tunes / sizeof failed_tunes[0]; i++) {
            state->lcn_freq_roll = 0;
            state->trunk_lcn_freq[0] = 958012500;
            now_m = dsd_decode_now_mono_s();
            seed_visit_anchor(state, now_m - 5.0);
            state->scan_voice_gate_sync_m = gate ? now_m - 4.0 : -1.0;
            state->last_cc_sync_time = time(NULL) - (gate ? 11 : 0);
            g_rtl_tune_result = failed_tunes[i];
            g_rtl_tune_calls = 0;
            noCarrier(opts, state);
            /* A refused row is passed (issue #666); a deferred or timed-out tune keeps the cursor on it. */
            const int want_roll = failed_tunes[i] == RTL_STREAM_TUNE_FAILED ? 1 : 0;
            rc |= expect_true("abandoned-scan-attempted", g_rtl_tune_calls == 1 && state->lcn_freq_roll == want_roll);
            rc |= expect_true("abandoned-scan-cap-rearmed",
                              !dsd_engine_scan_visit_expired(opts, state, dsd_decode_now_mono_s()));
            rc |= expect_true("abandoned-scan-gate-rearmed",
                              !dsd_scan_voice_gate_should_step(opts, state, dsd_decode_now_mono_s()));
            noCarrier(opts, state);
            rc |= expect_true("abandoned-scan-no-immediate-retry", g_rtl_tune_calls == 1);
        }
    }
    // Recovery remains possible once the fresh interval expires.
    opts->scan_max_visit_ms = 1000;
    opts->scan_voice_only = 0;
    seed_visit_anchor(state, dsd_decode_now_mono_s() - 2.0);
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    noCarrier(opts, state);
    rc |= expect_true("abandoned-scan-recovers",
                      g_rtl_tune_calls == 2 && g_rtl_tune_freq == 956012500U && state->lcn_freq_roll == 2);

    state->rtl_ctx = NULL;
    free_test_runtime(opts, state);
    dsd_trunk_tuning_requests_reset();
    return rc;
}

static void
write_csbk_bits(uint8_t* bits, size_t start, uint32_t value, size_t nbits) {
    for (size_t i = 0; i < nbits; i++) {
        bits[start + i] = (uint8_t)((value >> ((nbits - 1U) - i)) & 1U);
    }
}

/* A DMR Tier III C_BCAST (opcode 40) announcing @p channel at an absolute frequency: @p rx_int MHz plus @p rx_step
 * steps of 125 Hz, the same receive and transmit. The frequencies are in the appended block: hand it over as a
 * two-block MBC (dsd_test_dmr_cspdu_mbc()). */
static void
build_c_bcast_chan_freq(uint8_t* bits, uint8_t* bytes, uint16_t channel, uint16_t rx_int, uint16_t rx_step) {
    DSD_MEMSET(bits, 0, 256);
    DSD_MEMSET(bytes, 0, 48);
    bytes[0] = 40U;
    write_csbk_bits(bits, 16U, 5U, 5U);
    write_csbk_bits(bits, 68U, channel & 0x0FFFU, 12U);
    write_csbk_bits(bits, 98U, 40U, 6U); // the appended block's CSBKO: its header's (TS 102 361-4 Table 7.21)
    write_csbk_bits(bits, 112U, 0U, 4U);
    write_csbk_bits(bits, 118U, channel & 0x0FFFU, 12U);
    write_csbk_bits(bits, 130U, rx_int & 0x03FFU, 10U);
    write_csbk_bits(bits, 140U, rx_step & 0x1FFFU, 13U);
    write_csbk_bits(bits, 153U, rx_int & 0x03FFU, 10U);
    write_csbk_bits(bits, 163U, rx_step & 0x1FFFU, 13U);
}

/* Rows in the list that are not the user's (a protocol's control channel seed) while no list of the user's is loaded:
 * distinct frequencies and no map path. */
static void
seed_learned_channels(dsd_state* state, long base_hz) {
    for (int i = 0; i < 3; i++) {
        *dsd_state_trunk_lcn_slot(state, i) = base_hz + (1000000L * i);
    }
    state->lcn_freq_count = 3;
}

/* On a continuous carrier, synced and silent for longer than the voice gate's qualify window, with a visit older than
 * the cap, nothing may end the reception for learned channels at any pass, and noCarrier() never retunes: not while
 * the carrier holds, nor once it is gone. */
static int
expect_learned_channels_hold(dsd_opts* opts, dsd_state* state, const char* what) {
    int rc = 0;
    state->lcn_freq_roll = 0;
    g_rtl_tune_calls = 0;
    for (int pass = 0; pass < 3; pass++) {
        const double now_m = dsd_decode_now_mono_s();
        seed_visit_anchor(state, now_m - 5.0);
        state->scan_voice_gate_sync_m = now_m - 4.0;
        state->last_cc_sync_time = time(NULL);
        dsd_engine_scan_visit_tick(opts, state, now_m);
        rc |= expect_case(what, "the visit cap never expires", !dsd_engine_scan_visit_expired(opts, state, now_m));
        rc |= expect_case(what, "the voice gate never steps", !dsd_scan_voice_gate_should_step(opts, state, now_m));
        rc |= expect_case(what, "a learned channel is nowhere to go",
                          !dsd_engine_channel_scan_has_other_row(opts, state));
        noCarrier(opts, state);
    }
    rc |= expect_case(what, "the carrier is never retuned", g_rtl_tune_calls == 0 && state->lcn_freq_roll == 0);
    state->last_cc_sync_time = time(NULL) - 11;
    noCarrier(opts, state);
    rc |= expect_case(what, "nor once it is gone", g_rtl_tune_calls == 0 && state->lcn_freq_roll == 0);
    return rc;
}

/*
 * A HackRF retune mutes the input for over half a second at its lowest rates while the driver's queue from before it
 * drains. The -Y hangtime counts listening on the row, so it does not run out while the input is still muted, and once
 * the input is back it runs from then, not from the landing: a row is not left before the decoder heard any of it.
 */
int
test_y_hangtime_waits_for_the_input(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    reset_rtl_profile_fakes();
    dsd_trunk_tuning_requests_reset();
    opts->scanner_mode = 1;
    mark_scan_list_imported(opts);
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->trunk_hangtime = 1;
    state->rtl_ctx = (RtlSdrContext*)state;
    state->trunk_lcn_freq[0] = 957012500;
    state->trunk_lcn_freq[1] = 958012500;
    state->lcn_freq_count = 2;
    state->lcn_freq_roll = 0;
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;

    /* The row landed 5 s ago, well past -t 1, but its input is still muted. */
    const double now_m = dsd_decode_now_mono_s();
    state->last_cc_sync_time = time(NULL) - 5;
    state->last_cc_sync_time_m = now_m - 5.0;
    seed_visit_anchor(state, now_m - 5.0);
    g_rtl_listening_rc = -1;
    g_rtl_tune_calls = 0;
    noCarrier(opts, state);
    rc |= expect_true("y-hangtime-muted-row-kept", state->lcn_freq_roll == 0 && g_rtl_tune_calls == 0);

    /* The input came back 200 ms ago: the hangtime runs from then. */
    g_rtl_listening_rc = 1;
    g_rtl_listening_since_ns = (uint64_t)((now_m - 0.2) * 1e9);
    noCarrier(opts, state);
    rc |= expect_true("y-hangtime-runs-from-the-input", state->lcn_freq_roll == 0 && g_rtl_tune_calls == 0);

    /* Back 2.5 s ago, after the landing: -t 1 has run out since then. */
    g_rtl_listening_since_ns = (uint64_t)((now_m - 2.5) * 1e9);
    noCarrier(opts, state);
    rc |= expect_true("y-hangtime-steps-once-heard", state->lcn_freq_roll == 1 && g_rtl_tune_calls > 0);

    g_rtl_listening_rc = 0;
    state->rtl_ctx = NULL;
    free_test_runtime(opts, state);
    dsd_trunk_tuning_requests_reset();
    return rc;
}

/*
 * Issue #697: -Y with no list of the user's -- none at start, or after Clear channel map, which leaves -Y on -- stays
 * where it is until one is imported. Rows that are not the user's never make the scanner hop, nor arm the per-visit cap
 * or the voice gate that would end the reception for them. A DMR C_BCAST Chan_Freq names a logical channel's frequency,
 * not a TSCC (TS 102 361-4 §6.7.1.6), so it reaches the sparse channel map and never the list (discussion #900).
 */
int
test_learned_channels_never_rotate_the_scanner(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    reset_rtl_profile_fakes();
    dsd_trunk_tuning_requests_reset();
    opts->scanner_mode = 1;
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->trunk_hangtime = 1;
    opts->scan_max_visit_ms = 2000;
    opts->scan_voice_only = 1;
    opts->scan_voice_qualify_ms = 1000;
    opts->scan_voice_hold_ms = 2000;
    state->rtl_ctx = (RtlSdrContext*)state;
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    seed_learned_channels(state, 962012500L);
    rc |= expect_learned_channels_hold(opts, state, "no map at start");

    /* An imported list, then Clear channel map (svc_clear_channel_map()): the path and the rows go, -Y stays on. */
    mark_scan_list_imported(opts);
    *dsd_state_trunk_lcn_slot(state, 0) = 452012500L;
    *dsd_state_trunk_lcn_slot(state, 1) = 453012500L;
    state->lcn_freq_count = 2;
    opts->chan_in_file[0] = '\0';
    dsd_state_trunk_lcn_free(state);
    state->lcn_freq_count = 0;
    state->lcn_freq_roll = 0;
    seed_learned_channels(state, 972012500L);
    rc |= expect_learned_channels_hold(opts, state, "after Clear channel map");

    /* Two C_BCAST channel announcements (absolute frequency, 451.0125 and 451.0375 MHz) decoded with no map loaded:
       the map learns them, the list stays empty. */
    dsd_state_trunk_lcn_free(state);
    state->lcn_freq_count = 0;
    uint8_t bits[256];
    uint8_t bytes[48];
    build_c_bcast_chan_freq(bits, bytes, 77U, 451U, 100U);
    dsd_test_dmr_cspdu_mbc(opts, state, bits, bytes);
    build_c_bcast_chan_freq(bits, bytes, 78U, 451U, 300U);
    dsd_test_dmr_cspdu_mbc(opts, state, bits, bytes);
    rc |= expect_true("c_bcast: the site's channels reach the map",
                      state->trunk_chan_map[77] == 451012500L && state->trunk_chan_map[78] == 451037500L);
    rc |= expect_true("c_bcast: and never the list", state->lcn_freq_count == 0);
    rc |= expect_learned_channels_hold(opts, state, "learned from C_BCAST");

    state->rtl_ctx = NULL;
    free_test_runtime(opts, state);
    dsd_trunk_tuning_requests_reset();
    return rc;
}

/*
 * Issue #697: a row skipped at every visit for a width the DSP rate refuses is nowhere for the per-visit cap to go,
 * as it is for the step. With one busy DMR row the front end receives and one NFM row whose 20 kHz the 16 kHz rate
 * cannot filter, the cap neither expires nor unwinds the reception, so no step tries the refused row. Once the rate fits
 * that row the cap counts a fresh limit from then, not one the passes before had already aged.
 */
int
test_visit_cap_passes_over_a_width_skipped_row(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    reset_rtl_profile_fakes();
    dsd_trunk_tuning_requests_reset();
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->scanner_mode = 1;
    mark_scan_list_imported(opts);
    opts->trunk_hangtime = 10;
    opts->scan_max_visit_ms = 2000;
    state->rtl_ctx = (RtlSdrContext*)state;
    g_rtl_request_rate_hz = 16000;
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    state->lcn_freq_count = 2;
    state->trunk_lcn_freq[0] = 463012500L;
    state->trunk_lcn_freq[1] = 156512500L;
    rc |= expect_true("width-cap: dmr row", dsd_channel_mode_set(state, 0, DSD_SCAN_MODE_DMR) == 0);
    rc |= expect_true("width-cap: nfm row", dsd_channel_mode_set(state, 1, DSD_SCAN_MODE_NFM) == 0);
    dsd_scan_row_profile* profile = NULL;
    rc |= expect_true("width-cap: row profile", dsd_scan_profile_ensure(&profile) == 0 && profile);
    if (profile) {
        profile->values.present = DSD_SCAN_OPT_BANDWIDTH;
        profile->values.channel_bw_hz = 20000;
        rc |= expect_true("width-cap: row width", dsd_channel_profile_set(state, 1, profile) == 0);
    }
    state->last_cc_sync_time = time(NULL) - 11;
    noCarrier(opts, state);
    rc |= expect_true("width-cap: the dmr row on air", state->lcn_freq_roll == 1 && g_rtl_tune_freq == 463012500U);

    /* Busy: the -t 10 window is fresh and the visit 5 s old against the 2 s cap. */
    state->last_cc_sync_time = time(NULL);
    seed_visit_anchor(state, dsd_decode_now_mono_s() - 5.0);
    g_rtl_tune_calls = 0;
    for (int pass = 0; pass < 3; pass++) {
        const double now_m = dsd_decode_now_mono_s();
        dsd_engine_scan_visit_tick(opts, state, now_m);
        rc |= expect_true("width-cap: the cap never expires", !dsd_engine_scan_visit_expired(opts, state, now_m));
        noCarrier(opts, state);
    }
    rc |= expect_true("width-cap: no step tries the refused row", g_rtl_tune_calls == 0 && state->lcn_freq_roll == 1);

    /* The rate now fits the row: it is somewhere to go, from a fresh limit. */
    g_rtl_request_rate_hz = 48000;
    const double fits_m = dsd_decode_now_mono_s();
    dsd_engine_scan_visit_tick(opts, state, fits_m);
    rc |=
        expect_true("width-cap: a fresh limit once the row fits", !dsd_engine_scan_visit_expired(opts, state, fits_m));
    rc |= expect_true("width-cap: which then runs out", dsd_engine_scan_visit_expired(opts, state, fits_m + 2.001));

    dsd_engine_channel_scan_leave(opts, state);
    state->rtl_ctx = NULL;
    free_test_runtime(opts, state);
    dsd_trunk_tuning_requests_reset();
    return rc;
}

/* --- Issue #526: a front end whose output rate follows its receive family, as the RTL stream's does at bw=24: the
 * analog monitor resampled to 48 kHz, the digital family at the 24 kHz DSP rate. --- */
static unsigned int
fake_family_output_rate_hz(void) {
    return __wrap_rtl_stream_output_rate(NULL);
}

static int
fake_family_analog_active(void) {
    return g_rtl_analog_family;
}

/* The decoder's output-rate query, which the tuning side's is told apart from by what each records. */
static unsigned int
fake_hook_output_rate_for_family(int family, int cqpsk_enable, int symbol_rate_hz, int cqpsk_explicit) {
    (void)symbol_rate_hz;
    if (family == DSD_RX_FAMILY_DIGITAL) {
        g_hook_rate_explicit = cqpsk_explicit;
        g_hook_rate_cqpsk = cqpsk_enable;
    }
    return fake_output_rate_for_family(family);
}

/* The decoder's read of the same answer, when it times a row (dsd_scan_mode_symbol_timing_rate_hz()). */
static int
fake_hook_family_landing_after_pending(void) {
    g_timing_after_pending = fake_family_landing_after_pending();
    return g_timing_after_pending;
}

/* Whether no retune found work outstanding that lands a family where the decoder's last timing had not (issue #583):
 * the answer can fall between a row's timing and its retune, as outstanding analog work fails, but no scan path queues
 * such work in between that could make it rise. */
static int
expect_no_rise_after_timing(const char* label) {
    if (g_tuning_rises_after_timing != 0) {
        DSD_FPRINTF(stderr, "%s: a retune found a family landing outstanding %d time(s) after a timing that had not\n",
                    label, g_tuning_rises_after_timing);
        return 1;
    }
    return 0;
}

/* The decoder side reads the stream through the metrics hooks, the tuning side through the wrapped stream calls: both
 * see the same front end. */
void
install_family_rate_hooks(void) {
    g_rtl_family_rates = 1;
    dsd_rtl_stream_metrics_hooks hooks = {0};
    hooks.output_rate_hz = fake_family_output_rate_hz;
    hooks.analog_family_active = fake_family_analog_active;
    hooks.family_landing_after_pending = fake_hook_family_landing_after_pending;
    hooks.output_rate_for_family = fake_hook_output_rate_for_family;
    dsd_rtl_stream_metrics_hooks_set(&hooks);
}

/* A digital -Y row after an nfm row is timed for the family its tune lands: the decoder and the TED the retune profile
 * carries alike, since nothing re-pushes the TED once the switch has landed. DMR gets 5 samples per symbol at 24 kHz
 * and NXDN48 10, not the 10 and 20 the monitor's 48 kHz would give. */
int
test_typed_scan_digital_row_after_nfm_timed_for_digital(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    reset_rtl_profile_fakes();
    dsd_trunk_tuning_requests_reset();
    install_family_rate_hooks();
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->scanner_mode = 1;
    mark_scan_list_imported(opts);
    opts->trunk_hangtime = 1;
    state->rtl_ctx = (RtlSdrContext*)state;
    state->lcn_freq_count = 4;
    const long freqs[] = {154230000L, 461200000L, 155230000L, 461300000L};
    const dsd_scan_mode modes[] = {DSD_SCAN_MODE_NFM, DSD_SCAN_MODE_DMR, DSD_SCAN_MODE_NFM, DSD_SCAN_MODE_NXDN48};
    for (int i = 0; i < 4; i++) {
        state->trunk_lcn_freq[i] = freqs[i];
        rc |= expect_true("family timing row mode", dsd_channel_mode_set(state, (size_t)i, modes[i]) == 0);
    }
    state->last_cc_sync_time = time(NULL) - 11;
    noCarrier(opts, state);
    rc |= expect_true("family timing nfm row", state->lcn_freq_roll == 1 && g_rtl_analog_family == 1);

    state->last_cc_sync_time -= 11;
    state->symbol_timing_symbol_rate_hz = 1234;
    noCarrier(opts, state);
    rc |= expect_true("dmr row records its symbol rate", state->symbol_timing_symbol_rate_hz == 4800);
    rc |= expect_true("dmr row after nfm lands digital",
                      state->lcn_freq_roll == 2 && g_rtl_analog_family == 0 && g_rtl_symbol_rate_hz == 4800);
    rc |= expect_true("dmr row after nfm timed for 24 kHz", state->samplesPerSymbol == 5 && g_rtl_ted_sps == 5);
    if (state->samplesPerSymbol != 5 || g_rtl_ted_sps != 5) {
        DSD_FPRINTF(stderr, "  dmr row: decoder sps=%d, TED %d\n", state->samplesPerSymbol, g_rtl_ted_sps);
    }

    state->last_cc_sync_time -= 11;
    noCarrier(opts, state);
    rc |= expect_true("family timing second nfm row", state->lcn_freq_roll == 3 && g_rtl_analog_family == 1);

    state->last_cc_sync_time -= 11;
    state->symbol_timing_symbol_rate_hz = 1234;
    noCarrier(opts, state);
    rc |= expect_true("nxdn48 row records its symbol rate", state->symbol_timing_symbol_rate_hz == 2400);
    rc |= expect_true("nxdn48 row after nfm lands digital",
                      state->lcn_freq_roll == 4 && g_rtl_analog_family == 0 && g_rtl_symbol_rate_hz == 2400);
    rc |= expect_true("nxdn48 row after nfm timed for 24 kHz", state->samplesPerSymbol == 10 && g_rtl_ted_sps == 10);
    if (state->samplesPerSymbol != 10 || g_rtl_ted_sps != 10) {
        DSD_FPRINTF(stderr, "  nxdn48 row: decoder sps=%d, TED %d\n", state->samplesPerSymbol, g_rtl_ted_sps);
    }
    rc |= expect_no_rise_after_timing("typed -Y rows after nfm rows");

    dsd_engine_channel_scan_leave(opts, state);
    dsd_rtl_stream_metrics_hooks_set(NULL);
    state->rtl_ctx = NULL;
    free_test_runtime(opts, state);
    dsd_trunk_tuning_requests_reset();
    return rc;
}

static int g_leave_demod_ted_sps = 0;

static int
record_leave_demod_profile(int cqpsk_enable, int cqpsk_explicit, int symbol_rate_hz, int levels, int channel_profile,
                           int ted_sps) {
    (void)cqpsk_explicit;
    (void)cqpsk_enable;
    (void)symbol_rate_hz;
    (void)levels;
    (void)channel_profile;
    g_leave_demod_ted_sps = ted_sps;
    return 0;
}

/* A decode-mode change made while an nfm row is on air, as apply_cmd_scoped() runs DECODE_MODE_SET: the command runs on
 * the configured baseline with the front end still on the row's analog family, so it times the new mode at the live
 * rate, the monitor's 48 kHz. The baseline the scope keeps is timed for the digital family (24 kHz), which an untyped
 * row's tune and the leave land on and which nothing retimes afterwards: the untyped row after it, and the session
 * after leaving the scan on a DMR row, run DMR at 5 samples per symbol in the decoder and the TED alike, not 10. */
int
test_scoped_mode_change_on_nfm_row_times_the_baseline_for_digital(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    reset_rtl_profile_fakes();
    dsd_trunk_tuning_requests_reset();
    install_family_rate_hooks();
    dsd_rtl_stream_metrics_hooks hooks = {0};
    hooks.output_rate_hz = fake_family_output_rate_hz;
    hooks.analog_family_active = fake_family_analog_active;
    hooks.output_rate_for_family = __wrap_rtl_stream_output_rate_for_family;
    hooks.apply_demod_profile = record_leave_demod_profile;
    dsd_rtl_stream_metrics_hooks_set(&hooks);
    g_leave_demod_ted_sps = 0;
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->scanner_mode = 1;
    mark_scan_list_imported(opts);
    opts->trunk_hangtime = 1;
    state->rtl_ctx = (RtlSdrContext*)state;
    /* A configured P25 Phase 1 session on the digital family at 24 kHz. */
    rc |= expect_true("baseline p25",
                      dsd_apply_decode_mode_preset(DSDCFG_MODE_P25P1, DSD_DECODE_PRESET_PROFILE_CLI, opts, state) == 0);
    const dsd_decode_mode_profile p25 = dsd_decode_mode_profile_for(DSDCFG_MODE_P25P1);
    state->samplesPerSymbol = dsd_opts_compute_sps_rate(opts, p25.symbol_rate_hz, 24000);
    state->symbolCenter = dsd_opts_symbol_center(state->samplesPerSymbol);
    state->sps_hunt_idx = (int)p25.sps_profile_index;
    state->lcn_freq_count = 3;
    const long freqs[] = {154730000L, 461600000L, 461700000L};
    const dsd_scan_mode modes[] = {DSD_SCAN_MODE_NFM, DSD_SCAN_MODE_INHERIT, DSD_SCAN_MODE_DMR};
    for (int i = 0; i < 3; i++) {
        state->trunk_lcn_freq[i] = freqs[i];
        rc |= expect_true("scoped mode row", dsd_channel_mode_set(state, (size_t)i, modes[i]) == 0);
    }
    state->last_cc_sync_time = time(NULL) - 11;
    noCarrier(opts, state);
    rc |= expect_true("scoped mode nfm row on air", state->lcn_freq_roll == 1 && g_rtl_analog_family == 1);

    /* DECODE_MODE_SET -> DMR under the row: suspend, the preset, decode_mode_republish()'s timing at the live rate,
       svc_publish_symbol_profile()'s hunt index (it stops there while the scope is suspended), resume. */
    rc |= expect_true("scoped mode suspends", dsd_scan_mode_suspend(opts, state) == 1);
    rc |= expect_true("scoped mode dmr preset",
                      dsd_apply_decode_mode_preset(DSDCFG_MODE_DMR, DSD_DECODE_PRESET_PROFILE_CLI, opts, state) == 0);
    const dsd_decode_mode_profile dmr = dsd_decode_mode_profile_for(DSDCFG_MODE_DMR);
    state->samplesPerSymbol = dsd_opts_compute_sps_rate(opts, dmr.symbol_rate_hz, (int)fake_family_output_rate_hz());
    state->symbolCenter = dsd_opts_symbol_center(state->samplesPerSymbol);
    state->sps_hunt_idx = (int)dmr.sps_profile_index;
    rc |= expect_true("the command timed dmr at the monitor's rate", state->samplesPerSymbol == 10);
    state->symbol_timing_symbol_rate_hz = 1234; /* the resume's retime records DMR's rate over it */
    (void)dsd_scan_mode_resume(opts, state);
    const dsd_scan_settings* configured = dsd_scan_mode_configured_view(state);
    rc |= expect_true("configured dmr timed for the digital family",
                      configured != NULL && configured->state_samplesPerSymbol == 5);
    rc |= expect_true("configured dmr records its symbol rate",
                      configured != NULL && configured->state_symbol_timing_symbol_rate_hz == 4800);
    rc |= expect_true("the nfm row stays on its monitor", g_rtl_analog_family == 1 && opts->analog_only == 1);

    state->last_cc_sync_time -= 11;
    noCarrier(opts, state);
    rc |= expect_true("untyped row after the change lands digital",
                      state->lcn_freq_roll == 2 && g_rtl_analog_family == 0);
    rc |= expect_true("untyped row runs dmr at 24 kHz", state->samplesPerSymbol == 5 && g_rtl_ted_sps == 5);
    if (state->samplesPerSymbol != 5 || g_rtl_ted_sps != 5) {
        DSD_FPRINTF(stderr, "  untyped row: decoder sps=%d, TED %d\n", state->samplesPerSymbol, g_rtl_ted_sps);
    }

    state->last_cc_sync_time -= 11;
    noCarrier(opts, state);
    rc |= expect_true("dmr row on air", state->lcn_freq_roll == 3 && g_rtl_analog_family == 0);
    dsd_engine_channel_scan_leave(opts, state);
    rc |= expect_true("leaving on the dmr row keeps dmr at 24 kHz",
                      state->samplesPerSymbol == 5 && g_leave_demod_ted_sps == 5);
    if (state->samplesPerSymbol != 5 || g_leave_demod_ted_sps != 5) {
        DSD_FPRINTF(stderr, "  after leave: decoder sps=%d, TED %d\n", state->samplesPerSymbol, g_leave_demod_ted_sps);
    }

    dsd_rtl_stream_metrics_hooks_set(NULL);
    state->rtl_ctx = NULL;
    free_test_runtime(opts, state);
    dsd_trunk_tuning_requests_reset();
    return rc;
}

/* The same through --trunk-scan and the real tuning: a DMR conventional target after an nfm-conventional one,
 * and a dPMR one after that, on a digital session and on an analog one (@p configured_analog, issue #1195). */
int
test_trunk_scan_digital_target_after_nfm_timed_for_digital(int configured_analog) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    char path[DSD_TEST_PATH_MAX];
    const int fd = dsd_test_mkstemp(path, sizeof path, "nfm-family-timing-");
    if (fd < 0) {
        free_test_runtime(opts, state);
        return 1;
    }
    dsd_close(fd);
    FILE* fp = dsd_fopen_private(path, "w");
    int rc = expect_true("family timing targets file", fp != NULL);
    if (fp) {
        DSD_FPRINTF(fp, "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes,options\n"
                        "fire,nfm-conventional,154330000,,250,250,,\n"
                        "dmr,dmr-conventional,461400000,,250,250,,\n"
                        "dpmr,dpmr-conventional,461500000,,250,250,,\n");
        (void)fclose(fp);
    }
    reset_rtl_profile_fakes();
    dsd_trunk_tuning_requests_reset();
    install_family_rate_hooks();
    dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){.tune_to_freq_request = dsd_engine_trunk_tune_to_freq_request,
                                                        .tune_to_cc_request = dsd_engine_trunk_tune_to_cc_request,
                                                        .return_to_cc_request = dsd_engine_return_to_cc_request});
    if (configured_analog) {
        rc |= expect_true("family timing analog session",
                          dsd_apply_decode_mode_preset(DSDCFG_MODE_ANALOG, DSD_DECODE_PRESET_PROFILE_CLI, opts, state)
                              == 0);
        g_rtl_analog_family = 1;
    }
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->trunk_scan_enabled = 1;
    state->rtl_ctx = (RtlSdrContext*)state;
    DSD_SNPRINTF(opts->trunk_scan_lists[0].path, sizeof opts->trunk_scan_lists[0].path, "%s", path);
    opts->trunk_scan_list_count = 1;
    char err[256] = {0};
    rc |= expect_true("family timing trunk scan init", dsd_engine_trunk_scan_init(opts, state, err, sizeof err) == 0);
    rc |= expect_true("family timing nfm target", g_rtl_analog_family == 1 && g_rtl_tune_freq == 154330000U);
    rc |= expect_true("family timing advance",
                      dsd_engine_trunk_scan_control(opts, state, DSD_TRUNK_SCAN_CONTROL_ADVANCE) == 0);
    rc |= expect_true("dmr target after nfm lands digital",
                      g_rtl_analog_family == 0 && g_rtl_tune_freq == 461400000U && g_rtl_symbol_rate_hz == 4800);
    rc |= expect_true("dmr target after nfm timed for 24 kHz", state->samplesPerSymbol == 5 && g_rtl_ted_sps == 5);
    if (state->samplesPerSymbol != 5 || g_rtl_ted_sps != 5) {
        DSD_FPRINTF(stderr, "  dmr target: decoder sps=%d, TED %d\n", state->samplesPerSymbol, g_rtl_ted_sps);
    }
    rc |= expect_true("family timing second advance",
                      dsd_engine_trunk_scan_control(opts, state, DSD_TRUNK_SCAN_CONTROL_ADVANCE) == 0);
    rc |= expect_true("dpmr target runs digital at 2400 sym/s",
                      g_rtl_analog_family == 0 && g_rtl_tune_freq == 461500000U && g_rtl_symbol_rate_hz == 2400
                          && state->samplesPerSymbol == 10);
    dsd_engine_trunk_scan_shutdown(opts, state);
    rc |= expect_true("family timing session restored", opts->analog_only == configured_analog);
    dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){0});
    dsd_rtl_stream_metrics_hooks_set(NULL);
    dsd_trunk_tuning_requests_reset();
    state->rtl_ctx = NULL;
    (void)remove(path);
    free_test_runtime(opts, state);
    return rc;
}

/* --- Issue #583: a digital target's retune queued while an nfm-conventional target's retune, or a width edit made for
 * it, is still outstanding. Tunes that time out stay outstanding (g_rtl_timeout_outstanding), and the decoder reads
 * the front end through the family-rate hooks. --- */

static const char kOutstandingTargets[] = "fire,nfm-conventional,154330000,,250,250,,\n"
                                          "dmr,dmr-conventional,461400000,,250,250,,\n";

int
expect_case(const char* label, const char* what, int cond) {
    if (!cond) {
        DSD_FPRINTF(stderr, "%s: %s failed\n", label, what);
        return 1;
    }
    return 0;
}

/* Start a --trunk-scan over @p targets (under the CSV @p header, written to @p path) on a digital RTL session, through
 * the real coordinator and tuning, with the family-rate hooks installed. With @p outstanding the nfm target's first
 * retune times out: it lands only when the case lands it. */
static int
start_family_trunk_scan(dsd_opts* opts, dsd_state* state, char* path, size_t path_size, const char* header,
                        const char* targets, int outstanding) {
    const int fd = dsd_test_mkstemp(path, path_size, "nfm-family-scan-");
    if (fd < 0) {
        path[0] = '\0';
        return 1;
    }
    dsd_close(fd);
    FILE* fp = dsd_fopen_private(path, "w");
    int rc = expect_true("family scan targets file", fp != NULL);
    if (fp) {
        DSD_FPRINTF(fp, "%s%s", header, targets);
        (void)fclose(fp);
    }
    reset_rtl_profile_fakes();
    dsd_trunk_tuning_requests_reset();
    install_family_rate_hooks();
    if (outstanding) {
        g_rtl_timeout_outstanding = 1;
        g_rtl_tune_result = RTL_STREAM_TUNE_TIMEOUT;
    }
    dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){.tune_to_freq_request = dsd_engine_trunk_tune_to_freq_request,
                                                        .tune_to_cc_request = dsd_engine_trunk_tune_to_cc_request,
                                                        .return_to_cc_request = dsd_engine_return_to_cc_request});
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->trunk_scan_enabled = 1;
    state->rtl_ctx = (RtlSdrContext*)state;
    DSD_SNPRINTF(opts->trunk_scan_lists[0].path, sizeof opts->trunk_scan_lists[0].path, "%s", path);
    opts->trunk_scan_list_count = 1;
    char err[256] = {0};
    rc |= expect_true("family scan init", dsd_engine_trunk_scan_init(opts, state, err, sizeof err) == 0);
    return rc;
}

/* start_family_trunk_scan() with the nfm target's first retune timing out, still in flight. */
static int
start_outstanding_trunk_scan(dsd_opts* opts, dsd_state* state, char* path, size_t path_size, const char* targets) {
    int rc =
        start_family_trunk_scan(opts, state, path, path_size,
                                "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes,options\n", targets, 1);
    rc |= expect_true("the nfm retune is in flight", g_retune_in_flight.active && g_retune_in_flight.freq == 154330000U
                                                         && fake_retune_lands_analog(&g_retune_in_flight)
                                                         && g_rtl_analog_family == 0);
    return rc;
}

/* Stop the scan start_family_trunk_scan() started, first checking that no retune of it found the analog family
 * outstanding where the timing before it had not (expect_no_rise_after_timing()). Returns that check's result. */
static int
stop_outstanding_trunk_scan(dsd_opts* opts, dsd_state* state, const char* path) {
    const int rc = expect_no_rise_after_timing("trunk scan");
    dsd_engine_trunk_scan_shutdown(opts, state);
    dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){0});
    dsd_rtl_stream_metrics_hooks_set(NULL);
    dsd_trunk_tuning_requests_reset();
    reset_rtl_profile_fakes();
    state->rtl_ctx = NULL;
    if (path[0] != '\0') {
        (void)remove(path);
    }
    free_test_runtime(opts, state);
    return rc;
}

/* Issue #806: trunk-scan targets on a front end whose complex rate is not its output rate: an Airspy at a 12 kHz DSP
 * bandwidth, whose FSK output digital_resample auto resamples to 48 kHz. Each target's decoder is timed for the 48 kHz
 * output it reads (DMR 10, NXDN48 20 samples per symbol), including the DMR target's snapshot restored when the scan
 * comes back to it, while the TED its retune queues is the front end's own, at 12 kHz (3 and 5). */
int
test_trunk_scan_targets_on_a_resampled_chain(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    char path[DSD_TEST_PATH_MAX];
    int rc = start_family_trunk_scan(opts, state, path, sizeof path,
                                     "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes,options\n",
                                     "dmr,dmr-conventional,461400000,,250,250,,\n"
                                     "nx,nxdn48-conventional,461500000,,250,250,,\n",
                                     0);
    g_rtl_family_rates = 0;
    g_rtl_output_rate = 48000;
    g_rtl_complex_rate_hz = 12000;

    static const struct {
        const char* name;
        uint32_t freq_hz;
        int symbol_rate_hz;
    } kVisits[] = {{"nxdn48 target", 461500000U, 2400},
                   {"dmr target again", 461400000U, 4800},
                   {"nxdn48 target again", 461500000U, 2400}};

    char label[160];
    for (size_t i = 0; i < sizeof kVisits / sizeof kVisits[0]; i++) {
        DSD_SNPRINTF(label, sizeof label, "resampled chain: advance to the %s", kVisits[i].name);
        rc |= expect_true(label, dsd_engine_trunk_scan_control(opts, state, DSD_TRUNK_SCAN_CONTROL_ADVANCE) == 0
                                     && g_rtl_tune_freq == kVisits[i].freq_hz
                                     && g_rtl_symbol_rate_hz == kVisits[i].symbol_rate_hz);
        DSD_SNPRINTF(label, sizeof label, "resampled chain: %s decoder timed for the 48 kHz output", kVisits[i].name);
        rc |= expect_true(label,
                          state->samplesPerSymbol == dsd_opts_compute_sps_rate(opts, kVisits[i].symbol_rate_hz, 48000));
        DSD_SNPRINTF(label, sizeof label, "resampled chain: %s TED for the 12 kHz complex rate", kVisits[i].name);
        rc |= expect_true(label, g_rtl_ted_sps == dsd_opts_compute_sps_rate(opts, kVisits[i].symbol_rate_hz, 12000));
        if (rc) {
            DSD_FPRINTF(stderr, "  %s: tune %u, symbol rate %d, decoder sps=%d, TED %d\n", kVisits[i].name,
                        g_rtl_tune_freq, g_rtl_symbol_rate_hz, state->samplesPerSymbol, g_rtl_ted_sps);
        }
    }
    rc |= stop_outstanding_trunk_scan(opts, state, path);
    return rc;
}

/* Item 4: an Advance or Avoid while the nfm target's retune is still in flight (it outlasted the tune wait) queues the
 * DMR target's retune behind it. The nfm retune lands the analog family first, so the DMR retune has to carry the
 * digital family, or its FSK profile would run on the monitor output and decode nothing; after Avoid in a two-target
 * scan nothing would ask for the digital family again. The decoder and the TED the retune carries are timed for the
 * family it lands. */
int
test_trunk_scan_moves_on_while_an_nfm_retune_is_in_flight(int op, const char* label) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    char path[DSD_TEST_PATH_MAX];
    int rc = start_outstanding_trunk_scan(opts, state, path, sizeof path, kOutstandingTargets);
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    rc |= expect_case(label, "the scanner moves on", dsd_engine_trunk_scan_control(opts, state, op) == 0);
    rc |= expect_case(label, "the dmr retune carries the digital family",
                      tune_family_for(461400000U) == DSD_RX_FAMILY_DIGITAL);
    rc |= expect_case(label, "the dmr target lands on the FSK discriminator after the nfm retune",
                      !g_retune_in_flight.active && g_rtl_tune_freq == 461400000U && g_rtl_analog_family == 0
                          && g_rtl_symbol_rate_hz == 4800 && g_rtl_cqpsk_enable == 0);
    rc |= expect_case(label, "the dmr target is timed for the digital family",
                      state->samplesPerSymbol == 5 && g_rtl_ted_sps == 5);
    if (rc) {
        DSD_FPRINTF(stderr, "  %s: family %d, analog %d, decoder sps=%d, TED %d\n", label, tune_family_for(461400000U),
                    g_rtl_analog_family, state->samplesPerSymbol, g_rtl_ted_sps);
    }
    rc |= stop_outstanding_trunk_scan(opts, state, path);
    return rc;
}

/* Item 4 with the DMR retune still queued behind the nfm one when the operator moves on again: the controller
 * coalesces the next retune into the queued one and takes its profile, so the third target's retune lands straight
 * after the nfm one and carries the digital family too. */
int
test_trunk_scan_coalesced_retune_behind_an_nfm_retune(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    const char* label = "coalesced behind an nfm retune";
    char path[DSD_TEST_PATH_MAX];
    int rc = start_outstanding_trunk_scan(opts, state, path, sizeof path,
                                          "fire,nfm-conventional,154330000,,250,250,,\n"
                                          "dmr,dmr-conventional,461400000,,250,250,,\n"
                                          "dmr2,dmr-conventional,461500000,,250,250,,\n");
    rc |= expect_case(label, "advance to dmr",
                      dsd_engine_trunk_scan_control(opts, state, DSD_TRUNK_SCAN_CONTROL_ADVANCE) == 0);
    rc |= expect_case(label, "the dmr retune waits behind the nfm one",
                      g_retune_in_flight.freq == 154330000U && g_retune_queued.freq == 461400000U);
    rc |= expect_case(label, "advance to dmr2",
                      dsd_engine_trunk_scan_control(opts, state, DSD_TRUNK_SCAN_CONTROL_ADVANCE) == 0);
    rc |= expect_case(label, "the dmr2 retune replaced the queued one",
                      g_retune_in_flight.freq == 154330000U && g_retune_queued.freq == 461500000U);
    rc |= expect_case(label, "the dmr2 retune carries the digital family",
                      tune_family_for(461500000U) == DSD_RX_FAMILY_DIGITAL);
    land_outstanding_tunes(DSD_TRUNK_TUNE_RESULT_OK);
    rc |= expect_case(label, "dmr2 lands on the FSK discriminator after the nfm retune",
                      g_rtl_analog_family == 0 && g_rtl_symbol_rate_hz == 4800 && g_rtl_cqpsk_enable == 0);
    rc |= stop_outstanding_trunk_scan(opts, state, path);
    return rc;
}

/* Item 2: a width edit made while the nfm target's retune is outstanding queues a live analog request the demod thread
 * has not taken, which also supersedes the family that retune carries. When the retune then completes FAILED, the
 * tick's automatic advance tunes the DMR target: its retune must carry the digital family, which retires the older
 * width request, or the demod thread's next block boundary would put the front end on the 16 kHz monitor while the
 * scanner sits on DMR for its whole visit. */
int
test_trunk_scan_failed_nfm_retune_with_a_width_edit_queued(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    const char* label = "failed nfm retune, width edit queued";
    char path[DSD_TEST_PATH_MAX];
    int rc = start_outstanding_trunk_scan(opts, state, path, sizeof path, kOutstandingTargets);
    fake_live_width_request(16000);
    rc |= expect_case(label, "the width edit supersedes the nfm retune's family",
                      !fake_retune_lands_analog(&g_retune_in_flight) && g_rtl_analog_request_queued);
    land_outstanding_tunes(DSD_TRUNK_TUNE_RESULT_FAILED);
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    dsd_engine_trunk_scan_tick(opts, state);
    rc |= expect_case(label, "the tick advances to the dmr target", g_rtl_tune_freq == 461400000U);
    rc |= expect_case(label, "the dmr retune carries the digital family",
                      tune_family_for(461400000U) == DSD_RX_FAMILY_DIGITAL);
    fake_demod_boundary();
    rc |= expect_case(label, "the width request was retired: the dmr target stays on FSK",
                      g_rtl_analog_family == 0 && g_rtl_symbol_rate_hz == 4800 && g_rtl_cqpsk_enable == 0);
    rc |= stop_outstanding_trunk_scan(opts, state, path);
    return rc;
}

/* Item 2 without the failure: the nfm retune is still in flight when the width edit is made and the operator advances.
 * That retune lands neither its family nor its profile (the edit superseded it), and only the queued width request
 * says the front end may still go analog; the DMR retune carries the digital family and retires it. */
int
test_trunk_scan_advance_with_a_width_edit_queued(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    const char* label = "advance with a width edit queued";
    char path[DSD_TEST_PATH_MAX];
    int rc = start_outstanding_trunk_scan(opts, state, path, sizeof path, kOutstandingTargets);
    fake_live_width_request(16000);
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    rc |= expect_case(label, "advance to dmr",
                      dsd_engine_trunk_scan_control(opts, state, DSD_TRUNK_SCAN_CONTROL_ADVANCE) == 0);
    rc |= expect_case(label, "the dmr retune carries the digital family",
                      tune_family_for(461400000U) == DSD_RX_FAMILY_DIGITAL);
    fake_demod_boundary();
    rc |= expect_case(label, "the width request was retired: the dmr target stays on FSK",
                      !g_retune_in_flight.active && g_rtl_analog_family == 0 && g_rtl_symbol_rate_hz == 4800
                          && g_rtl_cqpsk_enable == 0);
    rc |= stop_outstanding_trunk_scan(opts, state, path);
    return rc;
}

/* --- Issue #583 item 3 and its GFSK sibling: a trunk-scan target's own CQPSK choice after an nfm-conventional target,
 * under a DSD_NEO_CQPSK that says otherwise. The tunes land at once. Where the retune lands is the stream's
 * (IO_RTL_RETUNE_PREPARE); these check that the digital family the tuning side attaches says the profile's CQPSK state
 * is the target's own, and that the decoder's timing asks for the landing rate the same way, the two by one rule. --- */

static const char kModulationHeader[] = "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes,modulation\n";

/* The same as stop_outstanding_trunk_scan(), with DSD_NEO_CQPSK unset again. */
static int
stop_cqpsk_env_trunk_scan(dsd_opts* opts, dsd_state* state, const char* path) {
    const int rc = stop_outstanding_trunk_scan(opts, state, path);
    (void)dsd_test_unsetenv("DSD_NEO_CQPSK");
    dsd_neo_config_init();
    return rc;
}

/* One digital target after an nfm-conventional one, advanced to under DSD_NEO_CQPSK=@p cqpsk_env. */
typedef struct {
    const char* label;
    const char* cqpsk_env;
    const char* digital_target; /* its CSV row, at 461400000 Hz (DMR) or 851012500 Hz (P25) */
    uint32_t digital_hz;
    int want_cqpsk;    /* the CQPSK request of the profile its tune queues */
    int want_explicit; /* whether the digital family attached says that request is the target's own */
    int want_rf_mod;
    int want_stream_explicit; /* the tuning side's own landing-rate query for the TED (-1: none, as for P25) */
    int mg;                   /* 1: a session under -mg */
} cqpsk_choice_case;

static int
run_cqpsk_choice_case(const cqpsk_choice_case* c) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    if (c->mg) {
        opts->mod_c4fm = opts->mod_qpsk = 0;
        opts->mod_gfsk = opts->mod_cli_lock = 1;
        state->rf_mod = 2;
    }
    (void)dsd_test_setenv("DSD_NEO_CQPSK", c->cqpsk_env, 1);
    dsd_neo_config_init();
    char targets[256];
    DSD_SNPRINTF(targets, sizeof targets, "fire,nfm-conventional,154330000,,250,250,,\n%s", c->digital_target);
    char path[DSD_TEST_PATH_MAX];
    int rc = start_family_trunk_scan(opts, state, path, sizeof path, kModulationHeader, targets, 0);
    rc |= expect_case(c->label, "the nfm target runs the monitor",
                      g_rtl_analog_family == 1 && g_rtl_tune_freq == 154330000U);
    g_hook_rate_explicit = -1;
    g_stream_rate_explicit = -1;
    rc |= expect_case(c->label, "advance to the digital target",
                      dsd_engine_trunk_scan_control(opts, state, DSD_TRUNK_SCAN_CONTROL_ADVANCE) == 0);
    rc |= expect_case(c->label, "its retune carries the digital family",
                      g_rtl_tune_freq == c->digital_hz && tune_family_for(c->digital_hz) == DSD_RX_FAMILY_DIGITAL);
    rc |= expect_case(c->label, "its profile asks for the target's CQPSK state",
                      tune_cqpsk_for(c->digital_hz) == c->want_cqpsk && state->rf_mod == c->want_rf_mod);
    dsd_trunk_scan_landing landing;
    rc |= expect_case(c->label, "the target's landing names the chain its retune asks for (issue #967)",
                      dsd_engine_trunk_scan_active_landing(state, &landing) == 1 && landing.cqpsk == c->want_cqpsk
                          && landing.rf_mod == c->want_rf_mod);
    rc |= expect_case(c->label, "the digital family says whose choice it is",
                      tune_explicit_for(c->digital_hz) == c->want_explicit);
    rc |= expect_case(c->label, "the decoder is timed by the same rule", g_hook_rate_explicit == c->want_explicit);
    rc |= expect_case(c->label, "and so is the TED the tune queues", g_stream_rate_explicit == c->want_stream_explicit);
    if (rc) {
        DSD_FPRINTF(stderr,
                    "  %s: family %d, cqpsk %d, explicit %d, rf_mod %d, decoder asked explicit %d, tuning asked "
                    "explicit %d\n",
                    c->label, tune_family_for(c->digital_hz), tune_cqpsk_for(c->digital_hz),
                    tune_explicit_for(c->digital_hz), state->rf_mod, g_hook_rate_explicit, g_stream_rate_explicit);
    }
    rc |= stop_cqpsk_env_trunk_scan(opts, state, path);
    return rc;
}

/* Issue #967: the lock changed while another target was on air. The P25 target's snapshot still holds the modulation the
 * old lock gave it; its landing and its retune take the lock in force. */
static int
run_lock_changed_between_visits(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    const char* label = "p25 target after the lock changed";
    opts->mod_c4fm = opts->mod_gfsk = 0;
    opts->mod_qpsk = opts->mod_cli_lock = 1;
    state->rf_mod = 1;
    char path[DSD_TEST_PATH_MAX];
    int rc = start_family_trunk_scan(opts, state, path, sizeof path, kModulationHeader,
                                     "fire,nfm-conventional,154330000,,250,250,,\n"
                                     "lsm,p25-conventional,851012500,,250,250,,\n",
                                     0);
    rc |= expect_case(label, "the command suspends the scope", dsd_scan_mode_suspend(opts, state) == 1);
    opts->mod_c4fm = 1;
    opts->mod_qpsk = 0;
    state->rf_mod = 0;
    (void)dsd_scan_mode_resume(opts, state);
    rc |= expect_case(label, "advance to the p25 target",
                      dsd_engine_trunk_scan_control(opts, state, DSD_TRUNK_SCAN_CONTROL_ADVANCE) == 0);
    dsd_trunk_scan_landing landing;
    rc |= expect_case(label, "its landing takes the lock in force",
                      dsd_engine_trunk_scan_active_landing(state, &landing) == 1 && landing.rf_mod == 0
                          && landing.cqpsk == 0);
    rc |= expect_case(label, "as its retune does", tune_cqpsk_for(851012500U) == 0 && state->rf_mod == 0);
    rc |= stop_outstanding_trunk_scan(opts, state, path);
    return rc;
}

/* Item 3: a P25 target that names its modulation keeps it over DSD_NEO_CQPSK after an nfm target, as it does after a
 * digital target: modulation=cqpsk under DSD_NEO_CQPSK=0, and the mirror, modulation=c4fm under =1. auto is the
 * target's own choice too (C4FM for a site not yet heard on CQPSK), and stands under =1. A P25 target with no
 * modulation still lands where an open would, as the override says: its digital family says nothing of its own. */
int
test_trunk_scan_p25_modulation_stands_after_nfm(void) {
    static const cqpsk_choice_case cases[] = {
        {"cqpsk target under DSD_NEO_CQPSK=0", "0", "lsm,p25-conventional,851012500,,250,250,,cqpsk\n", 851012500U, 1,
         1, 1, -1, 0},
        {"auto target under DSD_NEO_CQPSK=1", "1", "lsm,p25-conventional,851012500,,250,250,,auto\n", 851012500U, 0, 1,
         0, -1, 0},
        {"c4fm target under DSD_NEO_CQPSK=1", "1", "lsm,p25-conventional,851012500,,250,250,,c4fm\n", 851012500U, 0, 1,
         0, -1, 0},
        {"p25 target without modulation under DSD_NEO_CQPSK=0", "0", "lsm,p25-conventional,851012500,,250,250,,\n",
         851012500U, 0, 0, 0, -1, 0},
        {"p25 target without modulation under DSD_NEO_CQPSK=1", "1", "lsm,p25-conventional,851012500,,250,250,,\n",
         851012500U, 1, 0, 1, -1, 0},
        {"p25 target without modulation under -mg and DSD_NEO_CQPSK=1", "1",
         "lsm,p25-conventional,851012500,,250,250,,\n", 851012500U, 1, 0, 2, -1, 1},
    };
    int rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        rc |= run_cqpsk_choice_case(&cases[i]);
    }
    rc |= run_lock_changed_between_visits();
    return rc;
}

/* The GFSK sibling: a DMR target always runs the FSK discriminator, and the GFSK chain queues CQPSK off for it. Under
 * DSD_NEO_CQPSK=1 that stands after an nfm target as it does after a digital one. The TED the tuning side queues is
 * the front end's own, for the complex rate it runs at (issue #806), so it asks no landing rate. */
int
test_trunk_scan_dmr_target_stays_fsk_after_nfm(void) {
    static const cqpsk_choice_case c = {"dmr target under DSD_NEO_CQPSK=1",
                                        "1",
                                        "dmr,dmr-conventional,461400000,,250,250,,\n",
                                        461400000U,
                                        0,
                                        1,
                                        2,
                                        -1,
                                        0};
    return run_cqpsk_choice_case(&c);
}

/* A P25 target with no modulation under -mq and DSD_NEO_CQPSK=0, advanced to while the nfm target's retune is still in
 * flight: the nfm retune may land the analog family first, so the P25 retune carries the digital family, and its
 * profile asks for the CQPSK state the override names, as the stream would land it. The P25 chain times the
 * decoder, and the TED the retune carries, for that landing by the same answer: the digital family's rate, asked for
 * the override's discriminator with no choice of the target's own. Should the nfm retune then fail, the P25 retune
 * lands on the digital family it finds, and its queued profile already names the chain a switch would land. */
int
test_trunk_scan_p25_target_without_modulation_behind_an_nfm_retune(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    const char* label = "p25 target without modulation behind an nfm retune";
    (void)dsd_test_setenv("DSD_NEO_CQPSK", "0", 1);
    dsd_neo_config_init();
    /* -mq: the configured lock. The override stands over it, so the target runs the discriminator. */
    opts->mod_c4fm = 0;
    opts->mod_qpsk = 1;
    opts->mod_gfsk = 0;
    opts->mod_cli_lock = 1;
    state->rf_mod = 1;
    char path[DSD_TEST_PATH_MAX];
    int rc = start_family_trunk_scan(opts, state, path, sizeof path, kModulationHeader,
                                     "fire,nfm-conventional,154330000,,250,250,,\n"
                                     "lsm,p25-conventional,851012500,,250,250,,\n",
                                     1);
    rc |= expect_case(label, "the nfm retune is in flight",
                      g_retune_in_flight.freq == 154330000U && fake_retune_lands_analog(&g_retune_in_flight)
                          && g_rtl_analog_family == 0);
    g_hook_rate_cqpsk = -1;
    g_hook_rate_explicit = -1;
    rc |= expect_case(label, "advance to the p25 target",
                      dsd_engine_trunk_scan_control(opts, state, DSD_TRUNK_SCAN_CONTROL_ADVANCE) == 0);
    rc |= expect_case(label, "its retune waits behind the nfm one", g_retune_queued.freq == 851012500U);
    rc |= expect_case(label, "its retune carries the digital family, with no choice of its own",
                      tune_family_for(851012500U) == DSD_RX_FAMILY_DIGITAL && tune_explicit_for(851012500U) == 0);
    rc |= expect_case(label, "its profile and the decoder take the chain the override names (issue #967)",
                      tune_cqpsk_for(851012500U) == 0 && state->rf_mod == 0);
    rc |= expect_case(label, "the decoder is timed for the switch's landing",
                      g_hook_rate_cqpsk == 0 && g_hook_rate_explicit == 0 && state->samplesPerSymbol == 5);
    rc |= expect_case(label, "and so is the TED its retune carries", g_retune_queued.profile.ted_sps == 5);
    if (rc) {
        DSD_FPRINTF(stderr,
                    "  %s: family %d, cqpsk %d, explicit %d, rf_mod %d, decoder asked cqpsk %d explicit %d, sps %d, "
                    "TED %d\n",
                    label, tune_family_for(851012500U), tune_cqpsk_for(851012500U), tune_explicit_for(851012500U),
                    state->rf_mod, g_hook_rate_cqpsk, g_hook_rate_explicit, state->samplesPerSymbol,
                    g_retune_queued.profile.ted_sps);
    }
    land_outstanding_tune(&g_retune_in_flight, DSD_TRUNK_TUNE_RESULT_FAILED);
    land_outstanding_tune(&g_retune_queued, DSD_TRUNK_TUNE_RESULT_OK);
    rc |= expect_case(label, "the p25 retune lands on the digital family the failed nfm retune left",
                      g_rtl_analog_family == 0 && g_rtl_symbol_rate_hz == 4800);
    rc |= stop_cqpsk_env_trunk_scan(opts, state, path);
    return rc;
}

/* A digital target advanced to behind an nfm-conventional target's retune, which completes FAILED once the target has
 * been timed and before its retune is prepared (g_fail_in_flight_at_tune_snapshot). */
typedef struct {
    const char* label;
    const char* digital_target; /* its CSV row */
    uint32_t digital_hz;
    int mq; /* 1: -mq, a lock the override stands over on a P25 target with no modulation */
} failed_after_timing_case;

/* Issue #583, one landing-family decision per row: the target was timed for the output rate the digital family lands
 * on while the nfm retune was outstanding, so its retune carries that family, which lands it there, although by the
 * time the retune is prepared nothing outstanding says the analog family may still run. The front end runs CQPSK at
 * 78125 Hz, left by an earlier target that asked for it, where the switch lands the FSK discriminator at 48 kHz under
 * DSD_NEO_CQPSK=0: 10 samples per symbol, where the live rate would give 16. The retune's profile
 * names that chain, but the family is what lands the output at 48 kHz on every path: without it a retune made by an
 * external rigctl keeps the 78125 Hz the CQPSK front end ran at, under a decoder timed for 48 kHz. */
static int
run_nfm_retune_fails_after_the_target_was_timed(const failed_after_timing_case* c) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    (void)dsd_test_setenv("DSD_NEO_CQPSK", "0", 1);
    dsd_neo_config_init();
    if (c->mq) {
        opts->mod_c4fm = 0;
        opts->mod_qpsk = 1;
        opts->mod_gfsk = 0;
        opts->mod_cli_lock = 1;
        state->rf_mod = 1;
    }
    char targets[256];
    DSD_SNPRINTF(targets, sizeof targets, "fire,nfm-conventional,154330000,,250,250,,\n%s", c->digital_target);
    char path[DSD_TEST_PATH_MAX];
    int rc = start_family_trunk_scan(opts, state, path, sizeof path, kModulationHeader, targets, 1);
    rc |= expect_case(c->label, "the nfm retune is in flight",
                      g_retune_in_flight.freq == 154330000U && fake_retune_lands_analog(&g_retune_in_flight)
                          && g_rtl_analog_family == 0);
    g_rtl_family_rates = 0;
    g_rtl_output_rate = 78125;
    g_rtl_cqpsk_enable = 1;
    g_rtl_ted_sps = 16;
    g_rtl_digital_landing_rate = 48000;
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    g_fail_in_flight_at_tune_snapshot = 1;
    rc |= expect_case(c->label, "advance to the digital target",
                      dsd_engine_trunk_scan_control(opts, state, DSD_TRUNK_SCAN_CONTROL_ADVANCE) == 0);
    rc |= expect_case(c->label, "the nfm retune failed between the target's timing and its retune",
                      !g_fail_in_flight_at_tune_snapshot && !g_retune_in_flight.active && g_rtl_analog_family == 0
                          && g_rtl_tune_freq == c->digital_hz);
    rc |= expect_case(c->label, "the target is timed for the switch's landing", state->samplesPerSymbol == 10);
    rc |= expect_case(c->label, "its retune carries the digital family, which lands it there",
                      tune_family_for(c->digital_hz) == DSD_RX_FAMILY_DIGITAL);
    rc |= expect_case(c->label, "and the TED it carries is timed for the same landing", g_rtl_ted_sps == 10);
    if (rc) {
        DSD_FPRINTF(stderr, "  %s: family %d, decoder sps=%d, TED %d\n", c->label, tune_family_for(c->digital_hz),
                    state->samplesPerSymbol, g_rtl_ted_sps);
    }
    rc |= stop_cqpsk_env_trunk_scan(opts, state, path);
    return rc;
}

/* The P25 chain, whose TED is the one the target was timed with, and the GFSK chain, which asks the landing rate for
 * its TED itself. */
int
test_trunk_scan_nfm_retune_fails_after_the_target_was_timed(void) {
    static const failed_after_timing_case cases[] = {
        {"p25 target timed before the nfm retune failed", "lsm,p25-conventional,851012500,,250,250,,\n", 851012500U, 1},
        {"dmr target timed before the nfm retune failed", "dmr,dmr-conventional,461400000,,250,250,,\n", 461400000U, 0},
    };
    int rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        rc |= run_nfm_retune_fails_after_the_target_was_timed(&cases[i]);
    }
    return rc;
}

/* A scoped command re-times a P25 target whose retune, carrying the digital family, is still outstanding. */
typedef struct {
    const char* label;
    int in_flight; /* 1: the nfm retune fails before the target's retune is prepared, which then times out in flight;
                      0: the target's retune waits queued behind the nfm one, which then fails */
} resume_behind_digital_retune_case;

/* Issue #583: the P25 target (no modulation, -mq, DSD_NEO_CQPSK=0) was timed for the output rate the digital family
 * lands on, 48 kHz on the FSK discriminator, and its retune carries that family, but the nfm retune it was timed behind
 * failed: the front end still runs CQPSK at 78125 Hz and nothing analog is outstanding. A command made under the target
 * before its retune lands (an option edit that changes what the target runs) resumes the scope, which times the target
 * again: its retune still lands where the digital family's prediction says, so the decoder is timed there, 10 samples
 * per symbol, not the 16 the live rate would give. */
static int
run_resume_behind_an_outstanding_digital_family_retune(const resume_behind_digital_retune_case* c) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    (void)dsd_test_setenv("DSD_NEO_CQPSK", "0", 1);
    dsd_neo_config_init();
    opts->mod_c4fm = 0;
    opts->mod_qpsk = 1;
    opts->mod_gfsk = 0;
    opts->mod_cli_lock = 1;
    state->rf_mod = 1;
    char path[DSD_TEST_PATH_MAX];
    int rc = start_family_trunk_scan(opts, state, path, sizeof path, kModulationHeader,
                                     "fire,nfm-conventional,154330000,,250,250,,\n"
                                     "lsm,p25-conventional,851012500,,250,250,,\n",
                                     1);
    rc |= expect_case(c->label, "the nfm retune is in flight",
                      g_retune_in_flight.freq == 154330000U && fake_retune_lands_analog(&g_retune_in_flight)
                          && g_rtl_analog_family == 0);
    g_rtl_family_rates = 0;
    g_rtl_output_rate = 78125;
    g_rtl_cqpsk_enable = 1;
    g_rtl_ted_sps = 16;
    g_rtl_digital_landing_rate = 48000;
    g_fail_in_flight_at_tune_snapshot = c->in_flight;
    rc |= expect_case(c->label, "advance to the p25 target",
                      dsd_engine_trunk_scan_control(opts, state, DSD_TRUNK_SCAN_CONTROL_ADVANCE) == 0);
    if (!c->in_flight) {
        land_outstanding_tune(&g_retune_in_flight, DSD_TRUNK_TUNE_RESULT_FAILED);
    }
    const fake_retune* p25 = c->in_flight ? &g_retune_in_flight : &g_retune_queued;
    rc |= expect_case(c->label, "its retune carries the digital family and is still outstanding",
                      tune_family_for(851012500U) == DSD_RX_FAMILY_DIGITAL && p25->active && p25->freq == 851012500U
                          && p25->profile.analog_family == DSD_RX_FAMILY_DIGITAL);
    rc |= expect_case(c->label, "the nfm retune failed: the front end still runs CQPSK at 78125 Hz",
                      !fake_retune_lands_analog(&g_retune_in_flight) && !fake_retune_lands_analog(&g_retune_queued)
                          && g_rtl_analog_family == 0 && g_rtl_cqpsk_enable == 1);
    rc |= expect_case(c->label, "the target is timed for the switch's landing", state->samplesPerSymbol == 10);

    rc |= expect_case(c->label, "the command suspends the scope", dsd_scan_mode_suspend(opts, state) == 1);
    opts->inverted_dmr = opts->inverted_dmr ? 0 : 1;
    rc |= expect_case(c->label, "the edit changes what the target runs", dsd_scan_mode_resume(opts, state) == 1);
    rc |= expect_case(c->label, "the resume times the target where its retune lands", state->samplesPerSymbol == 10);
    if (rc) {
        DSD_FPRINTF(stderr, "  %s: family %d, decoder sps=%d, TED %d\n", c->label, tune_family_for(851012500U),
                    state->samplesPerSymbol, p25->profile.ted_sps);
    }
    land_outstanding_tunes(DSD_TRUNK_TUNE_RESULT_OK);
    rc |= expect_case(c->label, "the p25 retune lands on the digital family",
                      g_rtl_analog_family == 0 && g_rtl_symbol_rate_hz == 4800);
    rc |= stop_cqpsk_env_trunk_scan(opts, state, path);
    return rc;
}

int
test_trunk_scan_resume_behind_an_outstanding_digital_family_retune(void) {
    static const resume_behind_digital_retune_case cases[] = {
        {"resume behind a p25 retune in flight", 1},
        {"resume behind a p25 retune queued", 0},
    };
    int rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        rc |= run_resume_behind_an_outstanding_digital_family_retune(&cases[i]);
    }
    return rc;
}

/* A row width the published DSP rate cannot fit is skipped at every visit without asking the stream for it: the stream
 * would log its refusal again each time the valid row beside it re-armed the log. Only the valid row's width ever
 * reaches the stream, and only its frequency is tuned. */
int
test_typed_scan_refused_width_skipped_without_the_stream(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    reset_rtl_profile_fakes();
    dsd_trunk_tuning_requests_reset();
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->scanner_mode = 1;
    mark_scan_list_imported(opts);
    opts->trunk_hangtime = 1;
    state->rtl_ctx = (RtlSdrContext*)state;
    g_rtl_request_rate_hz = 16000;
    state->lcn_freq_count = 2;
    state->trunk_lcn_freq[0] = 154530000L;
    state->trunk_lcn_freq[1] = 155530000L;
    const int widths[] = {12500, 20000};
    for (int row = 0; row < 2; row++) {
        rc |= expect_true("refusal row mode", dsd_channel_mode_set(state, (size_t)row, DSD_SCAN_MODE_NFM) == 0);
        dsd_scan_row_profile* profile = NULL;
        rc |= expect_true("refusal row profile", dsd_scan_profile_ensure(&profile) == 0 && profile);
        if (profile) {
            profile->values.present = DSD_SCAN_OPT_BANDWIDTH;
            profile->values.channel_bw_hz = widths[row];
            rc |= expect_true("refusal row width", dsd_channel_profile_set(state, (size_t)row, profile) == 0);
        }
    }
    for (int visit = 0; visit < 6; visit++) {
        state->last_cc_sync_time = time(NULL) - 11;
        noCarrier(opts, state);
    }
    rc |= expect_true("refused width never reaches the stream",
                      g_analog_attach_calls > 0 && g_analog_attach_max_width_hz == 12500);
    rc |= expect_true("refused row never tuned", g_rtl_tune_freq == 154530000U && g_rtl_analog_width_hz == 12500);
    if (g_analog_attach_max_width_hz != 12500) {
        DSD_FPRINTF(stderr, "  widest width asked of the stream: %d Hz\n", g_analog_attach_max_width_hz);
    }
    dsd_engine_channel_scan_leave(opts, state);
    state->rtl_ctx = NULL;
    free_test_runtime(opts, state);
    dsd_trunk_tuning_requests_reset();
    return rc;
}

/* DSD_NEO_CHANNEL_LPF=0 turns off the channel filter every explicit width needs, and the stream refuses such a width
 * at any rate. A row with its own width is then skipped at every visit without asking the stream, as a width the rate
 * cannot fit is, so a valid row beside it cannot re-arm the stream's refusal log at every rotation; a row on the unset
 * default still runs. */
int
test_typed_scan_width_skipped_under_channel_lpf_override(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    (void)dsd_test_setenv("DSD_NEO_CHANNEL_LPF", "0", 1);
    dsd_neo_config_init();
    int rc = 0;
    reset_rtl_profile_fakes();
    dsd_trunk_tuning_requests_reset();
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->scanner_mode = 1;
    mark_scan_list_imported(opts);
    opts->trunk_hangtime = 1;
    state->rtl_ctx = (RtlSdrContext*)state;
    g_rtl_request_rate_hz = 48000;
    state->lcn_freq_count = 2;
    state->trunk_lcn_freq[0] = 154530000L;
    state->trunk_lcn_freq[1] = 155530000L;
    for (int row = 0; row < 2; row++) {
        rc |= expect_true("lpf row mode", dsd_channel_mode_set(state, (size_t)row, DSD_SCAN_MODE_NFM) == 0);
    }
    dsd_scan_row_profile* profile = NULL;
    rc |= expect_true("lpf row profile", dsd_scan_profile_ensure(&profile) == 0 && profile);
    if (profile) {
        profile->values.present = DSD_SCAN_OPT_BANDWIDTH;
        profile->values.channel_bw_hz = 12500;
        rc |= expect_true("lpf row width", dsd_channel_profile_set(state, 1U, profile) == 0);
    }
    for (int visit = 0; visit < 6; visit++) {
        state->last_cc_sync_time = time(NULL) - 11;
        noCarrier(opts, state);
    }
    rc |= expect_true("explicit width never reaches the stream",
                      g_analog_attach_calls > 0 && g_analog_attach_max_width_hz == 0);
    rc |= expect_true("default-width row tuned", g_rtl_tune_freq == 154530000U && g_rtl_analog_width_hz == 0);
    dsd_engine_channel_scan_leave(opts, state);
    state->rtl_ctx = NULL;
    (void)dsd_test_unsetenv("DSD_NEO_CHANNEL_LPF");
    dsd_neo_config_init();
    free_test_runtime(opts, state);
    dsd_trunk_tuning_requests_reset();
    return rc;
}

/* An am row that sets no width of its own runs the AM default, 6 kHz, which always runs its channel filter (issue
 * #524), so a DSP rate too narrow for it (@p lpf_off 0: 6 kHz here, which filters at most 4.2 kHz) or
 * DSD_NEO_CHANNEL_LPF=0 (@p lpf_off 1) refuses it as it refuses an explicit width. The configured AM width is unset.
 * Such a row is skipped at every visit without asking the stream for the AM monitor, as a refused explicit width is,
 * while the nfm row beside it on the unset NFM default, which is never refused, runs. */
static int
typed_scan_am_default_width_skipped_without_the_stream(int lpf_off) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    if (lpf_off) {
        (void)dsd_test_setenv("DSD_NEO_CHANNEL_LPF", "0", 1);
        dsd_neo_config_init();
    }
    int rc = 0;
    reset_rtl_profile_fakes();
    dsd_trunk_tuning_requests_reset();
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->scanner_mode = 1;
    mark_scan_list_imported(opts);
    opts->trunk_hangtime = 1;
    opts->analog_am_bandwidth_hz = 0;
    state->rtl_ctx = (RtlSdrContext*)state;
    g_rtl_request_rate_hz = lpf_off ? 48000 : 6000;
    g_rtl_watch_freq = 118300000U;
    state->lcn_freq_count = 2;
    state->trunk_lcn_freq[0] = 154530000L;
    state->trunk_lcn_freq[1] = 118300000L;
    rc |= expect_true("am default nfm row mode", dsd_channel_mode_set(state, 0, DSD_SCAN_MODE_NFM) == 0);
    rc |= expect_true("am default am row mode", dsd_channel_mode_set(state, 1, DSD_SCAN_MODE_AM) == 0);
    for (int visit = 0; visit < 6; visit++) {
        state->last_cc_sync_time = time(NULL) - 11;
        noCarrier(opts, state);
    }
    rc |=
        expect_true("am default never reaches the stream", g_analog_attach_calls > 0 && g_analog_attach_am_calls == 0);
    rc |= expect_true("am default row never tuned", g_rtl_watch_tunes == 0 && g_rtl_tune_freq == 154530000U);
    if (rc) {
        DSD_FPRINTF(stderr, "  %s: AM monitor asked %d times, am row tuned %d times\n",
                    lpf_off ? "DSD_NEO_CHANNEL_LPF=0" : "6 kHz DSP rate", g_analog_attach_am_calls, g_rtl_watch_tunes);
    }
    dsd_engine_channel_scan_leave(opts, state);
    state->rtl_ctx = NULL;
    if (lpf_off) {
        (void)dsd_test_unsetenv("DSD_NEO_CHANNEL_LPF");
        dsd_neo_config_init();
    }
    free_test_runtime(opts, state);
    dsd_trunk_tuning_requests_reset();
    return rc;
}

int
test_typed_scan_am_default_width_skipped_without_the_stream(void) {
    return typed_scan_am_default_width_skipped_without_the_stream(0)
           | typed_scan_am_default_width_skipped_without_the_stream(1);
}

/* What the analog monitor does for each block while its carrier is open: stamp carrier activity, the -Y hangtime
 * anchor. */
static void
stamp_monitor_carrier(dsd_state* state) {
    state->last_cc_sync_time = time(NULL);
    state->last_cc_sync_time_m = dsd_decode_now_mono_s();
}

/* The monitor stamps carrier activity whatever audio_out says (DSP_SYMBOL_REPLAY proves the stamp with audio_out = 0);
 * here the -Y rotation keeps an analog row of class @p mode (nfm, or am: the AM monitor stamps its carrier the same
 * way, issue #526) on air while those stamps keep arriving, a visit already past -t included, and a global
 * --scan-voice-only does not take the row over. Once they stop, the row steps -t later; and a row --scan-max-visit-ms
 * ends a visit whose carrier never drops. */
static int
typed_scan_analog_row_holds_on_carrier(dsd_scan_mode mode) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    reset_rtl_profile_fakes();
    dsd_trunk_tuning_requests_reset();
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->scanner_mode = 1;
    mark_scan_list_imported(opts);
    opts->trunk_hangtime = 1;
    opts->audio_out = 0;
    opts->scan_voice_only = 1;
    state->rtl_ctx = (RtlSdrContext*)state;
    state->lcn_freq_count = 2;
    state->trunk_lcn_freq[0] = 154630000L;
    state->trunk_lcn_freq[1] = 461500000L;
    rc |= expect_true("hold analog row", dsd_channel_mode_set(state, 0, mode) == 0);
    rc |= expect_true("hold dmr row", dsd_channel_mode_set(state, 1, DSD_SCAN_MODE_DMR) == 0);
    dsd_scan_row_profile* profile = NULL;
    rc |= expect_true("hold row profile", dsd_scan_profile_ensure(&profile) == 0 && profile);
    if (profile) {
        profile->values.present = DSD_SCAN_OPT_MAX_VISIT;
        profile->values.max_visit_ms = 1000;
        rc |= expect_true("hold row cap", dsd_channel_profile_set(state, 0, profile) == 0);
    }

    state->last_cc_sync_time = time(NULL) - 11;
    noCarrier(opts, state);
    rc |= expect_true("hold analog row on air", state->lcn_freq_roll == 1 && opts->analog_only == 1
                                                    && opts->scan_max_visit_ms == 1000
                                                    && opts->analog_demod == dsd_scan_mode_analog_kind(mode));
    rc |= expect_true("voice gate never owns the analog row", !dsd_scan_voice_gate_owns_step(opts, state));

    /* Carrier keeps arriving on a visit already 5 s old, past -t: the row stays. The cap is out of the way here. */
    opts->scan_max_visit_ms = 0;
    const int tunes_before = g_rtl_tune_calls;
    for (int pass = 0; pass < 4; pass++) {
        stamp_monitor_carrier(state);
        seed_visit_anchor(state, dsd_decode_now_mono_s() - 5.0);
        dsd_engine_scan_visit_tick(opts, state, dsd_decode_now_mono_s());
        noCarrier(opts, state);
    }
    rc |= expect_true("carrier holds the analog row past -t",
                      state->lcn_freq_roll == 1 && g_rtl_tune_calls == tunes_before);

    /* The carrier stops: -t after the last stamp the rotation moves on. */
    state->last_cc_sync_time = time(NULL) - 2;
    dsd_engine_scan_visit_tick(opts, state, dsd_decode_now_mono_s());
    noCarrier(opts, state);
    rc |= expect_true("analog row steps -t after the carrier",
                      state->lcn_freq_roll == 2 && g_rtl_tune_freq == 461500000U);

    /* Back on the analog row with its --scan-max-visit-ms 1000 in force: a carrier that never drops still ends a visit
       that has lasted past the cap. The voice gate is off, so the DMR row between does not wait out its window. */
    opts->scan_voice_only = 0;
    state->last_cc_sync_time = time(NULL) - 11;
    noCarrier(opts, state);
    rc |= expect_true("analog row again", state->lcn_freq_roll == 1 && opts->scan_max_visit_ms == 1000);
    stamp_monitor_carrier(state);
    seed_visit_anchor(state, dsd_decode_now_mono_s() - 5.0);
    noCarrier(opts, state);
    rc |= expect_true("visit cap ends a carrier-held analog row",
                      state->lcn_freq_roll == 2 && g_rtl_tune_freq == 461500000U);

    dsd_engine_channel_scan_leave(opts, state);
    state->rtl_ctx = NULL;
    free_test_runtime(opts, state);
    dsd_trunk_tuning_requests_reset();
    if (rc) {
        DSD_FPRINTF(stderr, "%s row carrier hold failed\n", dsd_scan_mode_name(mode));
    }
    return rc;
}

int
test_typed_scan_analog_rows_hold_on_carrier(void) {
    return typed_scan_analog_row_holds_on_carrier(DSD_SCAN_MODE_NFM)
           | typed_scan_analog_row_holds_on_carrier(DSD_SCAN_MODE_AM);
}

/* Issue #527: a typed nfm row with its own tone policy (--tone-allow 100.0) on a digital-configured -Y list. The row's
 * policy goes on air with the row; a carrier it is still checking holds the row, as does one it lets through; an
 * operator hold keeps the row, muted, when the traffic turns out to carry another tone; and once released, rejected
 * traffic steps the row at the next pass though -t has long to run. Departure puts the configured policy (off) back. */
int
test_typed_scan_nfm_row_tone_rejection_steps(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    reset_rtl_profile_fakes();
    dsd_trunk_tuning_requests_reset();
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->scanner_mode = 1;
    mark_scan_list_imported(opts);
    opts->trunk_hangtime = 30;
    state->rtl_ctx = (RtlSdrContext*)state;
    state->lcn_freq_count = 2;
    state->trunk_lcn_freq[0] = 154645000L;
    state->trunk_lcn_freq[1] = 461525000L;
    rc |= expect_true("tone nfm row", dsd_channel_mode_set(state, 0, DSD_SCAN_MODE_NFM) == 0);
    rc |= expect_true("tone dmr row", dsd_channel_mode_set(state, 1, DSD_SCAN_MODE_DMR) == 0);
    dsd_scan_row_profile* profile = NULL;
    rc |= expect_true("tone row profile", dsd_scan_profile_ensure(&profile) == 0 && profile);
    if (profile) {
        profile->values.present = DSD_SCAN_OPT_TONE;
        profile->values.tone_filter = DSD_TONE_FILTER_ALLOW;
        rc |= expect_true("tone row list", dsd_tone_set_parse("100.0", &profile->values.tone_set, NULL, 0) == 0);
        rc |= expect_true("tone row profile set", dsd_channel_profile_set(state, 0, profile) == 0);
    }

    state->last_cc_sync_time = time(NULL) - 40;
    noCarrier(opts, state);
    rc |= expect_true("tone row on air", state->lcn_freq_roll == 1 && opts->analog_only == 1
                                             && opts->analog_tone_filter == DSD_TONE_FILTER_ALLOW);
    state->analog_rx.carrier_open = 1;
    state->analog_rx.gate = DSD_ANALOG_TONE_GATE_PENDING;
    noCarrier(opts, state);
    rc |= expect_true("tone check holds the row", state->lcn_freq_roll == 1);
    /* The check stamps no carrier activity: with -t long run out since the row landed, it still holds the row. */
    state->last_cc_sync_time = time(NULL) - 40;
    noCarrier(opts, state);
    rc |= expect_true("tone check holds the row past -t", state->lcn_freq_roll == 1 && g_rtl_tune_freq == 154645000U);
    state->analog_rx.gate = DSD_ANALOG_TONE_GATE_ALLOWED;
    stamp_monitor_carrier(state);
    noCarrier(opts, state);
    rc |= expect_true("allowed traffic holds the row", state->lcn_freq_roll == 1 && g_rtl_tune_freq == 154645000U);
    /* The allowed traffic turns out to carry another tone, under the operator's hold: muted, and the row stays. */
    state->lcn_scan_hold = 1;
    state->analog_rx.gate = DSD_ANALOG_TONE_GATE_REJECTED;
    noCarrier(opts, state);
    noCarrier(opts, state);
    rc |= expect_true("a hold keeps the rejected row", state->lcn_freq_roll == 1 && g_rtl_tune_freq == 154645000U
                                                           && opts->analog_tone_filter == DSD_TONE_FILTER_ALLOW);
    state->lcn_scan_hold = 0;
    noCarrier(opts, state);
    rc |= expect_true("rejection steps the row", state->lcn_freq_roll == 2 && g_rtl_tune_freq == 461525000U);
    rc |= expect_true("departure restores the policy",
                      opts->analog_tone_filter == DSD_TONE_FILTER_OFF && opts->analog_only == 0);

    dsd_engine_channel_scan_leave(opts, state);
    state->rtl_ctx = NULL;
    free_test_runtime(opts, state);
    dsd_trunk_tuning_requests_reset();
    return rc;
}

/* One -fA (or -fM, @p am) -Y session on the opening frequency under an open carrier whose tone verdict is @p gate:
 * nothing has landed, and the anchor is past -t. */
typedef struct {
    const char* label;
    int am;
    int gate;
    dsd_scan_mode first;   /* row 0's mode; row 1 is an nfm row, or untyped with @p untyped */
    int untyped;           /* the list declares no mode at all */
    int avoid_first;       /* the operator avoided row 0 */
    const char* input_dev; /* NULL: a receiver */
    int enters;            /* the pass past -t enters a row */
    int late_list;         /* the list arrives after a pass without one, as an import mid-run */
} opening_carrier_case;

static int
opening_carrier_case_run(const opening_carrier_case* c) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    reset_rtl_profile_fakes();
    dsd_trunk_tuning_requests_reset();
    rc |= expect_true(c->label, dsd_apply_decode_mode_preset(c->am ? DSDCFG_MODE_AM : DSDCFG_MODE_ANALOG,
                                                             DSD_DECODE_PRESET_PROFILE_CLI, opts, state)
                                    == 0);
    g_rtl_analog_family = 1;
    opts->audio_in_type = AUDIO_IN_RTL;
    if (c->input_dev) {
        DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", c->input_dev);
    }
    opts->scanner_mode = 1;
    mark_scan_list_imported(opts);
    opts->trunk_hangtime = 5;
    state->rtl_ctx = (RtlSdrContext*)state;
    state->lcn_freq_count = 2;
    state->trunk_lcn_freq[0] = 461525000L;
    state->trunk_lcn_freq[1] = 154645000L;
    if (!c->untyped) {
        rc |= expect_true(c->label, dsd_channel_mode_set(state, 0, c->first) == 0
                                        && dsd_channel_mode_set(state, 1, DSD_SCAN_MODE_NFM) == 0);
    }
    if (c->avoid_first) {
        rc |= expect_true(c->label, dsd_state_trunk_lcn_avoid_set(state, 0, 1) >= 0);
    }
    state->analog_rx.carrier_open = 1;
    state->analog_rx.gate = (uint8_t)c->gate;

    if (c->late_list) {
        state->lcn_freq_count = 0;
        stamp_monitor_carrier(state);
        noCarrier(opts, state);
        rc |= expect_true(c->label, g_rtl_tune_calls == 0 && state->scan_y_opening_stay == 0U);
        state->lcn_freq_count = 2;
    }
    /* Within -t of the start nothing moves, whatever the verdict. */
    stamp_monitor_carrier(state);
    noCarrier(opts, state);
    rc |= expect_true(c->label, g_rtl_tune_calls == 0 && state->scan_y_opening_stay == (c->enters ? 1U : 0U));
    /* The monitor block would have stamped its carrier here (symbol_stamp_unsynced_carrier()), had the stay not been the
       opening one: where it is not, the anchor stays fresh. */
    if (state->scan_y_opening_stay) {
        state->last_cc_sync_time = time(NULL) - 11;
        state->last_cc_sync_time_m = dsd_decode_now_mono_s() - 11.0;
    } else {
        stamp_monitor_carrier(state);
    }
    noCarrier(opts, state);
    if (c->enters) {
        rc |= expect_true(c->label, g_rtl_tune_calls == 1 && g_rtl_tune_freq == 461525000U && opts->frame_dmr == 1
                                        && !opts->analog_only && g_rtl_analog_family == 0);
    } else {
        rc |= expect_true(c->label, g_rtl_tune_calls == 0 && opts->analog_only == 1);
    }
    rc |= expect_true(c->label, state->scan_y_opening_stay == 0U);

    dsd_engine_channel_scan_leave(opts, state);
    state->rtl_ctx = NULL;
    free_test_runtime(opts, state);
    dsd_trunk_tuning_requests_reset();
    return rc;
}

/* Issue #1195: a typed -Y scan on an analog session enters its first row -t after the start, though a carrier on the
 * opening frequency keeps the monitor open, whatever its tone verdict. Before, the carrier (or noise with the squelch
 * open) held the scan there for good. Unchanged: a list with no digital row to reach, an untyped one, and an I/Q replay,
 * whose retunes are all refused, hold on it. A row once entered holds on its own carrier: the monitor's return on row 1
 * is test_typed_scan_analog_row_holds_on_carrier()'s. */
int
test_opening_carrier_does_not_hold_a_typed_scan(void) {
    static const opening_carrier_case cases[] = {
        {"opening: no policy", 0, DSD_ANALOG_TONE_GATE_OFF, DSD_SCAN_MODE_DMR, 0, 0, NULL, 1, 0},
        {"opening: tone pending", 0, DSD_ANALOG_TONE_GATE_PENDING, DSD_SCAN_MODE_DMR, 0, 0, NULL, 1, 0},
        {"opening: tone allowed", 0, DSD_ANALOG_TONE_GATE_ALLOWED, DSD_SCAN_MODE_DMR, 0, 0, NULL, 1, 0},
        {"opening: tone rejected", 0, DSD_ANALOG_TONE_GATE_REJECTED, DSD_SCAN_MODE_DMR, 0, 0, NULL, 1, 0},
        {"opening: AM session", 1, DSD_ANALOG_TONE_GATE_OFF, DSD_SCAN_MODE_DMR, 0, 0, NULL, 1, 0},
        {"opening: analog-only list", 0, DSD_ANALOG_TONE_GATE_ALLOWED, DSD_SCAN_MODE_NFM, 0, 0, NULL, 0, 0},
        {"opening: untyped list", 0, DSD_ANALOG_TONE_GATE_ALLOWED, DSD_SCAN_MODE_INHERIT, 1, 0, NULL, 0, 0},
        {"opening: digital row avoided", 0, DSD_ANALOG_TONE_GATE_ALLOWED, DSD_SCAN_MODE_DMR, 0, 1, NULL, 0, 0},
        {"opening: replay", 0, DSD_ANALOG_TONE_GATE_ALLOWED, DSD_SCAN_MODE_DMR, 0, 0, "iqreplay:capture.iq.json", 0, 0},
        {"opening: list imported mid-run", 0, DSD_ANALOG_TONE_GATE_ALLOWED, DSD_SCAN_MODE_DMR, 0, 0, NULL, 1, 1},
    };
    int rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        rc |= opening_carrier_case_run(&cases[i]);
    }
    return rc;
}

/* Issue #527: a row skipped at every visit for a width the DSP rate cannot filter is nowhere to go either. Rejected
 * traffic on the one row the scanner can tune stays muted where it is, pass after pass, instead of stepping onto the
 * refused row, failing there, and landing back on the same row to end the reception and judge it again. The row on
 * air is where the receiver landed: a start that failed on the refused row just before the traffic came does not make
 * the list look as if it had somewhere else to go. */
int
test_typed_scan_tone_rejection_with_a_refused_row(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    reset_rtl_profile_fakes();
    dsd_trunk_tuning_requests_reset();
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->scanner_mode = 1;
    mark_scan_list_imported(opts);
    opts->trunk_hangtime = 1;
    state->rtl_ctx = (RtlSdrContext*)state;
    g_rtl_request_rate_hz = 16000;
    state->lcn_freq_count = 2;
    state->trunk_lcn_freq[0] = 154645000L;
    state->trunk_lcn_freq[1] = 155645000L;
    for (int row = 0; row < 2; row++) {
        rc |= expect_true("refused-row mode", dsd_channel_mode_set(state, (size_t)row, DSD_SCAN_MODE_NFM) == 0);
        dsd_scan_row_profile* profile = NULL;
        rc |= expect_true("refused-row profile", dsd_scan_profile_ensure(&profile) == 0 && profile);
        if (!profile) {
            continue;
        }
        if (row == 0) {
            profile->values.present = DSD_SCAN_OPT_TONE;
            profile->values.tone_filter = DSD_TONE_FILTER_ALLOW;
            rc |= expect_true("refused-row list", dsd_tone_set_parse("100.0", &profile->values.tone_set, NULL, 0) == 0);
        } else {
            profile->values.present = DSD_SCAN_OPT_BANDWIDTH;
            profile->values.channel_bw_hz = 20000; /* does not fit the 16 kHz DSP rate */
        }
        rc |= expect_true("refused-row profile set", dsd_channel_profile_set(state, (size_t)row, profile) == 0);
    }

    state->last_cc_sync_time = time(NULL) - 11;
    noCarrier(opts, state);
    rc |= expect_true("refused-row: the tunable row on air", state->lcn_freq_roll == 1 && g_rtl_tune_freq == 154645000U
                                                                 && opts->analog_tone_filter == DSD_TONE_FILTER_ALLOW);
    /* The idle row's hangtime runs out: the step tries the refused row, which fails before any backend moves. */
    state->last_cc_sync_time = time(NULL) - 11;
    noCarrier(opts, state);
    rc |=
        expect_true("refused-row: the refused row failed", state->lcn_freq_roll == 2 && g_rtl_tune_freq == 154645000U);

    /* Traffic comes on the row on air, and the policy rejects it: it stays, muted, pass after pass, -t long run out. */
    state->analog_rx.carrier_open = 1;
    state->analog_rx.gate = DSD_ANALOG_TONE_GATE_REJECTED;
    const uint32_t generation = state->analog_rx.generation;
    const int tunes_before = g_rtl_tune_calls;
    for (int pass = 0; pass < 4; pass++) {
        noCarrier(opts, state);
    }
    rc |= expect_true("refused-row: rejected traffic stays",
                      g_rtl_tune_calls == tunes_before && g_rtl_tune_freq == 154645000U && state->lcn_freq_roll == 2);
    rc |= expect_true("refused-row: the reception is kept", state->analog_rx.gate == DSD_ANALOG_TONE_GATE_REJECTED
                                                                && state->analog_rx.generation == generation);
    if (state->analog_rx.generation != generation || g_rtl_tune_calls != tunes_before) {
        DSD_FPRINTF(stderr, "  generation %u -> %u, tunes %d -> %d, roll %d\n", generation, state->analog_rx.generation,
                    tunes_before, g_rtl_tune_calls, state->lcn_freq_roll);
    }

    dsd_engine_channel_scan_leave(opts, state);
    state->rtl_ctx = NULL;
    free_test_runtime(opts, state);
    dsd_trunk_tuning_requests_reset();
    return rc;
}

/* Issue #527 beside #526: an am row is weighed as a place for rejected traffic to go by the AM width it runs, never the
 * NFM one. The configured --am-bandwidth-hz is 20000 and the configured NFM width unset. @p own_am_hz 0: the am row
 * sets no width, so it runs the configured 20 kHz, which the 16 kHz DSP rate cannot filter, where an nfm row would run
 * the unset NFM default, which is never refused; rejected traffic on the nfm row stays there, muted, until a 48 kHz
 * rate fits the am row, and then steps to it. @p own_am_hz 5000: the am row's own AM width, which the 16 kHz rate
 * filters and which is below the NFM range; rejected traffic steps to it at the first pass. */
static int
typed_scan_tone_rejection_weighs_an_am_row(int own_am_hz) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    reset_rtl_profile_fakes();
    dsd_trunk_tuning_requests_reset();
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->scanner_mode = 1;
    mark_scan_list_imported(opts);
    opts->trunk_hangtime = 30;
    opts->analog_nfm_bandwidth_hz = 0;
    opts->analog_am_bandwidth_hz = 20000;
    state->rtl_ctx = (RtlSdrContext*)state;
    g_rtl_request_rate_hz = 16000;
    g_rtl_watch_freq = 118300000U;
    state->lcn_freq_count = 2;
    state->trunk_lcn_freq[0] = 154645000L;
    state->trunk_lcn_freq[1] = 118300000L;
    rc |= expect_true("am-alternate nfm row", dsd_channel_mode_set(state, 0, DSD_SCAN_MODE_NFM) == 0);
    rc |= expect_true("am-alternate am row", dsd_channel_mode_set(state, 1, DSD_SCAN_MODE_AM) == 0);
    dsd_scan_row_profile* profile = NULL;
    rc |= expect_true("am-alternate tone profile", dsd_scan_profile_ensure(&profile) == 0 && profile);
    if (profile) {
        profile->values.present = DSD_SCAN_OPT_TONE;
        profile->values.tone_filter = DSD_TONE_FILTER_ALLOW;
        rc |= expect_true("am-alternate list", dsd_tone_set_parse("100.0", &profile->values.tone_set, NULL, 0) == 0);
        rc |= expect_true("am-alternate tone profile set", dsd_channel_profile_set(state, 0, profile) == 0);
    }
    if (own_am_hz > 0) {
        profile = NULL;
        rc |= expect_true("am-alternate width profile", dsd_scan_profile_ensure(&profile) == 0 && profile);
        if (profile) {
            profile->values.present = DSD_SCAN_OPT_BANDWIDTH;
            profile->values.channel_bw_hz = own_am_hz;
            profile->values.channel_bw_kind = DSD_ANALOG_DEMOD_AM;
            rc |= expect_true("am-alternate width profile set", dsd_channel_profile_set(state, 1, profile) == 0);
        }
    }

    state->last_cc_sync_time = time(NULL) - 40;
    noCarrier(opts, state);
    rc |= expect_true("am-alternate: the nfm row on air", state->lcn_freq_roll == 1 && g_rtl_tune_freq == 154645000U
                                                              && opts->analog_tone_filter == DSD_TONE_FILTER_ALLOW);

    state->analog_rx.carrier_open = 1;
    state->analog_rx.gate = DSD_ANALOG_TONE_GATE_REJECTED;
    const uint32_t generation = state->analog_rx.generation;
    const int tunes_before = g_rtl_tune_calls;
    if (own_am_hz == 0) {
        for (int pass = 0; pass < 4; pass++) {
            noCarrier(opts, state);
        }
        rc |= expect_true("am-alternate: rejected traffic stays beside a refused am row",
                          g_rtl_tune_calls == tunes_before && g_rtl_watch_tunes == 0 && state->lcn_freq_roll == 1
                              && state->analog_rx.generation == generation);
        /* A DSP rate that fits the configured AM width makes the am row somewhere to go. */
        g_rtl_request_rate_hz = 48000;
    }
    noCarrier(opts, state);
    rc |= expect_true("am-alternate: rejected traffic steps to the am row",
                      state->lcn_freq_roll == 2 && g_rtl_watch_tunes == 1 && g_rtl_tune_freq == 118300000U);
    if (rc) {
        DSD_FPRINTF(stderr, "  am row width %d at %d Hz: generation %u -> %u, tunes %d -> %d, am tunes %d, roll %d\n",
                    own_am_hz, g_rtl_request_rate_hz, generation, state->analog_rx.generation, tunes_before,
                    g_rtl_tune_calls, g_rtl_watch_tunes, state->lcn_freq_roll);
    }

    dsd_engine_channel_scan_leave(opts, state);
    state->rtl_ctx = NULL;
    free_test_runtime(opts, state);
    dsd_trunk_tuning_requests_reset();
    return rc;
}

int
test_typed_scan_tone_rejection_weighs_an_am_row(void) {
    return typed_scan_tone_rejection_weighs_an_am_row(0) | typed_scan_tone_rejection_weighs_an_am_row(5000);
}

/* Row @p row of a typed -Y list declaring @p mode, with its own tone policy on @p list unless @p tone_filter is -1. */
static int
set_tone_scan_row(dsd_state* state, int row, dsd_scan_mode mode, int tone_filter, const char* list) {
    int rc = expect_true("tone scan row mode", dsd_channel_mode_set(state, (size_t)row, mode) == 0);
    if (tone_filter < 0) {
        return rc;
    }
    dsd_scan_row_profile* profile = NULL;
    rc |= expect_true("tone scan row profile", dsd_scan_profile_ensure(&profile) == 0 && profile);
    if (!profile) {
        return 1;
    }
    profile->values.present = DSD_SCAN_OPT_TONE;
    profile->values.tone_filter = tone_filter;
    rc |= expect_true("tone scan row list", dsd_tone_set_parse(list, &profile->values.tone_set, NULL, 0) == 0);
    rc |= expect_true("tone scan row profile set", dsd_channel_profile_set(state, (size_t)row, profile) == 0);
    return rc;
}

/* What the tap publishes for traffic the tone policy rejected: the CTCSS tone the detectors hold locked (@p tenths),
 * or, for 0, no tone found within the window. */
static void
seed_tone_rejection(dsd_state* state, int tenths) {
    state->analog_rx.carrier_open = 1;
    state->analog_rx.gate = DSD_ANALOG_TONE_GATE_REJECTED;
    state->analog_rx.tone_state = tenths > 0 ? DSD_ANALOG_TONE_STATE_LOCKED : DSD_ANALOG_TONE_STATE_NONE;
    state->analog_rx.tone_kind = tenths > 0 ? DSD_ANALOG_TONE_KIND_CTCSS : DSD_ANALOG_TONE_KIND_NONE;
    state->analog_rx.ctcss_tenths_hz = tenths;
    state->analog_rx.gate_no_tone = tenths > 0 ? 0 : 1;
}

/* One case of test_typed_scan_tone_rejection_weighs_same_frequency_rows(): row 0 an nfm row with --tone-allow 100.0,
 * row 1 on the same frequency declaring @p mode with its own @p tone_filter and @p list (-1: none), traffic rejected on
 * row 0 as seed_tone_rejection() publishes it for @p tenths. With @p want_step the next pass lands on row 1; otherwise
 * row 0 keeps the traffic, muted, pass after pass, the reception never ended, under "Carrier" with no timer. */
static int
typed_scan_same_frequency_case(const char* stage, dsd_scan_mode mode, int tone_filter, const char* list, int tenths,
                               int want_step) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    reset_rtl_profile_fakes();
    dsd_trunk_tuning_requests_reset();
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->scanner_mode = 1;
    mark_scan_list_imported(opts);
    opts->trunk_hangtime = 30;
    state->rtl_ctx = (RtlSdrContext*)state;
    state->lcn_freq_count = 2;
    state->trunk_lcn_freq[0] = 154430000L;
    state->trunk_lcn_freq[1] = 154430000L;
    rc |= set_tone_scan_row(state, 0, DSD_SCAN_MODE_NFM, DSD_TONE_FILTER_ALLOW, "100.0");
    rc |= set_tone_scan_row(state, 1, mode, tone_filter, list);

    state->last_cc_sync_time = time(NULL) - 40;
    noCarrier(opts, state);
    rc |= expect_true("same-frequency: the allow-100.0 row on air",
                      state->lcn_freq_roll == 1 && opts->analog_only == 1
                          && opts->analog_tone_filter == DSD_TONE_FILTER_ALLOW
                          && dsd_tone_set_contains_ctcss(&opts->analog_tone_set, 1000));
    seed_tone_rejection(state, tenths);
    const uint32_t generation = state->analog_rx.generation;
    for (int pass = 0; pass < (want_step ? 1 : 4); pass++) {
        noCarrier(opts, state);
    }
    if (want_step) {
        rc |= expect_true("same-frequency: rejected traffic steps to the second row", state->lcn_freq_roll == 2);
    } else {
        rc |= expect_true("same-frequency: rejected traffic stays",
                          state->lcn_freq_roll == 1 && state->analog_rx.generation == generation
                              && state->analog_rx.gate == DSD_ANALOG_TONE_GATE_REJECTED);
        dsd_engine_scan_y_timing_tick(opts, state, dsd_decode_now_mono_s(), (double)time(NULL));
        rc |= expect_true("same-frequency: Carrier with no timer",
                          state->scan_timing.reason == (uint8_t)DSD_SCAN_STAY_CARRIER
                              && state->scan_timing.deadline_m < 0.0);
    }
    if (rc) {
        DSD_FPRINTF(stderr, "  %s: roll %d, generation %u -> %u, reason %u, deadline %.3f\n", stage,
                    state->lcn_freq_roll, generation, state->analog_rx.generation, (unsigned)state->scan_timing.reason,
                    state->scan_timing.deadline_m);
    }

    dsd_engine_channel_scan_leave(opts, state);
    state->rtl_ctx = NULL;
    free_test_runtime(opts, state);
    dsd_trunk_tuning_requests_reset();
    return rc;
}

/* Issue #527: a typed -Y list may list one frequency on several rows, each with its own class and options. A row on the
 * frequency on air is somewhere to take rejected traffic when a step to it would judge that traffic otherwise: a row of
 * another class (a mixed-mode repeater's dmr row, an am row, a row inheriting the digital decode mode), which runs no
 * tone check, or an nfm row whose policy -- its own, or the configured one (off here) -- passes what the verdict rests
 * on: the tone locked, or no tone at all. Fire and EMS sharing a repeater, each with its own allow list: EMS traffic
 * rejected on the fire row moves to the EMS row. A row that would reject the traffic too -- the same policy, or another
 * that rejects this tone as well -- is nowhere to go, since a step would land there, end the reception, reject the
 * same traffic and step back, for as long as it lasted. */
int
test_typed_scan_tone_rejection_weighs_same_frequency_rows(void) {
    int rc = 0;
    rc |= typed_scan_same_frequency_case("a dmr row", DSD_SCAN_MODE_DMR, -1, NULL, 0, 1);
    rc |= typed_scan_same_frequency_case("an am row", DSD_SCAN_MODE_AM, -1, NULL, 0, 1);
    rc |= typed_scan_same_frequency_case("a row inheriting the digital mode", DSD_SCAN_MODE_INHERIT, -1, NULL, 0, 1);
    rc |= typed_scan_same_frequency_case("an nfm row allowing the tone", DSD_SCAN_MODE_NFM, DSD_TONE_FILTER_ALLOW,
                                         "131.8", 1318, 1);
    rc |= typed_scan_same_frequency_case("an nfm row rejecting the tone too", DSD_SCAN_MODE_NFM, DSD_TONE_FILTER_ALLOW,
                                         "131.8", 1035, 0);
    rc |= typed_scan_same_frequency_case("an nfm row with the same policy", DSD_SCAN_MODE_NFM, DSD_TONE_FILTER_ALLOW,
                                         "100.0", 0, 0);
    rc |= typed_scan_same_frequency_case("an nfm row blocking only other tones", DSD_SCAN_MODE_NFM,
                                         DSD_TONE_FILTER_BLOCK, "67.0", 0, 1);
    rc |= typed_scan_same_frequency_case("an nfm row blocking the tone", DSD_SCAN_MODE_NFM, DSD_TONE_FILTER_BLOCK,
                                         "103.5", 1035, 0);
    rc |= typed_scan_same_frequency_case("an nfm row running the configured policy", DSD_SCAN_MODE_NFM, -1, NULL, 0, 1);
    return rc;
}

/* Issue #527: a code is one DCS signal under either of its spellings, so a same-frequency row whose own list only
 * respells the policy in force (D047N for D023I) runs that policy and would reject the same traffic: it is nowhere to
 * go, even once the value the rejection rested on is lost (no locked code, no "no tone" verdict to weigh). A list of
 * the code's other polarity is another policy, which may pass the traffic, so that row is somewhere to go. */
int
test_typed_scan_respelled_policy_rejects_alike(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    opts->scanner_mode = 1;
    mark_scan_list_imported(opts);
    opts->analog_only = 1;
    opts->analog_tone_filter = DSD_TONE_FILTER_BLOCK;
    rc |= expect_true("respelled: the policy in force",
                      dsd_tone_set_parse("100.0/D023I", &opts->analog_tone_set, NULL, 0) == 0);
    state->lcn_freq_count = 2;
    state->lcn_freq_roll = 1; /* row 0 is on air */
    state->trunk_lcn_freq[0] = 154430000L;
    state->trunk_lcn_freq[1] = 154430000L;
    rc |= set_tone_scan_row(state, 0, DSD_SCAN_MODE_NFM, DSD_TONE_FILTER_BLOCK, "100.0/D023I");
    rc |= set_tone_scan_row(state, 1, DSD_SCAN_MODE_NFM, DSD_TONE_FILTER_BLOCK, "D047N/100");
    state->analog_rx.carrier_open = 1;
    state->analog_rx.gate = DSD_ANALOG_TONE_GATE_REJECTED;
    state->analog_rx.tone_state = DSD_ANALOG_TONE_STATE_ACQUIRING;
    rc |= expect_true("respelled: the same policy is nowhere to go",
                      dsd_engine_channel_scan_has_other_row(opts, state) == 0);
    rc |= set_tone_scan_row(state, 1, DSD_SCAN_MODE_NFM, DSD_TONE_FILTER_BLOCK, "D047I/100");
    rc |= expect_true("respelled: another polarity is somewhere to go",
                      dsd_engine_channel_scan_has_other_row(opts, state) == 1);
    free_test_runtime(opts, state);
    return rc;
}

/* Issue #527 beside #526: an am row runs the AM monitor, which hears no CTCSS or DCS, so the configured tone policy
 * (--tone-allow 100.0 here) judges nothing there. A verdict still published (a rejection an nfm row left behind) is not
 * in force: the row's carrier holds it under "Carrier", never "Tone check", and nothing steps it; the configured policy
 * stays as it was. */
int
test_typed_scan_am_row_ignores_the_tone_filter(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    reset_rtl_profile_fakes();
    dsd_trunk_tuning_requests_reset();
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->scanner_mode = 1;
    mark_scan_list_imported(opts);
    opts->trunk_hangtime = 30;
    opts->analog_tone_filter = DSD_TONE_FILTER_ALLOW;
    rc |= expect_true("am tone list", dsd_tone_set_parse("100.0", &opts->analog_tone_set, NULL, 0) == 0);
    state->rtl_ctx = (RtlSdrContext*)state;
    state->lcn_freq_count = 2;
    state->trunk_lcn_freq[0] = 118300000L;
    state->trunk_lcn_freq[1] = 461525000L;
    rc |= expect_true("am tone row", dsd_channel_mode_set(state, 0, DSD_SCAN_MODE_AM) == 0);
    rc |= expect_true("am tone dmr row", dsd_channel_mode_set(state, 1, DSD_SCAN_MODE_DMR) == 0);

    state->last_cc_sync_time = time(NULL) - 40;
    noCarrier(opts, state);
    rc |= expect_true("am row on air", state->lcn_freq_roll == 1 && opts->analog_only == 1
                                           && opts->analog_demod == DSD_ANALOG_DEMOD_AM
                                           && opts->analog_tone_filter == DSD_TONE_FILTER_ALLOW);
    for (int pass = 0; pass < 3; pass++) {
        state->analog_rx.carrier_open = 1;
        state->analog_rx.gate = DSD_ANALOG_TONE_GATE_REJECTED;
        stamp_monitor_carrier(state);
        rc |= expect_true("no verdict in force on the AM monitor",
                          dsd_scan_analog_carrier_open(opts, state)
                              && dsd_scan_analog_tone_gate(opts, state) == DSD_ANALOG_TONE_GATE_OFF);
        noCarrier(opts, state);
    }
    rc |= expect_true("the carrier holds the am row", state->lcn_freq_roll == 1 && g_rtl_tune_freq == 118300000U);
    dsd_engine_scan_y_timing_tick(opts, state, dsd_decode_now_mono_s(), (double)time(NULL));
    rc |= expect_true("am row reads Carrier", state->scan_timing.reason == (uint8_t)DSD_SCAN_STAY_CARRIER);

    dsd_engine_channel_scan_leave(opts, state);
    rc |= expect_true("configured policy kept", opts->analog_tone_filter == DSD_TONE_FILTER_ALLOW
                                                    && dsd_tone_set_contains_ctcss(&opts->analog_tone_set, 1000));
    state->rtl_ctx = NULL;
    free_test_runtime(opts, state);
    dsd_trunk_tuning_requests_reset();
    return rc;
}
#endif
