// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* ENGINE_NO_CARRIER_RESET cases: DMR voice holds and privacy forgets, typed and legacy scan steps, DMR returns. */

#include <dsd-neo/core/audio.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/channel_mode.h>
#include <dsd-neo/core/crc_provenance.h>
#include <dsd-neo/core/enc_lockout.h>
#include <dsd-neo/core/events.h>
#include <dsd-neo/core/file_io.h>
#include <dsd-neo/core/input_level.h>
#include <dsd-neo/core/key_set.h>
#include <dsd-neo/core/keyring.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/scan_profile.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/core/vocoder.h>
#include <dsd-neo/core/wav_journal.h>
#include <dsd-neo/crypto/dmr_keystream.h>
#include <dsd-neo/engine/channel_scan.h>
#include <dsd-neo/engine/frame_processing.h>
#include <dsd-neo/engine/scan_entry.h>
#include <dsd-neo/engine/trunk_scan.h>
#include <dsd-neo/engine/trunk_tuning.h>
#include <dsd-neo/io/rtl_stream_c.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/sockets.h>
#include <dsd-neo/protocol/dmr/dmr.h>
#include <dsd-neo/protocol/dmr/dmr_trunk_sm.h>
#include <dsd-neo/protocol/dmr/dmr_utils_api.h>
#include <dsd-neo/protocol/p25/p25_frequency.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/decode_mode.h>
#include <dsd-neo/runtime/rigctl_query_hooks.h>
#include <dsd-neo/runtime/scan_mode.h>
#include <dsd-neo/runtime/scan_options.h>
#include <dsd-neo/runtime/trunk_scan_hooks.h>
#include <dsd-neo/runtime/trunk_tuning_hooks.h>

#include <limits.h>
#include <math.h>
#include <mbelib-neo/mbelib.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "dmr_hytera.h"
#include "dmr_vcrypt.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "dsd-neo/io/rtl_stream_fwd.h"
#include "no_carrier_reset_fixture.h"
#include "test_support.h"

#if defined(USE_RADIO) && defined(DSD_NEO_TEST_RTL_WRAP)
#include <dsd-neo/engine/manual_tune.h>
#include <dsd-neo/io/control.h>
#include "../../src/app_control/services.h"
#include "scan_landing.h"
#include "scan_step_untyped.h"
#endif

#ifdef DSD_NEO_TEST_RTL_WRAP
#include <dsd-neo/core/channel_label.h>
#endif

#if defined(USE_RADIO) && defined(DSD_NEO_TEST_RTL_WRAP)
int
test_dmr_explicit_return_destination(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    opts->trunk_enable = opts->use_rigctl = 1;
    opts->audio_in_type = AUDIO_IN_NULL;
    opts->audio_out_type = 9;
    opts->setmod_bw = 0;
    state->trunk_cc_freq = 451000000L;
    state->p25_cc_freq = 450000000L;
    dmr_sm_ctx_t ctx;
    dmr_sm_init_ctx(&ctx, opts, state);
    dsd_trunk_tuning_requests_reset();
    dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){.return_to_cc_request = dsd_engine_return_to_cc_request});
    g_rigctl_setfreq_ok = 0;
    int rc = expect_true("dmr-return-failure",
                         dmr_sm_return_to_cc(&ctx, opts, state, 452000000L) == DSD_TRUNK_TUNE_RESULT_FAILED);
    rc |= expect_true("dmr-failed-return-keeps-aliases",
                      state->trunk_cc_freq == 451000000L && state->p25_cc_freq == 450000000L);
    g_rigctl_setfreq_ok = 1;
    rc |= expect_true("dmr-return-success",
                      dmr_sm_return_to_cc(&ctx, opts, state, 452000000L) == DSD_TRUNK_TUNE_RESULT_OK);
    rc |= expect_true("dmr-return-actual-frequency",
                      g_rigctl_setfreq_freq == 452000000L && state->trunk_cc_freq == 452000000L
                          && ctx.cc_probe_freq_hz == 452000000L && ctx.cc_rx_freq_hz == 452000000L && ctx.cc_acquiring);
    rc |= expect_true("dmr-return-clears-obsolete-alias", state->p25_cc_freq == 0);
    dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){0});
    dsd_trunk_tuning_requests_reset();
    g_rigctl_setfreq_ok = 0;
    free_test_runtime(opts, state);
    return rc;
}

int
test_trunk_cache_with_mode_metadata(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    dsd_trunk_tuning_requests_reset();
    opts->use_rigctl = 1;
    opts->audio_in_type = AUDIO_IN_WAV;
    opts->trunk_enable = 1;
    opts->setmod_bw = 0;
    g_rigctl_setfreq_ok = 1;
    g_rigctl_setfreq_calls = 0;
    rc |= expect_true("trunk cache mode metadata", dsd_channel_mode_set(state, 0, DSD_SCAN_MODE_DMR) == 0);
    for (int i = 0; i < 2; i++) {
        opts->trunk_is_tuned = 1;
        state->trunk_cc_freq = 941012500;
        state->p25_cc_freq = 0;
        state->lastsynctype = DSD_SYNC_DMR_BS_DATA_POS;
        state->last_vc_sync_time = 0;
        noCarrier(opts, state);
    }
    rc |= expect_true("mode metadata preserves redundant return suppression", g_rigctl_setfreq_calls == 1);
    /* Issue #589: a rigctl reconnect ends the suppression; the new connection's peer was sent nothing. */
    dsd_engine_rigctl_tune_cache_forget();
    opts->trunk_is_tuned = 1;
    state->trunk_cc_freq = 941012500;
    state->p25_cc_freq = 0;
    state->lastsynctype = DSD_SYNC_DMR_BS_DATA_POS;
    state->last_vc_sync_time = 0;
    noCarrier(opts, state);
    rc |= expect_true("return after a rigctl reconnect is sent again",
                      g_rigctl_setfreq_calls == 2 && g_rigctl_setfreq_freq == 941012500);
    /* The control-channel return the peer accepted is the frequency last sent (issue #671). */
    rc |= expect_true("legacy rigctl return notes the frequency sent", opts->rigctl_sent_freq_hz == 941012500U);
    g_rigctl_setfreq_ok = 0;
    free_test_runtime(opts, state);
    return rc;
}

/* An NXDN call's hangtime return on rigctl goes through the direct return, which skips a SetFreq to the frequency it
   last sent. A grant tunes the radio away through the trunk tuning hooks, which never write that cache: the next
   return to the same control channel must still be sent, or the radio stays on the voice channel while the decoder
   believes it is back. With no tune in between, a repeat stays suppressed. */
int
test_direct_return_after_hook_tune(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    dsd_trunk_tuning_requests_reset();
    opts->use_rigctl = 1;
    opts->audio_in_type = AUDIO_IN_WAV;
    opts->trunk_enable = 1;
    opts->setmod_bw = 0;
    opts->frame_nxdn48 = 1;
    opts->frame_p25p1 = opts->frame_p25p2 = opts->frame_dmr = 0;
    g_rigctl_setfreq_ok = 1;
    g_rigctl_setfreq_calls = 0;
    const long cc = 942037500L; // a frequency no other case uses: engine.c caches the last rigctl tune across cases
    for (int call = 0; call < 3; call++) {
        if (call == 2) {
            // A grant to the voice channel, through the hooks (here a completed request; no SetFreq of the legacy leg).
            const uint64_t grant = dsd_trunk_tuning_request_begin();
            dsd_trunk_tuning_request_mark_ready(grant);
            dsd_trunk_tuning_request_publish(grant, DSD_TRUNK_TUNE_RESULT_OK);
        }
        opts->trunk_is_tuned = 1;
        state->trunk_cc_freq = cc;
        state->p25_cc_freq = cc;
        state->lastsynctype = DSD_SYNC_NXDN_POS;
        state->last_vc_sync_time = 0;
        noCarrier(opts, state);
    }
    rc |= expect_true("a return after a hook tune is sent again",
                      g_rigctl_setfreq_calls == 2 && g_rigctl_setfreq_freq == cc);
    g_rigctl_setfreq_ok = 0;
    free_test_runtime(opts, state);
    return rc;
}

/* The direct control-channel return is a retune like one through the trunk tuning hooks: it forgets the sync join
   histories, and with them the frame sync's history carried from its last no-sync exit, which is the voice channel's.
   noCarrier runs inside the frame sync's no-sync hooks, before the exit keeps its history, and its raw rigctl tune
   moves no carrier count, carries no tag and flushes no stream, so nothing else would tell the next call that the
   carrier changed. A pass with no return forgets nothing: the carried history survives noCarrier. */
int
test_direct_return_forgets_the_carried_history(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    dsd_trunk_tuning_requests_reset();
    opts->use_rigctl = 1;
    opts->audio_in_type = AUDIO_IN_WAV;
    opts->setmod_bw = 0;
    opts->frame_nxdn48 = 1;
    opts->frame_p25p1 = opts->frame_p25p2 = opts->frame_dmr = 0;
    g_rigctl_setfreq_ok = 1;
    const long cc = 942062500L; // a frequency no other case uses: engine.c caches the last rigctl tune across cases

    /* Trunking off: no return, nothing forgotten. */
    opts->trunk_enable = 0;
    state->frame_sync_carry.valid = 1U;
    uint32_t drops = state->frame_sync_carry.drops;
    state->lastsynctype = DSD_SYNC_NXDN_POS;
    noCarrier(opts, state);
    rc |= expect_true("no return keeps the carried history",
                      state->frame_sync_carry.valid == 1U && state->frame_sync_carry.drops == drops);

    /* An NXDN hangtime return on rigctl: the direct return tunes, and the carried history goes. */
    opts->trunk_enable = 1;
    g_rigctl_setfreq_calls = 0;
    opts->trunk_is_tuned = 1;
    state->trunk_cc_freq = cc;
    state->p25_cc_freq = cc;
    state->lastsynctype = DSD_SYNC_NXDN_POS;
    state->last_vc_sync_time = 0;
    state->frame_sync_carry.valid = 1U;
    drops = state->frame_sync_carry.drops;
    noCarrier(opts, state);
    rc |= expect_true("the direct return tuned", g_rigctl_setfreq_calls == 1 && g_rigctl_setfreq_freq == cc);
    rc |= expect_true("the direct return forgets the carried history",
                      state->frame_sync_carry.valid == 0U && state->frame_sync_carry.drops != drops);
    g_rigctl_setfreq_ok = 0;
    free_test_runtime(opts, state);
    return rc;
}

/* --- Issue #809 B4: the trunked departures close the per-call recordings no call owns. --- */

/* Per-call recording (-P) into a temp folder, with the recording journal there to read what was published. */
typedef struct {
    char dir[DSD_TEST_PATH_MAX];
    char journal[DSD_TEST_PATH_MAX];
} recording_rig;

static int
recording_rig_open(dsd_opts* opts, recording_rig* r, const char* prefix) {
    DSD_MEMSET(r, 0, sizeof(*r));
    if (!dsd_test_mkdtemp(r->dir, sizeof r->dir, prefix)
        || dsd_test_path_join(r->journal, sizeof r->journal, r->dir, "calls.jsonl") != 0
        || dsd_wav_journal_open(r->journal) != 0) {
        DSD_FPRINTF(stderr, "recording rig %s failed\n", prefix);
        return 1;
    }
    DSD_SNPRINTF(opts->wav_out_dir, sizeof opts->wav_out_dir, "%s", r->dir);
    opts->dmr_stereo_wav = 1;
    opts->wav_out_f = open_wav_file(opts->wav_out_dir, opts->wav_out_file, sizeof opts->wav_out_file, 8000, 0);
    opts->wav_out_fR = open_wav_file(opts->wav_out_dir, opts->wav_out_fileR, sizeof opts->wav_out_fileR, 8000, 0);
    return opts->wav_out_f != NULL && opts->wav_out_fR != NULL ? 0 : 1;
}

static int
recording_rig_remove_cb(const char* name, void* user) {
    char path[DSD_TEST_PATH_MAX * 2];
    if (dsd_test_path_join(path, sizeof path, (const char*)user, name) == 0) {
        (void)remove(path);
    }
    return 0;
}

static void
recording_rig_close(dsd_opts* opts, recording_rig* r) {
    opts->wav_out_f = close_wav_file(opts->wav_out_f);
    opts->wav_out_fR = close_wav_file(opts->wav_out_fR);
    dsd_wav_journal_close();
    (void)dsd_dir_list(r->dir, recording_rig_remove_cb, r->dir);
    (void)dsd_test_rmdir(r->dir);
}

/* @p frames of decoded voice (20 ms each) into slot @p slot's per-call file. */
static void
recording_rig_frames(dsd_opts* opts, dsd_state* state, int slot, int frames) {
    for (int f = 0; f < frames; f++) {
        for (int i = 0; i < 160; i++) {
            state->audio_out_temp_buf[i] = (float)((i % 32) * 512 - 8192);
        }
        dsd_write_mono_voice_to_slot_wav(opts, state, slot);
    }
}

/* The recordings the journal says were published from slot @p slot, and the last one's duration_ms in @p last_ms. */
static int
recording_rig_published(const recording_rig* r, int slot, long long* last_ms) {
    FILE* f = dsd_fopen_existing_regular_file(r->journal, "rb");
    if (!f) {
        return 0;
    }
    char slot_key[32];
    DSD_SNPRINTF(slot_key, sizeof slot_key, "\"slot\":%d,", slot);
    int n = 0;
    char line[4096];
    while (fgets(line, sizeof line, f) != NULL) {
        const char* ms = strstr(line, "\"duration_ms\":");
        if (strstr(line, "\"type\":\"publish\"") == NULL || strstr(line, slot_key) == NULL || ms == NULL) {
            continue;
        }
        n++;
        ms += strlen("\"duration_ms\":");
        char* end = NULL;
        const long long value = strtoll(ms, &end, 10);
        if (last_ms != NULL) {
            *last_ms = (end != ms && *end == ',') ? value : -1;
        }
    }
    fclose(f);
    return n;
}

/* The direct control-channel return (rigctl, no helper) leaves the voice channel: audio its slot file holds with no
   call closes as its own recording there, so the control channel's never joins it. A pass that returns nowhere leaves
   it open. */
int
test_direct_cc_return_closes_an_orphaned_recording(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    recording_rig rec;
    int rc = recording_rig_open(opts, &rec, "dsdneo_b4_direct_return");
    dsd_trunk_tuning_requests_reset();
    opts->use_rigctl = 1;
    opts->audio_in_type = AUDIO_IN_WAV;
    opts->setmod_bw = 0;
    opts->frame_nxdn48 = 1;
    opts->frame_p25p1 = opts->frame_p25p2 = opts->frame_dmr = 0;
    g_rigctl_setfreq_ok = 1;
    const long cc = 942087500L; // a frequency no other case uses: engine.c caches the last rigctl tune across cases

    opts->trunk_enable = 0;
    state->lastsynctype = DSD_SYNC_NXDN_POS;
    recording_rig_frames(opts, state, 0, 5);
    noCarrier(opts, state);
    rc |= expect_true("a pass with no return keeps the audio open", recording_rig_published(&rec, 0, NULL) == 0);

    opts->trunk_enable = 1;
    g_rigctl_setfreq_calls = 0;
    opts->trunk_is_tuned = 1;
    state->trunk_cc_freq = cc;
    state->p25_cc_freq = cc;
    state->lastsynctype = DSD_SYNC_NXDN_POS;
    state->last_vc_sync_time = 0;
    recording_rig_frames(opts, state, 0, 5);
    noCarrier(opts, state);
    rc |= expect_true("the direct return tuned", g_rigctl_setfreq_calls == 1 && g_rigctl_setfreq_freq == cc);
    long long ms = -9;
    rc |= expect_true("the voice channel's audio closed at the return",
                      recording_rig_published(&rec, 0, &ms) == 1 && ms == 200);
    rc |= expect_true("and the slot file reopened",
                      opts->wav_out_f != NULL && dsd_wav_segment_frames(opts->wav_out_f) == 0);
    g_rigctl_setfreq_ok = 0;
    recording_rig_close(opts, &rec);
    free_test_runtime(opts, state);
    return rc;
}

/* The return through the trunk tuning hooks (dsd_engine_return_to_cc_request()) closes what the voice channel left with
   no call, once the tuner took the return; a refused return moved nothing and closes nothing. So does a control-channel
   tune of a protocol's own. */
int
test_trunk_cc_return_closes_an_orphaned_recording(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    recording_rig rec;
    int rc = recording_rig_open(opts, &rec, "dsdneo_b4_trunk_return");
    dsd_trunk_tuning_requests_reset();
    opts->trunk_enable = opts->use_rigctl = 1;
    opts->audio_in_type = AUDIO_IN_NULL;
    opts->setmod_bw = 0;
    state->trunk_cc_freq = 942162500L; // a frequency no other case uses
    opts->trunk_is_tuned = 1;
    recording_rig_frames(opts, state, 1, 4);

    g_rigctl_setfreq_ok = 0;
    rc |= expect_true("a refused return",
                      dsd_engine_return_to_cc_request(opts, state, 0U) == DSD_TRUNK_TUNE_RESULT_FAILED);
    rc |= expect_true("closes nothing", recording_rig_published(&rec, 1, NULL) == 0);
    g_rigctl_setfreq_ok = 1;
    rc |= expect_true("the return", dsd_engine_return_to_cc_request(opts, state, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    long long ms = -9;
    rc |= expect_true("closes slot 2's audio", recording_rig_published(&rec, 1, &ms) == 1 && ms == 80);
    rc |= expect_true("and leaves the empty slot 1 file", recording_rig_published(&rec, 0, NULL) == 0);
    /* A control-channel tune of its own (a hunt's probe, a settle, a protocol's return) leaves its carrier too. */
    recording_rig_frames(opts, state, 1, 2);
    rc |= expect_true("a hunt's probe",
                      dsd_engine_trunk_tune_to_cc_request(opts, state, 942212500L, 0, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    rc |= expect_true("closes what the carrier left", recording_rig_published(&rec, 1, &ms) == 2 && ms == 40);
    g_rigctl_setfreq_ok = 0;
    recording_rig_close(opts, &rec);
    free_test_runtime(opts, state);
    return rc;
}

/* A trunk follow to a voice channel closes only audio no call owns: the call active on the other slot keeps its
   recording, which its own end publishes whole. A grant on the carrier the receiver is on closes nothing. */
int
test_trunk_follow_closes_only_orphaned_recordings(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    recording_rig rec;
    int rc = recording_rig_open(opts, &rec, "dsdneo_b4_follow");
    dsd_trunk_tuning_requests_reset();
    opts->trunk_enable = opts->use_rigctl = 1;
    opts->audio_in_type = AUDIO_IN_NULL;
    opts->setmod_bw = 0;
    const dsd_call_observation call = {.protocol = DSD_SYNC_P25P1_POS,
                                       .slot = 0U,
                                       .kind = DSD_CALL_KIND_GROUP_VOICE,
                                       .ota_target_id = 300U,
                                       .policy_target_id = 300U,
                                       .ota_source_id = 30U};
    (void)dsd_call_state_observe(state, &call, DSD_CALL_BOUNDARY_BEGIN);
    dsd_event_sync_slot(opts, state, 0U);
    recording_rig_frames(opts, state, 0, 5);
    recording_rig_frames(opts, state, 1, 3);
    const long vc = 942187500L; // a frequency no other case uses

    g_rigctl_setfreq_ok = 0;
    rc |= expect_true("a refused follow",
                      dsd_engine_trunk_tune_to_freq_request(opts, state, vc, 0, 0U) == DSD_TRUNK_TUNE_RESULT_FAILED);
    rc |= expect_true("closes nothing", recording_rig_published(&rec, 1, NULL) == 0);
    g_rigctl_setfreq_ok = 1;
    rc |= expect_true("the follow",
                      dsd_engine_trunk_tune_to_freq_request(opts, state, vc, 0, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    long long ms = -9;
    rc |= expect_true("closes slot 2's audio", recording_rig_published(&rec, 1, &ms) == 1 && ms == 60);
    rc |= expect_true("not the active call's", recording_rig_published(&rec, 0, NULL) == 0);
    /* A grant on the carrier the receiver is on (a DMR composite control channel's) moves nothing. */
    recording_rig_frames(opts, state, 1, 2);
    rc |= expect_true("a grant on the same carrier",
                      dsd_engine_trunk_tune_to_freq_request(opts, state, vc, 0, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    rc |= expect_true("closes nothing", recording_rig_published(&rec, 1, NULL) == 1);
    recording_rig_frames(opts, state, 0, 5);
    (void)dsd_call_state_end_ex(state, 0U, 0.0, DSD_CALL_END_EXPLICIT);
    dsd_event_sync_slot(opts, state, 0U);
    rc |= expect_true("whose end publishes it whole", recording_rig_published(&rec, 0, &ms) == 1 && ms == 200);
    g_rigctl_setfreq_ok = 0;
    recording_rig_close(opts, &rec);
    free_test_runtime(opts, state);
    return rc;
}

/* An RTL trunk tune is left to the stream it retunes (issue #834): its flush starts the next symbol timeline when the
   decoder reads past it, so the engine moves no epoch at the tune, as before rigctl's confirmed retunes moved one. */
int
test_rtl_trunk_tune_leaves_the_timeline_to_the_stream(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    reset_rtl_profile_fakes();
    dsd_trunk_tuning_requests_reset();
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->trunk_enable = 1;
    opts->use_rigctl = 0;
    state->rtl_ctx = (RtlSdrContext*)state;
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    const uint32_t epoch = state->symbol_clock_epoch;
    int rc = expect_true("an RTL grant", dsd_engine_trunk_tune_to_freq_request(opts, state, 943237500L, 0, 0U)
                                             == DSD_TRUNK_TUNE_RESULT_OK);
    rc |= expect_true("an RTL hop", dsd_engine_trunk_tune_to_freq_request(opts, state, 943262500L, 0, 0U)
                                        == DSD_TRUNK_TUNE_RESULT_OK);
    rc |= expect_true("moves no epoch in the engine: the stream's flush does", state->symbol_clock_epoch == epoch);
    state->rtl_ctx = NULL;
    free_test_runtime(opts, state);
    return rc;
}

/* A typed scanner step whose rigctl leg moved the radio before its RTL leg failed: the row did not land, but the
   receiver left the carrier, so it is a carrier boundary (the carrier count moves, the sync histories and the frame
   sync's carried history are forgotten). A step whose rigctl leg itself failed moved nothing: no boundary. */
int
test_typed_scan_partial_move_is_a_carrier_boundary(void) {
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
    state->lcn_freq_count = 2;
    state->trunk_lcn_freq[0] = 941025000;
    state->trunk_lcn_freq[1] = 941037500;
    rc |= expect_true("typed row 0", dsd_channel_mode_set(state, 0, DSD_SCAN_MODE_NXDN48) == 0);
    rc |= expect_true("typed row 1", dsd_channel_mode_set(state, 1, DSD_SCAN_MODE_NXDN48) == 0);
    state->last_cc_sync_time = time(NULL);
    noCarrier(opts, state);
    state->last_cc_sync_time -= 11;
    noCarrier(opts, state);
    rc |= expect_true("first row committed", state->lcn_freq_roll == 1 && state->scan_row_index == 0);

    opts->use_rigctl = 1;
    opts->setmod_bw = 0;
    g_rtl_tune_result = RTL_STREAM_TUNE_FAILED;

    /* The rigctl leg fails first: nothing moved, no boundary. */
    g_rigctl_setfreq_ok = 0;
    uint32_t carrier_seq = state->carrier_seq;
    state->frame_sync_carry.valid = 1U;
    uint32_t drops = state->frame_sync_carry.drops;
    state->last_cc_sync_time -= 11;
    noCarrier(opts, state);
    rc |= expect_true("a failed rigctl leg is no boundary", state->carrier_seq == carrier_seq
                                                                && state->frame_sync_carry.valid == 1U
                                                                && state->frame_sync_carry.drops == drops);

    /* The rigctl leg moves, the RTL leg fails: a boundary. */
    g_rigctl_setfreq_ok = 1;
    carrier_seq = state->carrier_seq;
    state->frame_sync_carry.valid = 1U;
    drops = state->frame_sync_carry.drops;
    state->last_cc_sync_time -= 11;
    noCarrier(opts, state);
    rc |= expect_true("the partial move left the row unlanded", state->scan_row_index == 0);
    rc |= expect_true("a partial move is a carrier boundary", state->carrier_seq != carrier_seq);
    rc |= expect_true("a partial move forgets the carried history",
                      state->frame_sync_carry.valid == 0U && state->frame_sync_carry.drops != drops);

    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    g_rigctl_setfreq_ok = 0;
    dsd_engine_channel_scan_leave(opts, state);
    state->rtl_ctx = NULL;
    free_test_runtime(opts, state);
    dsd_trunk_tuning_requests_reset();
    return rc;
}

/* A P25 grant resolves @p channel of IDEN 1 (851 MHz base, 12.5 kHz spacing), not seen before, the way a control
   channel monitored on a -Y row learns one: through process_channel_to_freq(), which records it in the sparse channel
   map and moves trunk_chan_map_seq. Returns the frequency resolved. */
static long int
learn_p25_channel(const dsd_opts* opts, dsd_state* state, int channel) {
    state->p25_iden_fdma[1].populated = 1;
    state->p25_iden_fdma[1].base_freq = 851000000L / 5L;
    state->p25_iden_fdma[1].chan_spac = 100;
    state->p25_iden_fdma[1].chan_type = 1;
    return process_channel_to_freq(opts, state, 0x1000 | channel);
}

/* Starts a typed scanner step whose RTL leg times out (PENDING), and returns its request. The carrier count and the
   frame sync's carried history are read after the start, so a case sees only what the completion does. */
static uint64_t
start_pending_typed_step(dsd_opts* opts, dsd_state* state, uint32_t* carrier_seq, uint32_t* drops) {
    g_rtl_tune_result = RTL_STREAM_TUNE_TIMEOUT;
    state->last_cc_sync_time -= 11;
    noCarrier(opts, state);
    const uint64_t request = dsd_trunk_tuning_pending_request();
    *carrier_seq = state->carrier_seq;
    state->frame_sync_carry.valid = 1U;
    *drops = state->frame_sync_carry.drops;
    return dsd_engine_channel_scan_waiting(state) ? request : 0U;
}

/* A typed scanner step that moved the receiver and then ends unlanded later, when its request completes: the receiver
   is on another carrier all the same, so the completion is a carrier boundary. Three ways:
   - the rigctl leg moved and the RTL leg, which timed out (PENDING), completes FAILED;
   - the tune completes OK after its row went out of date (the list was replaced under it);
   - the tune completes OK, its row is restaged (a key change while it was outstanding), and the retry is abandoned
     because the row went out of date.
   An RTL-only tune that completes FAILED moved nothing: no boundary. */
int
test_typed_scan_async_move_is_a_carrier_boundary(void) {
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
    opts->setmod_bw = 0;
    state->rtl_ctx = (RtlSdrContext*)state;
    state->lcn_freq_count = 2;
    state->trunk_lcn_freq[0] = 941050000;
    state->trunk_lcn_freq[1] = 941062500;
    rc |= expect_true("async typed row 0", dsd_channel_mode_set(state, 0, DSD_SCAN_MODE_NXDN48) == 0);
    rc |= expect_true("async typed row 1", dsd_channel_mode_set(state, 1, DSD_SCAN_MODE_NXDN48) == 0);
    state->last_cc_sync_time = time(NULL);
    noCarrier(opts, state);
    state->last_cc_sync_time -= 11;
    noCarrier(opts, state);
    rc |= expect_true("async first row committed", state->lcn_freq_roll == 1 && state->scan_row_index == 0);

    uint32_t carrier_seq = 0U;
    uint32_t drops = 0U;

    /* RTL only, the RTL leg completes FAILED: nothing moved, no boundary. */
    uint64_t request = start_pending_typed_step(opts, state, &carrier_seq, &drops);
    rc |= expect_true("rtl-only step pending", request != 0U);
    dsd_trunk_tuning_request_publish(request, DSD_TRUNK_TUNE_RESULT_FAILED);
    (void)dsd_engine_channel_scan_pending(opts, state);
    rc |= expect_true("a failed rtl-only completion is no boundary", state->carrier_seq == carrier_seq
                                                                         && state->frame_sync_carry.valid == 1U
                                                                         && state->frame_sync_carry.drops == drops);
    rc |= expect_true("the failed rtl-only step left the row unlanded",
                      !dsd_engine_channel_scan_waiting(state) && state->scan_row_index == 0);

    /* The rigctl leg moves, the RTL leg times out and later completes FAILED: a boundary at the completion. */
    opts->use_rigctl = 1;
    g_rigctl_setfreq_ok = 1;
    g_rigctl_setfreq_calls = 0;
    request = start_pending_typed_step(opts, state, &carrier_seq, &drops);
    rc |= expect_true("partial step pending after the rigctl move", request != 0U && g_rigctl_setfreq_calls == 1);
    dsd_trunk_tuning_request_publish(request, DSD_TRUNK_TUNE_RESULT_FAILED);
    (void)dsd_engine_channel_scan_pending(opts, state);
    rc |= expect_true("the failed async partial move left the row unlanded",
                      !dsd_engine_channel_scan_waiting(state) && state->scan_row_index == 0);
    rc |= expect_true("a failed async partial move is a carrier boundary", state->carrier_seq != carrier_seq);
    rc |= expect_true("a failed async partial move forgets the carried history",
                      state->frame_sync_carry.valid == 0U && state->frame_sync_carry.drops != drops);
    opts->use_rigctl = 0;
    g_rigctl_setfreq_ok = 0;

    /* The tune completes OK after the list was replaced under it: the row does not land, the receiver moved. */
    request = start_pending_typed_step(opts, state, &carrier_seq, &drops);
    rc |= expect_true("out-of-date step pending", request != 0U);
    dsd_state_trunk_lcn_replace_begin(state);
    dsd_trunk_tuning_request_publish(request, DSD_TRUNK_TUNE_RESULT_OK);
    (void)dsd_engine_channel_scan_pending(opts, state);
    rc |= expect_true("the out-of-date completion left the row unlanded",
                      !dsd_engine_channel_scan_waiting(state) && state->scan_row_index == 0);
    rc |= expect_true("an out-of-date completion is a carrier boundary", state->carrier_seq != carrier_seq);
    rc |= expect_true("an out-of-date completion forgets the carried history",
                      state->frame_sync_carry.valid == 0U && state->frame_sync_carry.drops != drops);

    /* The tune completes OK, the row is restaged (a key change while it was outstanding), and the retry is abandoned
       when the list is replaced: the row does not land, the receiver moved. */
    request = start_pending_typed_step(opts, state, &carrier_seq, &drops);
    rc |= expect_true("restaged step pending", request != 0U);
    state->enc_lockout_key_epoch++;
    dsd_trunk_tuning_request_publish(request, DSD_TRUNK_TUNE_RESULT_OK);
    (void)dsd_engine_channel_scan_pending(opts, state);
    rc |= expect_true("the restaged row waits for its retry", dsd_engine_channel_scan_waiting(state)
                                                                  && dsd_trunk_tuning_pending_request() == 0U
                                                                  && state->scan_row_index == 0);
    carrier_seq = state->carrier_seq;
    state->frame_sync_carry.valid = 1U;
    drops = state->frame_sync_carry.drops;
    dsd_state_trunk_lcn_replace_begin(state);
    (void)dsd_engine_channel_scan_pending(opts, state);
    rc |= expect_true("the abandoned retry left the row unlanded",
                      !dsd_engine_channel_scan_waiting(state) && state->scan_row_index == 0);
    rc |= expect_true("an abandoned retry after a move is a carrier boundary", state->carrier_seq != carrier_seq);
    rc |= expect_true("an abandoned retry after a move forgets the carried history",
                      state->frame_sync_carry.valid == 0U && state->frame_sync_carry.drops != drops);

    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    dsd_engine_channel_scan_leave(opts, state);
    state->rtl_ctx = NULL;
    free_test_runtime(opts, state);
    dsd_trunk_tuning_requests_reset();
    return rc;
}

/* Issue #697 (typed lists): a channel learned over the air while a typed step's tune is pending moves the learned
   map, not the list. A late success still lands the row it tuned, the row on air is then that one, and a late failure
   still counts against its row: the cursor moves past it. */
int
test_typed_step_completes_across_a_learned_channel(void) {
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
    state->lcn_freq_count = 2;
    state->trunk_lcn_freq[0] = 941075000;
    state->trunk_lcn_freq[1] = 941087500;
    rc |= expect_true("learned typed row 0", dsd_channel_mode_set(state, 0, DSD_SCAN_MODE_NXDN48) == 0);
    rc |= expect_true("learned typed row 1", dsd_channel_mode_set(state, 1, DSD_SCAN_MODE_NXDN48) == 0);
    state->last_cc_sync_time = time(NULL);
    noCarrier(opts, state);
    state->last_cc_sync_time -= 11;
    noCarrier(opts, state);
    rc |= expect_true("learned typed first row committed", state->lcn_freq_roll == 1 && state->scan_row_index == 0);

    uint32_t carrier_seq = 0U;
    uint32_t drops = 0U;
    uint64_t request = start_pending_typed_step(opts, state, &carrier_seq, &drops);
    rc |= expect_true("learned typed step pending", request != 0U);
    const uint64_t list_rev = state->lcn_list_rev;
    rc |= expect_true("learned typed channel resolves", learn_p25_channel(opts, state, 5) == 851062500L);
    rc |= expect_true("learned typed list kept", state->lcn_list_rev == list_rev);
    dsd_trunk_tuning_request_publish(request, DSD_TRUNK_TUNE_RESULT_OK);
    (void)dsd_engine_channel_scan_pending(opts, state);
    rc |=
        expect_true("the typed row lands across a learned channel",
                    !dsd_engine_channel_scan_waiting(state) && state->scan_row_index == 1 && state->lcn_freq_roll == 2);
    rc |= expect_true("the row on air is the row landed", dsd_engine_channel_scan_on_air_row(state) == 1);

    const int staged_row = state->lcn_freq_roll % state->lcn_freq_count;
    request = start_pending_typed_step(opts, state, &carrier_seq, &drops);
    rc |= expect_true("learned typed second step pending", request != 0U);
    rc |= expect_true("learned typed second channel resolves", learn_p25_channel(opts, state, 6) == 851075000L);
    dsd_trunk_tuning_request_publish(request, DSD_TRUNK_TUNE_RESULT_FAILED);
    (void)dsd_engine_channel_scan_pending(opts, state);
    rc |= expect_true("a late refusal across a learned channel passes its row",
                      !dsd_engine_channel_scan_waiting(state) && state->lcn_freq_roll == staged_row + 1);

    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    dsd_engine_channel_scan_leave(opts, state);
    state->rtl_ctx = NULL;
    free_test_runtime(opts, state);
    dsd_trunk_tuning_requests_reset();
    return rc;
}

/* A scanner tune refused before any backend runs (a frequency past the tuner's uint32_t range) moved nothing, even
   right after a tune whose rigctl leg did move the radio: it must not report that earlier move as its own. */
int
test_refused_scan_tune_reports_no_stale_move(void) {
#if LONG_MAX > UINT32_MAX
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    dsd_trunk_tuning_requests_reset();
    opts->audio_in_type = AUDIO_IN_WAV;
    opts->scanner_mode = 1;
    mark_scan_list_imported(opts);
    opts->use_rigctl = 1;
    opts->setmod_bw = 0;
    g_rigctl_setfreq_ok = 1;
    rc |= expect_true("the rigctl scanner tune lands",
                      dsd_engine_scan_tune_to_freq(opts, state, 941075000L, state->samplesPerSymbol, 0, NULL)
                              == DSD_TRUNK_TUNE_RESULT_OK
                          && dsd_engine_scan_tune_moved() == 1);
    const long past_limit = (long)UINT32_MAX + 1L;
    rc |= expect_true("a tune past the tuner limit is refused",
                      dsd_engine_scan_tune_to_freq(opts, state, past_limit, state->samplesPerSymbol, 0, NULL)
                          == DSD_TRUNK_TUNE_RESULT_FAILED);
    rc |= expect_true("the refused tune reports no move", dsd_engine_scan_tune_moved() == 0);
    g_rigctl_setfreq_ok = 0;
    free_test_runtime(opts, state);
    dsd_trunk_tuning_requests_reset();
    return rc;
#else
    return 0;
#endif
}

/* An NXDN call's hangtime return on an RTL input tunes the stream directly: the tuner frequency the decoder reads
   moves to the control channel with it, or the next CAC would be attributed to the voice channel. */
int
test_direct_rtl_return_records_the_tuner_frequency(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    reset_rtl_profile_fakes();
    dsd_trunk_tuning_requests_reset();
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->trunk_enable = 1;
    opts->frame_nxdn48 = 1;
    opts->frame_p25p1 = opts->frame_p25p2 = opts->frame_dmr = 0;
    state->rtl_ctx = (RtlSdrContext*)state;
    opts->rtlsdr_center_freq = 942112500U; // the voice channel a grant followed
    opts->trunk_is_tuned = 1;
    state->trunk_cc_freq = 942137500L;
    state->p25_cc_freq = 942137500L;
    state->lastsynctype = DSD_SYNC_NXDN_POS;
    state->last_vc_sync_time = 0;
    noCarrier(opts, state);
    rc |= expect_true("the direct RTL return moved the stream", g_rtl_tune_calls == 1);
    rc |= expect_true("and the decoder's tuner frequency", opts->rtlsdr_center_freq == 942137500U);
    state->rtl_ctx = NULL;
    free_test_runtime(opts, state);
    return rc;
}

/* The no-carrier pass ends NXDN's followed call by sync loss (no TX_REL) and tells NXDN: the held call bound to it takes
   the end time at that boundary, so a reply within the hangtime is measured from the end, not from the last read. */
int
test_no_carrier_binds_nxdn_held_call_to_the_end(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    dsd_decode_clock_use_test(5000200ULL * 1000000ULL); // +0.2 s past a 5000 s origin
    const dsd_call_observation observation = {
        .protocol = DSD_SYNC_NXDN_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = 1100U,
        .policy_target_id = 1100U,
        .ota_source_id = 2100U,
    };
    int rc =
        expect_true("nxdn call on the air", dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN) == 1);
    dsd_call_snapshot call;
    rc |= expect_true("nxdn call snapshot", dsd_call_state_get(state, 0U, &call) > 0);
    state->nxdn_call.valid = 1U;
    state->nxdn_call.target = 1100U;
    state->nxdn_call.call_epoch = dsd_call_snapshot_transmission(&call);
    state->nxdn_call.call_seen_m = dsd_decode_now_mono_s(); // last read at +0.2 s
    dsd_decode_clock_use_test(5004000ULL * 1000000ULL);     // the carrier lost at +4 s
    noCarrier(opts, state);
    rc |= expect_true("the sync loss ended the call",
                      dsd_call_state_get(state, 0U, &call) > 0 && call.phase == DSD_CALL_PHASE_ENDED);
    rc |= expect_true("the held call is bound to the call's end",
                      fabs(state->nxdn_call.call_seen_m - call.ended_m) < 1e-6
                          && fabs(call.ended_m - dsd_decode_now_mono_s()) < 1e-6);
    dsd_decode_clock_use_system();
    free_test_runtime(opts, state);
    return rc;
}

/* The no-carrier pass clears the DMR payload crypto, and with it a PI held for the call a lost voice LC header would
   have opened: a sync loss leaves no verified pre-call crypto for whatever decodes next. */
int
test_no_carrier_drops_dmr_precall_pi(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    state->payload_algid = state->payload_algidR = 0x21;
    state->payload_keyid = state->payload_keyidR = 0x05;
    state->dmr_pi_precall_rx[0] = state->dmr_pi_precall_rx[1] = 3U;
    state->dmr_pi_precall_algid[0] = state->dmr_pi_precall_algid[1] = 0x21U;
    state->dmr_pi_precall_kid[0] = state->dmr_pi_precall_kid[1] = 0x05U;
    noCarrier(opts, state);
    int rc = expect_true("no carrier clears the DMR payload crypto",
                         state->payload_algid == 0 && state->payload_algidR == 0 && state->payload_keyid == 0);
    rc |= expect_true("no carrier drops the DMR pre-call PI crypto",
                      state->dmr_pi_precall_rx[0] == 0U && state->dmr_pi_precall_rx[1] == 0U
                          && state->dmr_pi_precall_algid[0] == 0U && state->dmr_pi_precall_kid[1] == 0U);
    free_test_runtime(opts, state);
    return rc;
}

/* A DMR rest channel left from before an operator move onto an NXDN system never replaces the NXDN control channel a
   CAC validated since; with no owner it still applies, as before. */
int
test_stale_dmr_rest_channel_under_nxdn_owner(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    const long nxdn_cc = 942062500L;
    const long dmr_rest = 942087500L;
    for (int owner_known = 1; owner_known >= 0; owner_known--) {
        dsd_trunk_tuning_requests_reset();
        opts->use_rigctl = 1;
        opts->audio_in_type = AUDIO_IN_WAV;
        opts->trunk_enable = 1;
        opts->setmod_bw = 0;
        opts->frame_nxdn48 = opts->frame_dmr = 1;
        opts->frame_p25p1 = opts->frame_p25p2 = 0;
        g_rigctl_setfreq_ok = 1;
        g_rigctl_setfreq_calls = 0;
        dsd_engine_rigctl_tune_cache_forget();
        state->trunk_recovery_protocol = owner_known ? DSD_TRUNK_RECOVERY_NXDN : DSD_TRUNK_RECOVERY_UNKNOWN;
        state->dmr_rest_channel = 7;
        state->trunk_chan_map[7] = dmr_rest;
        opts->trunk_is_tuned = 1;
        state->trunk_cc_freq = nxdn_cc;
        state->p25_cc_freq = nxdn_cc;
        state->lastsynctype = DSD_SYNC_NXDN_POS;
        state->last_vc_sync_time = 0;
        noCarrier(opts, state);
        const long want = owner_known ? nxdn_cc : dmr_rest;
        rc |= expect_true(owner_known ? "an NXDN owner returns to its own control channel"
                                      : "with no owner the DMR rest channel still applies",
                          g_rigctl_setfreq_calls == 1 && g_rigctl_setfreq_freq == want && state->trunk_cc_freq == want);
    }
    g_rigctl_setfreq_ok = 0;
    state->trunk_recovery_protocol = DSD_TRUNK_RECOVERY_UNKNOWN;
    free_test_runtime(opts, state);
    return rc;
}

int
test_typed_scan_tune_boundaries(void) {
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
    state->lcn_freq_count = 2;
    state->trunk_lcn_freq[0] = state->trunk_lcn_freq[1] = 941012500;
    rc |= expect_true("typed mode metadata", dsd_channel_mode_set(state, 0, DSD_SCAN_MODE_NXDN48) == 0);
    rc |= expect_true("typed P25 metadata", dsd_channel_mode_set(state, 1, DSD_SCAN_MODE_P25) == 0);
    state->last_cc_sync_time = time(NULL);
    noCarrier(opts, state);
    /* The session runs the default set, Auto, which decodes NXDN48 too: the row's mode is committed when the set
       becomes NXDN48 alone. */
    rc |= expect_true("typed startup waits for scheduled entry",
                      g_rtl_tune_calls == 0 && dsd_infer_decode_mode_preset_exact(opts) == DSDCFG_MODE_AUTO);
    state->last_cc_sync_time -= 11;
    noCarrier(opts, state);
    rc |= expect_true("typed automatic mode and profile commit",
                      dsd_infer_decode_mode_preset_exact(opts) == DSDCFG_MODE_NXDN48 && state->lcn_freq_roll == 1
                          && g_rtl_symbol_rate_hz == 2400 && g_rtl_symbol_levels == 4
                          && g_rtl_channel_profile == RTL_STREAM_CHANNEL_PROFILE_6K25);
    /* Issue #644: the row landed is confirmed on air; the other row on its frequency is not. */
    rc |= expect_true("typed landing confirms its row", dsd_engine_channel_scan_row_confirmed(state, 0)
                                                            && !dsd_engine_channel_scan_row_confirmed(state, 1));
    state->lcn_scan_hold = 1;
    state->last_cc_sync_time -= 11;
    noCarrier(opts, state);
    rc |= expect_true("typed hold prevents automatic entry", g_rtl_tune_calls == 1 && state->lcn_freq_roll == 1);
    state->lcn_scan_hold = 0;
    g_rtl_tune_result = RTL_STREAM_TUNE_TIMEOUT;
    const dsd_call_observation call = {.protocol = DSD_SYNC_NXDN_POS,
                                       .kind = DSD_CALL_KIND_GROUP_VOICE,
                                       .ota_target_id = 1201,
                                       .observed_m = dsd_decode_now_mono_s()};
    rc |= expect_true("seed outgoing typed call", dsd_call_state_observe(state, &call, DSD_CALL_BOUNDARY_BEGIN) == 1);
    noCarrier(opts, state);
    const uint64_t pending = dsd_trunk_tuning_pending_request();
    rc |= expect_true("typed timeout leaves outgoing mode", pending != 0 && opts->frame_nxdn48
                                                                && state->lcn_freq_roll == 1
                                                                && dsd_engine_channel_scan_pending(opts, state));
    /* Issue #667 D9: a tune still pending lands nothing, and its landing names the row. */
    rc |= expect_true("typed pending hop names no landing", dsd_engine_scan_landing_hz(opts, state) == 0U);
    rc |= expect_true("typed pending hop confirms no row", !dsd_engine_channel_scan_row_confirmed(state, 0)
                                                               && !dsd_engine_channel_scan_row_confirmed(state, 1));
    dsd_call_snapshot pending_call;
    rc |= expect_true("typed pending hop keeps outgoing call", dsd_call_state_get(state, 0, &pending_call) == 1);
    rc |= expect_true("typed pending hop avoids premature sync loss", pending_call.phase == DSD_CALL_PHASE_ACTIVE);
    apply_pending_profile(941012500);
    dsd_trunk_tuning_request_publish(pending, DSD_TRUNK_TUNE_RESULT_OK);
    rc |= expect_true("typed async completion commits",
                      !dsd_engine_channel_scan_pending(opts, state) && opts->frame_p25p1 && opts->frame_p25p2
                          && !opts->frame_dmr && state->lcn_freq_roll == 2 && g_rtl_symbol_rate_hz == 4800);
    rc |=
        expect_true("typed async completion names its landing", dsd_engine_scan_landing_hz(opts, state) == 941012500U);
    rc |=
        expect_true("typed async completion confirms its row", !dsd_engine_channel_scan_row_confirmed(state, 0)
                                                                   && dsd_engine_channel_scan_row_confirmed(state, 1));
    dsd_call_snapshot ended;
    rc |= expect_true("typed pending hop retains call", dsd_call_state_get(state, 0, &ended) == 1);
    rc |= expect_true("typed pending hop ends explicitly", ended.end_reason == DSD_CALL_END_EXPLICIT);
    opts->use_rigctl = 1;
    opts->setmod_bw = 0;
    g_rigctl_setfreq_ok = 1;
    g_rtl_tune_result = RTL_STREAM_TUNE_FAILED;
    state->last_cc_sync_time -= 11;
    noCarrier(opts, state);
    rc |= expect_true("typed dual-backend partial failure leaves row", state->lcn_freq_roll == 1 && opts->frame_p25p1);
    rc |= expect_true("typed partial failure confirms no row", !dsd_engine_channel_scan_row_confirmed(state, 0)
                                                                   && !dsd_engine_channel_scan_row_confirmed(state, 1));
    rc |= expect_true("typed partial failure closes frame gate",
                      !dsd_trunk_tuning_frame_is_dispatchable(dsd_trunk_tuning_generation(), 1));
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    noCarrier(opts, state);
    rc |= expect_true("typed recovery skips failed row", opts->frame_p25p1 && state->lcn_freq_roll == 2);
    rc |= expect_true("typed recovery reopens frame gate",
                      dsd_trunk_tuning_frame_is_dispatchable(dsd_trunk_tuning_generation(), 1));
    g_rigctl_setfreq_ok = 0;
    dsd_engine_channel_scan_leave(opts, state);
    state->rtl_ctx = NULL;
    free_test_runtime(opts, state);
    dsd_trunk_tuning_requests_reset();
    return rc;
}

/* Issue #526: a typed -Y map mixing nfm and digital rows, through the real noCarrier() step and
 * the real scanner tune. Each nfm row queues the analog monitor at its own width (the configured
 * one when the row sets none) with no symbol profile; the digital row after it puts the front end
 * back on the digital family, on an analog session as on a digital one (issue #1195). A width the front
 * end refuses skips the row without tuning, and a failed hop off an nfm row never applies a symbol
 * profile over the monitor that is still running. */
int
test_typed_scan_nfm_rows_switch_family(int configured_analog) {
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
    if (configured_analog) {
        rc |= expect_true("analog session",
                          dsd_apply_decode_mode_preset(DSDCFG_MODE_ANALOG, DSD_DECODE_PRESET_PROFILE_CLI, opts, state)
                              == 0);
        g_rtl_analog_family = 1;
    }
    opts->analog_nfm_bandwidth_hz = 20000;
    state->rtl_ctx = (RtlSdrContext*)state;
    state->lcn_freq_count = 4;
    const long freqs[] = {461000000L, 154430000L, 155475000L, 461100000L};
    for (int i = 0; i < 4; i++) {
        state->trunk_lcn_freq[i] = freqs[i] + (configured_analog ? 5000L : 0L);
    }
    rc |= expect_true("dmr row", dsd_channel_mode_set(state, 0, DSD_SCAN_MODE_DMR) == 0);
    rc |= expect_true("nfm row with a width", dsd_channel_mode_set(state, 1, DSD_SCAN_MODE_NFM) == 0);
    rc |= expect_true("nfm row", dsd_channel_mode_set(state, 2, DSD_SCAN_MODE_NFM) == 0);
    rc |= expect_true("second dmr row", dsd_channel_mode_set(state, 3, DSD_SCAN_MODE_DMR) == 0);
    dsd_scan_row_profile* profile = NULL;
    rc |= expect_true("row profile", dsd_scan_profile_ensure(&profile) == 0 && profile);
    if (profile) {
        profile->values.present = DSD_SCAN_OPT_BANDWIDTH;
        profile->values.channel_bw_hz = 12500;
        rc |= expect_true("row width", dsd_channel_profile_set(state, 1, profile) == 0);
    }

    /* Row 0, DMR: a digital session's front end is digital already, so nothing is attached. An analog
       session's leaves the monitor for the row, -t after the pass that finds the scan waiting for it. */
    if (configured_analog) {
        state->last_cc_sync_time = time(NULL) - 11;
        noCarrier(opts, state);
        rc |= expect_true("the scan's first pass starts the hangtime", g_rtl_tune_calls == 0);
    }
    state->last_cc_sync_time = time(NULL) - 11;
    noCarrier(opts, state);
    rc |= expect_true("dmr row committed", state->lcn_freq_roll == 1 && opts->frame_dmr && !opts->analog_only);
    rc |= expect_true("dmr row attaches the digital family off the monitor only",
                      g_analog_attach_calls == (configured_analog ? 1 : 0));
    rc |= expect_true("dmr row symbol profile", g_rtl_symbol_rate_hz == 4800 && g_rtl_analog_family == 0);

    /* Row 1, NFM with --nfm-bandwidth-hz 12500. */
    state->last_cc_sync_time -= 11;
    noCarrier(opts, state);
    rc |= expect_true("nfm row committed", state->lcn_freq_roll == 2 && opts->analog_only == 1 && !opts->frame_dmr
                                               && opts->analog_nfm_bandwidth_hz == 12500);
    rc |= expect_true("nfm row runs the monitor at its width",
                      g_rtl_analog_family == 1 && g_rtl_analog_width_hz == 12500
                          && g_rtl_tune_freq == (uint32_t)state->trunk_lcn_freq[1]);

    /* Row 2, NFM without a width: the configured one. */
    state->last_cc_sync_time -= 11;
    noCarrier(opts, state);
    rc |= expect_true("second nfm row", state->lcn_freq_roll == 3 && opts->analog_nfm_bandwidth_hz == 20000
                                            && g_rtl_analog_family == 1 && g_rtl_analog_width_hz == 20000);

    /* A failed hop off the nfm row leaves the monitor alone. */
    const int requests_before = g_request_demod_calls;
    g_rtl_tune_result = RTL_STREAM_TUNE_FAILED;
    state->last_cc_sync_time -= 11;
    noCarrier(opts, state);
    rc |= expect_true("failed hop off an nfm row applies no symbol profile",
                      g_request_demod_calls == requests_before && g_rtl_analog_family == 1 && !g_pending_active);
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;

    /* Row 3, DMR after NFM: back to the digital family. */
    state->lcn_freq_roll = 3;
    state->last_cc_sync_time -= 11;
    noCarrier(opts, state);
    rc |= expect_true("digital row after nfm", state->lcn_freq_roll == 4 && opts->frame_dmr && !opts->analog_only
                                                   && opts->analog_nfm_bandwidth_hz == 20000);
    rc |= expect_true("digital row family", g_rtl_analog_family == 0 && g_rtl_symbol_rate_hz == 4800);

    /* A width the front end refuses: the row is skipped without a tune. Only the retune profile queued for it is
       dropped: the profile the front end runs is not requested again, which on the digital family would re-apply the
       DMR row's symbol profile at every rotation past the refused row. */
    g_refuse_analog_profile = 1;
    const int tunes_before = g_rtl_tune_calls;
    const int demod_requests_before = g_request_demod_calls;
    state->lcn_freq_roll = 1;
    state->last_cc_sync_time -= 11;
    noCarrier(opts, state);
    rc |= expect_true("refused nfm row is not tuned", g_rtl_tune_calls == tunes_before && state->lcn_freq_roll == 2
                                                          && opts->frame_dmr && !opts->analog_only);
    rc |= expect_true("refused nfm row requests no demod profile",
                      g_request_demod_calls == demod_requests_before && !g_pending_active);
    g_refuse_analog_profile = 0;

    /* A width the published DSP rate cannot fit is refused before the stream is asked, the same way: the nfm row
       without a width of its own runs the configured 20 kHz, which a 16 kHz rate cannot filter. */
    g_rtl_request_rate_hz = 16000;
    state->lcn_freq_roll = 2;
    state->last_cc_sync_time -= 11;
    noCarrier(opts, state);
    rc |= expect_true("rate-refused nfm row is not tuned",
                      g_rtl_tune_calls == tunes_before && state->lcn_freq_roll == 3 && opts->frame_dmr);
    rc |= expect_true("rate-refused nfm row requests no demod profile",
                      g_request_demod_calls == demod_requests_before && !g_pending_active);
    g_rtl_request_rate_hz = 0;

    dsd_engine_channel_scan_leave(opts, state);
    rc |= expect_true("leave restores the configured session",
                      opts->analog_only == configured_analog && opts->analog_nfm_bandwidth_hz == 20000);
    state->rtl_ctx = NULL;
    free_test_runtime(opts, state);
    dsd_trunk_tuning_requests_reset();
    if (rc) {
        DSD_FPRINTF(stderr, "typed nfm rows on a%s session failed\n", configured_analog ? "n analog" : " digital");
    }
    return rc;
}

/* Issue #526: --trunk-scan through the real coordinator and tuning. An nfm-conventional target
 * runs the analog monitor; the trunked P25 target after it re-parks through the control-channel
 * tune, which must put the front end back on the digital family before its symbol profile, or the
 * P25 profile would land on the monitor output and decode nothing. */
int
test_trunk_scan_nfm_target_then_trunked_target(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    char path[DSD_TEST_PATH_MAX];
    const int fd = dsd_test_mkstemp(path, sizeof path, "nfm-trunk-scan-");
    if (fd < 0) {
        free_test_runtime(opts, state);
        return 1;
    }
    dsd_close(fd);
    FILE* fp = dsd_fopen_private(path, "w");
    int rc = expect_true("targets file", fp != NULL);
    if (fp) {
        DSD_FPRINTF(fp, "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes,options\n"
                        "fire,nfm-conventional,154430000,,250,250,,--nfm-bandwidth-hz 12500\n"
                        "county,p25-trunk,851012500,,250,,,\n");
        (void)fclose(fp);
    }
    reset_rtl_profile_fakes();
    g_rtl_symbol_rate_hz = 4800;
    g_rtl_cqpsk_enable = 0;
    dsd_trunk_tuning_requests_reset();
    dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){.tune_to_freq_request = dsd_engine_trunk_tune_to_freq_request,
                                                        .tune_to_cc_request = dsd_engine_trunk_tune_to_cc_request,
                                                        .return_to_cc_request = dsd_engine_return_to_cc_request});
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->trunk_scan_enabled = 1;
    state->rtl_ctx = (RtlSdrContext*)state;
    DSD_SNPRINTF(opts->trunk_scan_lists[0].path, sizeof opts->trunk_scan_lists[0].path, "%s", path);
    opts->trunk_scan_list_count = 1;
    char err[256] = {0};
    rc |= expect_true("nfm trunk scan init", dsd_engine_trunk_scan_init(opts, state, err, sizeof err) == 0);
    rc |= expect_true("nfm target runs the monitor at its width", opts->analog_only == 1 && g_rtl_analog_family == 1
                                                                      && g_rtl_analog_width_hz == 12500
                                                                      && g_rtl_tune_freq == 154430000U);
    rc |= expect_true("advance to the trunked target",
                      dsd_engine_trunk_scan_control(opts, state, DSD_TRUNK_SCAN_CONTROL_ADVANCE) == 0);
    rc |= expect_true("trunked target leaves the monitor for the digital family",
                      opts->analog_only == 0 && g_rtl_analog_family == 0 && g_rtl_tune_freq == 851012500U
                          && g_rtl_symbol_rate_hz == 4800);
    dsd_engine_trunk_scan_shutdown(opts, state);
    rc |= expect_true("shutdown restores the digital session", opts->analog_only == 0);
    dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){0});
    dsd_trunk_tuning_requests_reset();
    state->rtl_ctx = NULL;
    (void)remove(path);
    free_test_runtime(opts, state);
    return rc;
}

// The live-scanner loop runs dsd_engine_scan_visit_tick() immediately before every noCarrier()
// pass, so by the time the step predicate runs the row on air has always been reconciled with the
// anchor. These cases drive noCarrier() in isolation, so they stand in for that tick.

/* Issue #671 (B2): a manual tune moves the receiver without the legacy legs, so what they last sent no longer says where
   it is. The step skips a frequency it last sent, so after a frequency entry it must retune a row it had landed on
   before, or the radio stays on the entry while the scan names (and keys) that row. A list of two rows with the second
   avoided makes the step come back to the first. */
int
test_legacy_step_retunes_after_a_manual_tune(void) {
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
    state->trunk_lcn_freq[0] = 981012500;
    state->trunk_lcn_freq[1] = 982012500;
    state->lcn_freq_count = 2;
    state->lcn_freq_roll = 0;
    (void)dsd_state_trunk_lcn_avoid_set(state, 1U, 1);
    state->last_cc_sync_time = time(NULL) - 11;
    noCarrier(opts, state);
    rc |= expect_true("b2-rtl-step-lands-row-0",
                      g_rtl_tune_calls == 1 && g_rtl_tune_freq == 981012500U && state->lcn_freq_roll == 1);

    /* The frequency entry, as its command makes it: the tune, then the carrier boundary of a tune. */
    rc |= expect_true("b2-rtl-entry-tunes", io_control_set_freq(opts, state, 982012500U) == 0 && g_rtl_tune_calls == 2
                                                && g_rtl_tune_freq == 982012500U);
    dsd_engine_carrier_boundary(opts, state, DSD_CARRIER_BOUNDARY_TUNE, 0);

    state->last_cc_sync_time = time(NULL) - 11;
    noCarrier(opts, state);
    if (g_rtl_tune_calls != 3) {
        DSD_FPRINTF(stderr, "b2: the step back to row 0 made %d tunes (want 1), last to %u Hz\n", g_rtl_tune_calls - 2,
                    g_rtl_tune_freq);
    }
    rc |= expect_true("b2-rtl-step-back-retunes",
                      g_rtl_tune_calls == 3 && g_rtl_tune_freq == 981012500U && state->lcn_freq_roll == 1);
    rc |= expect_true("b2-rtl-step-back-caches-the-centre", opts->rtlsdr_center_freq == 981012500U);
    free_test_runtime(opts, state);

    /* The rigctl leg likewise, on PCM input: an accepted tune's boundary forgets the frequency it last sent. */
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    reset_rtl_profile_fakes();
    opts->scanner_mode = 1;
    mark_scan_list_imported(opts);
    opts->use_rigctl = 1;
    opts->rigctl_sockfd = DSD_INVALID_SOCKET;
    opts->setmod_bw = 0;
    opts->trunk_hangtime = 1;
    state->trunk_lcn_freq[0] = 983012500;
    state->trunk_lcn_freq[1] = 984012500;
    state->lcn_freq_count = 2;
    state->lcn_freq_roll = 0;
    (void)dsd_state_trunk_lcn_avoid_set(state, 1U, 1);
    g_rigctl_setfreq_ok = 1;
    g_rigctl_setfreq_calls = 0;
    state->last_cc_sync_time = time(NULL) - 11;
    noCarrier(opts, state);
    rc |= expect_true("b2-rigctl-step-lands-row-0", g_rigctl_setfreq_calls == 1 && g_rigctl_setfreq_freq == 983012500);
    dsd_engine_carrier_boundary(opts, state, DSD_CARRIER_BOUNDARY_TUNE, 0);
    state->last_cc_sync_time = time(NULL) - 11;
    noCarrier(opts, state);
    rc |= expect_true("b2-rigctl-step-back-retunes", g_rigctl_setfreq_calls == 2 && g_rigctl_setfreq_freq == 983012500);
    g_rigctl_setfreq_ok = 0;
    free_test_runtime(opts, state);
    return rc;
}

/* A key set on @p row of the list: rkey 9 = @p value. */
int
set_untyped_row_key(dsd_state* state, size_t row, unsigned long long value) {
    dsd_key_set ks;
    DSD_MEMSET(&ks, 0, sizeof(ks));
    ks.entries = (dsd_key_set_entry*)calloc(1U, sizeof(*ks.entries));
    if (ks.entries == NULL) {
        return -1;
    }
    ks.count = 1U;
    ks.present = 1;
    ks.keyloader = 1;
    ks.entries[0].index = 9U;
    ks.entries[0].value = value;
    ks.entries[0].loaded = 1U;
    if (dsd_state_trunk_lcn_keys_set(state, row, &ks) != 0) {
        dsd_key_set_free(&ks);
        return -1;
    }
    return 0;
}

/* An untyped list of two rows with a key set on row 0 (rkey 9 = 999), for the issue #671 B22 cases. */
int
setup_untyped_keyed_list(dsd_opts* opts, dsd_state* state, long int row0_hz, long int row1_hz) {
    reset_rtl_profile_fakes();
    dsd_trunk_tuning_requests_reset();
    dsd_engine_manual_tune_supersede(state);
    while (dsd_engine_manual_tune_poll(NULL, NULL) != DSD_MANUAL_TUNE_NONE) {} /* and the drops' reports with it */
    opts->scanner_mode = 1;
    mark_scan_list_imported(opts);
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->trunk_hangtime = 1;
    opts->rtlsdr_center_freq = 980012500U;
    state->rtl_ctx = (RtlSdrContext*)state;
    state->trunk_lcn_freq[0] = row0_hz;
    state->trunk_lcn_freq[1] = row1_hz;
    state->lcn_freq_count = 2;
    state->lcn_freq_roll = 0;
    return set_untyped_row_key(state, 0U, 999ULL);
}

/* A step whose RTL tune times out, left outstanding on the fake controller (g_retune_in_flight). Returns the deadline
   the step was due by. */
time_t
step_into_a_timed_out_tune(dsd_opts* opts, dsd_state* state) {
    g_rtl_timeout_outstanding = 1;
    g_rtl_tune_result = RTL_STREAM_TUNE_TIMEOUT;
    const time_t deadline = dsd_decode_time() - 11;
    state->last_cc_sync_time = deadline;
    noCarrier(opts, state);
    g_rtl_timeout_outstanding = 0;
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    return deadline;
}

/* Issue #671 (B22): the untyped step treated an RTL tune that timed out as a failure, though the controller can land
   it later, which left the receiver on the new row while the cursor, the label and the keys stayed on the old one. The
   row now waits for its tune: nothing commits while it is pending, and the landing commits it after the carrier
   boundary. A late failure abandons it as a failure in the wait does: the cached centre goes back where the receiver
   stayed, unannounced, and the cursor moves past the row the front end refused (issue #666: a retry of a row the
   tuner never takes held the scan on it for good), while the row heard and its keys stay. */
int
test_legacy_step_commits_a_timed_out_row_when_it_lands(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    if (setup_untyped_keyed_list(opts, state, 985012500, 986012500) != 0) {
        free_test_runtime(opts, state);
        return 1;
    }
    seed_rx_tone_publication(state, 1318);
    const uint32_t tone_generation = state->analog_rx.generation;
    const time_t pending_deadline = step_into_a_timed_out_tune(opts, state);
    rc |= expect_true("b22-timeout-tunes-row-0", g_rtl_tune_calls == 1 && g_rtl_tune_freq == 985012500U);
    rc |=
        expect_true("b22-timeout-leaves-a-tagged-request",
                    g_retune_in_flight.active && (g_retune_in_flight.request_id & RTL_STREAM_TUNE_ID_MANUAL_BIT) != 0U);
    /* Before the completion: the cursor, the keys and the deadline stay (the guarantees the timeout always kept). */
    rc |= expect_true("b22-pending-keeps-candidate", state->lcn_freq_roll == 0);
    rc |= expect_true("b22-pending-keeps-deadline", state->last_cc_sync_time == pending_deadline);
    rc |= expect_true("b22-pending-keeps-keys", state->rkey_array[9] == 0ULL && state->scan_keys_active_set == 0);
    rc |= expect_true("b22-pending-keeps-the-tone", !rx_tone_publication_cleared(state, tone_generation));
    rc |= expect_true("b22-pending-caches-the-target", opts->rtlsdr_center_freq == 985012500U);
    rc |= expect_true("b22-no-completion-yet",
                      dsd_engine_scan_untyped_poll(opts, state) == DSD_MANUAL_TUNE_NONE && state->lcn_freq_roll == 0);

    const uint32_t carrier_seq = state->carrier_seq;
    land_outstanding_tune(&g_retune_in_flight, DSD_TRUNK_TUNE_RESULT_OK);
    const int landed = dsd_engine_scan_untyped_poll(opts, state);
    if (landed != DSD_MANUAL_TUNE_LANDED || state->lcn_freq_roll != 1) {
        DSD_FPRINTF(stderr, "b22 landing: poll %d, roll %d, rkey %llu (want %d, 1, 999)\n", landed,
                    state->lcn_freq_roll, (unsigned long long)state->rkey_array[9], DSD_MANUAL_TUNE_LANDED);
    }
    rc |= expect_true("b22-landing-polls-landed", landed == DSD_MANUAL_TUNE_LANDED);
    rc |= expect_true("b22-landing-runs-the-boundary", state->carrier_seq != carrier_seq);
    rc |= expect_true("b22-landing-commits-the-row", state->lcn_freq_roll == 1);
    rc |= expect_true("b22-landing-installs-the-keys",
                      state->rkey_array[9] == 999ULL && state->scan_keys_active_set == 1);
    rc |= expect_true("b22-landing-clears-the-tone", rx_tone_publication_cleared(state, tone_generation));
    rc |= expect_true("b22-landing-restarts-the-clocks", state->last_cc_sync_time > pending_deadline);
    rc |= expect_true("b22-landing-keeps-the-centre", opts->rtlsdr_center_freq == 985012500U);
    rc |= expect_true("b22-landing-no-toast", state->ui_msg[0] == '\0');

    /* Row 1 times out next, and fails late where the receiver stayed on row 0. */
    (void)step_into_a_timed_out_tune(opts, state);
    rc |= expect_true("b22-second-timeout-tunes-row-1", g_rtl_tune_freq == 986012500U && state->lcn_freq_roll == 1);
    rc |= expect_true("b22-second-timeout-caches-the-target", opts->rtlsdr_center_freq == 986012500U);
    opts->scan_max_visit_ms = 2000; /* the windows a failure reopens are observable */
    state->last_cc_sync_time = pending_deadline;
    g_rtl_last_applied_hz = 985012500U;
    land_outstanding_tune(&g_retune_in_flight, DSD_TRUNK_TUNE_RESULT_FAILED);
    const int failed = dsd_engine_scan_untyped_poll(opts, state);
    rc |= expect_true("b22-late-failure-polls-failed", failed == DSD_MANUAL_TUNE_FAILED);
    rc |= expect_true("b22-late-failure-passes-the-row", state->lcn_freq_roll == 2);
    rc |= expect_true("b22-late-failure-keeps-the-row-heard", dsd_state_lcn_heard_row(state) == 0);
    rc |= expect_true("b22-late-failure-keeps-keys", state->rkey_array[9] == 999ULL);
    rc |= expect_true("b22-late-failure-reverts-the-centre", opts->rtlsdr_center_freq == 985012500U);
    rc |= expect_true("b22-late-failure-reopens-the-windows", state->last_cc_sync_time > pending_deadline);
    rc |= expect_true("b22-late-failure-no-toast", state->ui_msg[0] == '\0');
    opts->scan_max_visit_ms = 0;

    /* The cursor moved past row 1, so the next step goes on to row 0 (the wrap) rather than retry row 1. */
    state->last_cc_sync_time = time(NULL) - 11;
    const int calls = g_rtl_tune_calls;
    noCarrier(opts, state);
    rc |= expect_true("b22-next-step-passes-the-refused-row",
                      g_rtl_tune_calls == calls + 1 && g_rtl_tune_freq == 985012500U && state->lcn_freq_roll == 1);
    rc |= expect_true("b22-next-step-lands-row-0", dsd_state_lcn_heard_row(state) == 0 && state->rkey_array[9] == 999ULL
                                                       && state->scan_keys_active_set == 1);
    free_test_runtime(opts, state);
    return rc;
}

/* Replaces the -Y list with @p rows (a "channel,frequency_hz" CSV body) through the import every frontend runs
   (svc_import_channel_map()). Returns 0 once the list is adopted. */
int
import_scan_list(dsd_opts* opts, dsd_state* state, const char* rows) {
    char path[DSD_TEST_PATH_MAX];
    const int fd = dsd_test_mkstemp(path, sizeof path, "scan-list-import-");
    if (fd < 0) {
        return -1;
    }
    dsd_close(fd);
    FILE* fp = dsd_fopen_private(path, "w");
    if (fp == NULL) {
        (void)remove(path);
        return -1;
    }
    DSD_FPRINTF(fp, "channel,frequency_hz\n%s", rows);
    (void)fclose(fp);
    const int rc = svc_import_channel_map(opts, state, path);
    (void)remove(path);
    return rc;
}

/* The change test_legacy_step_landing_after_the_scan_changed_commits_nothing() makes while the step's tune is pending:
   a stop (variants 0 and 2), an import that replaces the list (1), or a wholesale replacement of the list in place (3).
   Returns non-zero when the change did not happen. */
static int
change_the_untyped_scan(dsd_opts* opts, dsd_state* state, int variant, const char* what) {
    if (variant == 1) {
        return expect_case(what, "the import replaces the list",
                           import_scan_list(opts, state, "1,987012500\n2,989012500\n") == 0
                               && state->lcn_freq_count == 2 && state->trunk_lcn_freq[1] == 989012500);
    }
    if (variant == 3) {
        /* Synthetic: no real path replaces the list while a -Y scan runs on (each leaves first); this pins the key. */
        const uint64_t list_rev = state->lcn_list_rev;
        dsd_state_trunk_lcn_replace_begin(state);
        return expect_case(what, "the list is another list", state->lcn_list_rev != list_rev);
    }
    (void)dsd_engine_channel_scan_leave(opts, state); /* `y` stops the scan; it starts again before the landing */
    return 0;
}

/* Issue #671 (N8): a row tune that timed out belongs to its scan. A stop of that scan (the leave every -Y stop runs,
   here followed by a restart before the landing) or a replaced list drops its row, so a late success commits nothing
   and only the frequency stands; a late failure only puts the cached centre back. A late success still moved the
   receiver, so the carrier boundary runs for the move, once: nothing decoded on the frequency left carries over. A
   replaced list is one the import adopts, which leaves the scan, and one a wholesale writer replaces while the scan
   runs on (dsd_state_trunk_lcn_replace_begin(), every replacement's first step): the list's revision says it is
   another list (issue #697), even with the same rows. */
int
test_legacy_step_landing_after_the_scan_changed_commits_nothing(void) {
    int rc = 0;
    for (int variant = 0; variant < 4; variant++) {
        dsd_opts* opts = NULL;
        dsd_state* state = NULL;
        if (init_test_runtime(&opts, &state) != 0) {
            return 1;
        }
        if (setup_untyped_keyed_list(opts, state, 987012500, 988012500) != 0) {
            free_test_runtime(opts, state);
            return 1;
        }
        static const char* const variant_names[] = {"stop", "import", "stop-fail", "replaced"};
        const char* what = variant_names[variant];
        (void)step_into_a_timed_out_tune(opts, state);
        rc |= expect_case(what, "the step times out on row 0",
                          g_retune_in_flight.active && g_rtl_tune_freq == 987012500U && state->lcn_freq_roll == 0);
        rc |= change_the_untyped_scan(opts, state, variant, what);
        const uint32_t carrier_seq = state->carrier_seq;
        const time_t deadline = state->last_cc_sync_time;
        g_rtl_last_applied_hz = 980012500U;
        land_outstanding_tune(&g_retune_in_flight,
                              variant == 2 ? DSD_TRUNK_TUNE_RESULT_FAILED : DSD_TRUNK_TUNE_RESULT_OK);
        const int polled = dsd_engine_scan_untyped_poll(opts, state);
        rc |= expect_case(what, "the completion is taken",
                          polled == (variant == 2 ? DSD_MANUAL_TUNE_FAILED : DSD_MANUAL_TUNE_LANDED));
        rc |=
            expect_case(what, "no row commits",
                        state->lcn_freq_roll == 0 && state->rkey_array[9] == 0ULL && state->scan_keys_active_set == 0);
        rc |= expect_case(what,
                          variant == 2 ? "no boundary runs where the receiver stayed" : "the move runs the boundary",
                          state->carrier_seq == carrier_seq + (variant == 2 ? 0U : 1U));
        rc |= expect_case(what, "the clocks stay", state->last_cc_sync_time == deadline);
        rc |= expect_case(what, "only the frequency stands",
                          opts->rtlsdr_center_freq == (variant == 2 ? 980012500U : 987012500U));
        free_test_runtime(opts, state);
    }
    return rc;
}

/* Issue #697: a channel learned over the air while an untyped step's tune is pending (here a P25 grant on the row left
   resolving one not seen before) moves the learned map, not the list. The landing still commits the row it tuned: row
   1's cursor, its keys and its name, not row 0's left behind for the whole visit. */
int
test_legacy_step_landing_after_a_learned_channel_commits_the_row(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    if (setup_untyped_keyed_list(opts, state, 989012500, 990012500) != 0 || set_untyped_row_key(state, 1U, 777ULL) != 0
        || dsd_state_trunk_lcn_name_set(state, 0U, "ALPHA") != 0
        || dsd_state_trunk_lcn_name_set(state, 1U, "BRAVO") != 0) {
        free_test_runtime(opts, state);
        return 1;
    }
    state->last_cc_sync_time = time(NULL) - 11;
    noCarrier(opts, state);
    rc |= expect_true("learned-row-0-lands", state->lcn_freq_roll == 1 && state->rkey_array[9] == 999ULL);
    (void)step_into_a_timed_out_tune(opts, state);
    rc |= expect_true("learned-row-1-pending",
                      g_retune_in_flight.active && g_rtl_tune_freq == 990012500U && state->lcn_freq_roll == 1);

    const uint64_t map_seq = state->trunk_chan_map_seq;
    const uint64_t list_rev = state->lcn_list_rev;
    rc |= expect_true("learned-channel-resolves", learn_p25_channel(opts, state, 5) == 851062500L);
    rc |= expect_true("learned-channel-moves-the-map-only",
                      state->trunk_chan_map_seq != map_seq && state->lcn_list_rev == list_rev);

    land_outstanding_tune(&g_retune_in_flight, DSD_TRUNK_TUNE_RESULT_OK);
    const int landed = dsd_engine_scan_untyped_poll(opts, state);
    if (landed != DSD_MANUAL_TUNE_LANDED || state->lcn_freq_roll != 2) {
        DSD_FPRINTF(stderr, "learned landing: poll %d, roll %d, rkey %llu (want %d, 2, 777)\n", landed,
                    state->lcn_freq_roll, (unsigned long long)state->rkey_array[9], DSD_MANUAL_TUNE_LANDED);
    }
    rc |= expect_true("learned-landing-polls-landed", landed == DSD_MANUAL_TUNE_LANDED);
    rc |= expect_true("learned-landing-commits-the-cursor",
                      state->lcn_freq_roll == 2 && dsd_state_lcn_heard_row(state) == 1);
    rc |= expect_true("learned-landing-installs-the-keys",
                      state->rkey_array[9] == 777ULL && state->scan_keys_active_set == 1);
    char label[DSD_CHANNEL_LABEL_SIZE];
    (void)dsd_channel_label_current(opts, state, label, sizeof label);
    if (strcmp(label, "BRAVO") != 0) {
        DSD_FPRINTF(stderr, "learned landing: label \"%s\" (want \"BRAVO\")\n", label);
        rc = 1;
    }
    free_test_runtime(opts, state);
    return rc;
}

/* Issue #671: an untyped step's RTL tune that fails in its wait puts the cached centre back where the receiver stayed,
   as a frequency entry's does: a target an earlier tune's timeout cached, which this request coalesced over, was never
   reached. */
int
test_legacy_step_failure_reconciles_the_cached_centre(void) {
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
    opts->rtlsdr_center_freq = 991012500U; /* an entry's timed-out target */
    g_rtl_last_applied_hz = 980012500U;
    g_rtl_tune_result = RTL_STREAM_TUNE_FAILED;
    state->last_cc_sync_time = time(NULL) - 11;
    noCarrier(opts, state);
    rc |= expect_true("step-failure-attempts", g_rtl_tune_calls == 1 && g_rtl_tune_freq == 989012500U);
    rc |= expect_true("step-failure-passes-the-row", state->lcn_freq_roll == 1);
    if (opts->rtlsdr_center_freq != 980012500U) {
        DSD_FPRINTF(stderr, "step failure: cached centre %u Hz (want 980012500 Hz)\n", opts->rtlsdr_center_freq);
    }
    rc |= expect_true("step-failure-reconciles-the-centre", opts->rtlsdr_center_freq == 980012500U);
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    free_test_runtime(opts, state);
    return rc;
}

/* The pieces a -Y resume takes from the step (issue #671): the next row (a resume skips placeholders, the timed step
   parks on them) and entering it, which commits only a row whose tune landed. */
int
test_untyped_find_and_enter_row(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    if (setup_untyped_keyed_list(opts, state, 992012500, 993012500) != 0) {
        free_test_runtime(opts, state);
        return 1;
    }
    state->trunk_lcn_freq[2] = 0;
    state->trunk_lcn_freq[3] = 994012500;
    state->lcn_freq_count = 4;
    (void)dsd_state_trunk_lcn_avoid_set(state, 1U, 1);
    rc |= expect_true("find-row-from-the-roll", dsd_engine_scan_untyped_find_row(state, 0, 0) == 0);
    rc |= expect_true("find-row-skips-avoided", dsd_engine_scan_untyped_find_row(state, 1, 0) == 2);
    rc |= expect_true("find-row-skips-placeholders", dsd_engine_scan_untyped_find_row(state, 1, 1) == 3);
    rc |= expect_true("find-row-wraps", dsd_engine_scan_untyped_find_row(state, 4, 1) == 0);
    (void)dsd_state_trunk_lcn_avoid_set(state, 0U, 1);
    (void)dsd_state_trunk_lcn_avoid_set(state, 3U, 1);
    rc |= expect_true("find-row-none-left", dsd_engine_scan_untyped_find_row(state, 0, 1) == -1);
    (void)dsd_state_trunk_lcn_avoid_set(state, 0U, 0);
    (void)dsd_state_trunk_lcn_avoid_set(state, 3U, 0);

    const double now = (double)time(NULL);
    g_rtl_tune_result = RTL_STREAM_TUNE_FAILED;
    rc |= expect_true("enter-row-failed",
                      dsd_engine_scan_untyped_enter_row(opts, state, 0, now) == DSD_UNTYPED_STEP_FAILED
                          && state->lcn_freq_roll == 0 && state->rkey_array[9] == 0ULL);
    /* Issue #667 D9: the landing each step confirms, and none for a failed, placeholder or pending one. */
    rc |= expect_true("enter-row-failed-names-no-landing", dsd_engine_scan_landing_hz(opts, state) == 0U);
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    uint32_t carrier_seq = state->carrier_seq;
    rc |= expect_true("enter-row-ok", dsd_engine_scan_untyped_enter_row(opts, state, 0, now) == DSD_UNTYPED_STEP_OK);
    rc |=
        expect_true("enter-row-ok-commits", state->lcn_freq_roll == 1 && state->rkey_array[9] == 999ULL
                                                && state->carrier_seq != carrier_seq && g_rtl_tune_freq == 992012500U);
    rc |= expect_true("enter-row-ok-names-its-landing", dsd_engine_scan_landing_hz(opts, state) == 992012500U);
    carrier_seq = state->carrier_seq;
    rc |= expect_true("enter-row-placeholder-parks",
                      dsd_engine_scan_untyped_enter_row(opts, state, 2, now) == DSD_UNTYPED_STEP_OK
                          && state->lcn_freq_roll == 3 && state->carrier_seq == carrier_seq
                          && state->rkey_array[9] == 999ULL);
    rc |= expect_true("enter-row-placeholder-names-no-landing", dsd_engine_scan_landing_hz(opts, state) == 0U);
    rc |=
        expect_true("enter-row-ok-again", dsd_engine_scan_untyped_enter_row(opts, state, 0, now) == DSD_UNTYPED_STEP_OK
                                              && dsd_engine_scan_landing_hz(opts, state) == 992012500U);
    state->lcn_freq_roll = 3;
    g_rtl_timeout_outstanding = 1;
    g_rtl_tune_result = RTL_STREAM_TUNE_TIMEOUT;
    rc |= expect_true("enter-row-pending",
                      dsd_engine_scan_untyped_enter_row(opts, state, 3, now) == DSD_UNTYPED_STEP_PENDING
                          && state->lcn_freq_roll == 3 && state->rkey_array[9] == 999ULL);
    rc |= expect_true("enter-row-pending-names-no-landing", dsd_engine_scan_landing_hz(opts, state) == 0U);
    g_rtl_timeout_outstanding = 0;
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    land_outstanding_tune(&g_retune_in_flight, DSD_TRUNK_TUNE_RESULT_OK);
    rc |= expect_true("enter-row-pending-lands", dsd_engine_scan_untyped_poll(opts, state) == DSD_MANUAL_TUNE_LANDED
                                                     && state->lcn_freq_roll == 4 && state->rkey_array[9] == 0ULL);
    rc |= expect_true("enter-row-pending-landing-names-its-row", dsd_engine_scan_landing_hz(opts, state) == 994012500U);
    free_test_runtime(opts, state);
    return rc;
}

/* Land untyped @p row of the running -Y list, as a step does, with every front end taking it at once. */
int
land_untyped_row(dsd_opts* opts, dsd_state* state, int row) {
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    return dsd_engine_scan_untyped_enter_row(opts, state, row, (double)time(NULL)) == DSD_UNTYPED_STEP_OK;
}

/* Which rows of a two-row list read as confirmed on air, as "01" (row 0 no, row 1 yes). */
int
confirmed_rows_are(const char* tag, const dsd_state* state, int row0, int row1) {
    const int got0 = dsd_engine_channel_scan_row_confirmed(state, 0);
    const int got1 = dsd_engine_channel_scan_row_confirmed(state, 1);
    if (got0 != row0 || got1 != row1) {
        DSD_FPRINTF(stderr, "%s: confirmed rows %d%d (want %d%d)\n", tag, got0, got1, row0, row1);
        return 1;
    }
    return 0;
}

/* Issue #743: the analog tap notes whether its input may pause beside the source the stream last started on
   (dsd_state::carrier_source_key) and asks again only when that moves. A config apply that moves an I/Q replay onto a
   live rtl_tcp radio restarts the stream there, and that start moves the key, so the tap's answer follows the switch
   (DSP_SYMBOL_REPLAY's stalled-stream case). */
int
test_stream_source_key_moves_off_a_replay(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    opts->audio_in_type = AUDIO_IN_RTL;
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "iqreplay:capture.iq.json");
    dsd_engine_note_stream_source(opts, state, 0);
    const uint64_t replay_key = state->carrier_source_key;
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "rtltcp:127.0.0.1:1234");
    DSD_SNPRINTF(opts->rtltcp_hostname, sizeof opts->rtltcp_hostname, "%s", "127.0.0.1");
    opts->rtltcp_portno = 1234;
    dsd_engine_note_stream_source(opts, state, 0);
    const int rc =
        expect_true("a live rtl_tcp start after a replay moves the source key",
                    replay_key != 0U && state->carrier_source_key != 0U && state->carrier_source_key != replay_key);
    free_test_runtime(opts, state);
    return rc;
}

/* The decoder's level reading and its warning's cooldown, as a dongle left them after a clipping warning. */
static void
seed_rf_level_warning(dsd_state* state) {
    DSD_MEMSET(&state->input_level, 0, sizeof state->input_level);
    state->input_level.source = DSD_INPUT_LEVEL_SOURCE_RTL_CU8;
    state->input_level.status = DSD_INPUT_LEVEL_CLIPPING;
    state->input_level.sample_count = 65536U;
    state->input_level_last_toast_time = dsd_decode_time();
    state->input_level_last_toast_status = DSD_INPUT_LEVEL_CLIPPING;
    state->input_level_last_toast_source = DSD_INPUT_LEVEL_SOURCE_RTL_CU8;
}

static int
rf_level_warning_kept(const dsd_state* state) {
    return state->input_level.source == DSD_INPUT_LEVEL_SOURCE_RTL_CU8 && state->input_level.sample_count == 65536U
           && state->input_level_last_toast_time != 0
           && state->input_level_last_toast_status == DSD_INPUT_LEVEL_CLIPPING;
}

static int
rf_level_warning_forgotten(const dsd_state* state) {
    return state->input_level.source == DSD_INPUT_LEVEL_SOURCE_UNKNOWN && state->input_level.sample_count == 0U
           && state->input_level_last_toast_time == 0 && state->input_level_last_toast_status == DSD_INPUT_LEVEL_UNKNOWN
           && state->input_level_last_toast_source == DSD_INPUT_LEVEL_SOURCE_UNKNOWN;
}

/* A stream that starts on another physical source (another dongle by index or serial) drops the level the decoder held
   and its warning's cooldown, which were the old dongle's: the new dongle's first clipping warning prints at once. A
   restart of the same dongle (a gain, PPM or mode change) keeps both, as does the first start of the run. */
int
test_stream_source_change_forgets_the_input_level(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    opts->audio_in_type = AUDIO_IN_RTL;
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "rtl");
    opts->rtl_dev_index = 0;
    opts->rtl_dev_serial[0] = '\0';
    seed_rf_level_warning(state);
    dsd_engine_note_stream_source(opts, state, 0);
    rc |= expect_true("the first start keeps the level", rf_level_warning_kept(state));
    dsd_engine_note_stream_source(opts, state, 0);
    rc |= expect_true("a restart of the same dongle keeps the level and its cooldown", rf_level_warning_kept(state));
    opts->rtl_dev_index = 1;
    dsd_engine_note_stream_source(opts, state, 0);
    rc |= expect_true("another dongle by index drops the level and its cooldown", rf_level_warning_forgotten(state));

    DSD_SNPRINTF(opts->rtl_dev_serial, sizeof opts->rtl_dev_serial, "%s", "TESTSN01");
    dsd_engine_note_stream_source(opts, state, 0);
    seed_rf_level_warning(state);
    dsd_engine_note_stream_source(opts, state, 0);
    rc |= expect_true("a restart of the dongle by serial keeps the level", rf_level_warning_kept(state));
    DSD_SNPRINTF(opts->rtl_dev_serial, sizeof opts->rtl_dev_serial, "%s", "TESTSN02");
    dsd_engine_note_stream_source(opts, state, 0);
    rc |= expect_true("another dongle by serial drops the level and its cooldown", rf_level_warning_forgotten(state));
    free_test_runtime(opts, state);
    return rc;
}

/* Issue #743: a raw I/Q stream that starts puts the receiver on its FREQ, or on none when its spec names none (never
   the 850 MHz default or a replay's centre), which every frontend and the protocols' frequency readers then read; its
   source key is its whole spec, so a restart of the same stream (spelled either way) is a stream gap on its carrier,
   and one with another FREQ, endpoint or rate is another source. A stream never reads as the place a pending tune was
   going (dsd_engine_stream_reopened_on()). */
int
test_iq_stream_start_sets_freq_and_source(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->rtlsdr_center_freq = 850000000U;
    opts->iq_replay_center_freq = 851012500U;
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "iqudp:127.0.0.1:7356:240000:cs16");
    dsd_engine_note_stream_source(opts, state, 0);
    rc |= expect_true("no FREQ: the receiver is on none",
                      opts->rtlsdr_center_freq == 0U && dsd_opts_tuned_freq_hz(opts) == 0U);
    const uint64_t no_freq_key = state->carrier_source_key;

    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "iqudp:127.0.0.1:7356:240000:cs16:851012500");
    uint32_t seq = state->carrier_seq;
    dsd_engine_note_stream_source(opts, state, 0);
    const uint64_t freq_key = state->carrier_source_key;
    rc |= expect_true("FREQ: the receiver is on it",
                      opts->rtlsdr_center_freq == 851012500U && dsd_opts_tuned_freq_hz(opts) == 851012500U);
    rc |= expect_true("another FREQ is another source", freq_key != no_freq_key && state->carrier_seq != seq);

    /* The same stream spelled another way restarts on its own source: a stream gap (B19), the key kept. */
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "iqudp:127.0.0.1:7356:240k:CS16:851.0125M");
    seq = state->carrier_seq;
    dsd_engine_note_stream_source(opts, state, 0);
    rc |= expect_true("the same stream restarted keeps its key",
                      state->carrier_source_key == freq_key && state->carrier_seq == seq + 1U);

    static const char* const k_others[] = {
        "iqudp:127.0.0.1:7357:240000:cs16:851012500", "iqudp:127.0.0.1:7356:48000:cs16:851012500",
        "iqudp:127.0.0.1:7356:240000:cu8:851012500", "iqtcp:127.0.0.1:7356:240000:cs16:851012500"};
    for (size_t i = 0; i < sizeof k_others / sizeof k_others[0]; i++) {
        DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", k_others[i]);
        dsd_engine_note_stream_source(opts, state, 0);
        rc |= expect_true("another endpoint, rate, format or kind is another source",
                          state->carrier_source_key != freq_key);
    }

    /* A tune the stop dropped never lands on a stream, even one whose FREQ is the tune's target. */
    state->rtl_ctx = (RtlSdrContext*)opts;
    rc |= expect_true("a stream is no landing",
                      dsd_engine_stream_reopened_on(opts, state, state->carrier_source_key, 851012500U) == 0);
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "rtl:0:851.0125M");
    dsd_engine_note_stream_source(opts, state, 0);
    opts->rtlsdr_center_freq = 851012500U;
    rc |= expect_true("an RTL-SDR on the target is",
                      dsd_engine_stream_reopened_on(opts, state, state->carrier_source_key, 851012500U) == 1);
    state->rtl_ctx = NULL;
    free_test_runtime(opts, state);
    return rc;
}

/* Issue #947: a receiver's IF audio input is keyed by its device and FREQ. Two sound cards at one FREQ are two sources,
   and so are two FREQs on one card: each start is a replacement (a new carrier). The same input spelled two ways
   (FREQ in Hz or with a unit) restarts on its own source: a stream gap on the same carrier, the key
   kept. */
int
test_if_audio_source_identity(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    opts->audio_in_type = AUDIO_IN_RTL;
    static const char* const k_specs[] = {"ifaudio:851012500:Receiver A", "ifaudio:851012500:Receiver B",
                                          "ifaudio:852000000:Receiver A"};
    uint64_t keys[3];
    int rc = 0;
    for (size_t i = 0; i < 3U; i++) {
        DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", k_specs[i]);
        const uint64_t before = state->carrier_source_key;
        dsd_engine_note_stream_source(opts, state, 0);
        keys[i] = state->carrier_source_key;
        rc |= expect_true("each IF input starts on a source of its own", keys[i] != 0U && keys[i] != before);
    }
    rc |= expect_true("two devices at one FREQ are two sources", keys[0] != keys[1]);
    rc |= expect_true("two FREQs on one device are two sources", keys[0] != keys[2]);

    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "ifaudio:851012500:Receiver A");
    dsd_engine_note_stream_source(opts, state, 0);
    const uint32_t seq = state->carrier_seq;
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "ifaudio:851.0125M:Receiver A");
    dsd_engine_note_stream_source(opts, state, 0);
    rc |= expect_true("the same input spelled another way keeps its key: a gap on the same carrier",
                      state->carrier_source_key == keys[0] && state->carrier_seq == seq + 1U);
    free_test_runtime(opts, state);
    return rc;
}

/* Issue #743 B12: beside an input with fixed tuning (an I/Q replay or stream) a rigctl peer moves a radio the session
   does not hear, so the legacy legs outside the trunk tuning entries see no front end there: the untyped -Y step, a
   Next walk and the direct control-channel return send the peer nothing, and the frequency last sent stays. */
int
test_fixed_tuning_legacy_legs_send_the_peer_nothing(void) {
    static const char* const kInputs[] = {"iqreplay:capture.iq.json", "iqtcp:127.0.0.1:5000:240k:cs16",
                                          "iqudp:0.0.0.0:5000:240k:cu8"};
    int rc = 0;
    for (size_t i = 0; i < sizeof kInputs / sizeof kInputs[0]; i++) {
        dsd_opts* opts = NULL;
        dsd_state* state = NULL;
        if (init_test_runtime(&opts, &state) != 0) {
            return 1;
        }
        if (setup_untyped_keyed_list(opts, state, 943012500, 943037500) != 0) {
            free_test_runtime(opts, state);
            return 1;
        }
        DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", kInputs[i]);
        /* A connected peer: the SetFreq stub counts every ask, whatever socket it is handed. */
        opts->use_rigctl = 1;
        opts->rigctl_sockfd = (dsd_socket_t)5;
        opts->setmod_bw = 0;
        opts->rigctl_sent_freq_hz = 940012500U;
        g_rigctl_setfreq_ok = 1;
        g_rigctl_setfreq_calls = 0;
        const int rtl_before = g_rtl_tune_calls;
        rc |= expect_true("the step has no front end",
                          dsd_engine_scan_untyped_enter_row(opts, state, 1, (double)time(NULL))
                              == DSD_UNTYPED_STEP_FAILED);
        rc |= expect_true("the walk is refused",
                          dsd_engine_channel_scan_walk_row(opts, state, 1, 1) == DSD_SCAN_WALK_REFUSED);
        rc |= expect_true("the step and walk tune no radio",
                          g_rigctl_setfreq_calls == 0 && g_rtl_tune_calls == rtl_before);

        /* The direct return with the voice channel gone quiet, and no stream for its RTL leg. */
        opts->scanner_mode = 0;
        opts->trunk_enable = 1;
        opts->trunk_is_tuned = 1;
        opts->frame_nxdn48 = 1;
        opts->frame_p25p1 = opts->frame_p25p2 = opts->frame_dmr = 0;
        state->rtl_ctx = NULL;
        state->trunk_cc_freq = 942212500L; // a frequency no other case uses
        state->p25_cc_freq = 942212500L;
        state->lastsynctype = DSD_SYNC_NXDN_POS;
        state->last_vc_sync_time = 0;
        noCarrier(opts, state);
        rc |= expect_true("the direct return sends the peer nothing", g_rigctl_setfreq_calls == 0);
        rc |= expect_true("the frequency last sent stays", opts->rigctl_sent_freq_hz == 940012500U);
        g_rigctl_setfreq_ok = 0;
        free_test_runtime(opts, state);
    }
    return rc;
}

/* A Basic Privacy call in progress on slot 1, talkgroup 123, keyed from the keys file's key for it (0x33) over the
   operator's own key @p operator_key (a -b key, or 0: none): its privacy bit and FID set on both slots, as the left
   carrier's LCs set them. */
void
seed_dmr_basic_privacy_call(dsd_state* state, unsigned long long operator_key) {
    state->keyloader = 1;
    state->rkey_array[123] = 0x33ULL;
    state->rkey_array_loaded[123] = 1U;
    state->K = operator_key;
    state->basic_key_present = operator_key != 0ULL ? 1U : 0U;
    uint32_t keyed_from = 0U;
    (void)keyring_dmr_tg_autoload_apply(state, 0U, 123U, &keyed_from);
    state->dmr_so = state->dmr_soR = 0x40U;
    state->dmr_fid = state->dmr_fidR = 0x10U;
    dmr_enc_class_force(state, 0U, 1);
}

/* After a carrier boundary, the next carrier's frames before their own LC decrypt with nothing the left call set: no
   privacy bit, FID or encryption class, and a frame of a call no LC has named yet keys from no talkgroup the left call
   keyed from, the operator's own key staying loaded. */
int
expect_dmr_privacy_forgotten(const char* tag, dsd_state* state, unsigned long long operator_key) {
    char what[160];
    DSD_SNPRINTF(what, sizeof what, "%s: no privacy bit or FID is left", tag);
    int rc = expect_true(what, state->dmr_so == 0U && state->dmr_soR == 0U && state->dmr_fid == 0U
                                   && state->dmr_fidR == 0U && state->dmr_enc_class[0] == DMR_ENC_CLASS_NONE);
    uint32_t keyed_from = 0U;
    const int keyed = keyring_dmr_tg_autoload_apply(state, 0U, 0U, &keyed_from);
    DSD_SNPRINTF(what, sizeof what, "%s: an unnamed call keys from no left talkgroup (K=%llu, want %llu)", tag,
                 state->K, operator_key);
    rc |= expect_true(what, !keyed && state->K == operator_key);
    return rc;
}

/* Every carrier boundary but a stream gap forgets the left calls' DMR privacy: a user tune, a -Y step, a source
   change, an input switch and a replay retune. A stream gap stays on the carrier: a call it reopens keys as before. */
int
test_carrier_boundary_forgets_dmr_call_privacy(void) {
    static const struct {
        dsd_carrier_boundary_kind kind;
        const char* name;
    } kinds[] = {
        {DSD_CARRIER_BOUNDARY_TUNE, "a user tune"},
        {DSD_CARRIER_BOUNDARY_SCAN_STEP, "a scan step"},
        {DSD_CARRIER_BOUNDARY_SOURCE, "a source change"},
        {DSD_CARRIER_BOUNDARY_INPUT_SWITCH, "an input switch"},
        {DSD_CARRIER_BOUNDARY_REPLAY_RETUNE, "a replay retune"},
    };

    int rc = 0;
    for (int with_direct = 0; with_direct < 2; with_direct++) {
        const unsigned long long operator_key = with_direct ? 70ULL : 0ULL;
        for (size_t k = 0; k < sizeof kinds / sizeof kinds[0]; k++) {
            dsd_opts* opts = NULL;
            dsd_state* state = NULL;
            if (init_test_runtime(&opts, &state) != 0) {
                return 1;
            }
            seed_dmr_basic_privacy_call(state, operator_key);
            dsd_engine_carrier_boundary(opts, state, kinds[k].kind, 0);
            rc |= expect_dmr_privacy_forgotten(kinds[k].name, state, operator_key);
            char what[160];
            DSD_SNPRINTF(what, sizeof what, "%s: each slot's voice is held until its call says", kinds[k].name);
            rc |= expect_true(what, state->dmr_enc_class_held[0] == 1U && state->dmr_enc_class_held[1] == 1U);
            free_test_runtime(opts, state);
        }
        dsd_opts* opts = NULL;
        dsd_state* state = NULL;
        if (init_test_runtime(&opts, &state) != 0) {
            return 1;
        }
        seed_dmr_basic_privacy_call(state, operator_key);
        dsd_engine_carrier_boundary(opts, state, DSD_CARRIER_BOUNDARY_STREAM_GAP, 0);
        uint32_t keyed_from = 0U;
        const int keyed = keyring_dmr_tg_autoload_apply(state, 0U, 0U, &keyed_from);
        rc |= expect_true("a stream gap keeps the call's privacy bit and its talkgroup's key",
                          state->dmr_so == 0x40U && keyed && keyed_from == 123U && state->K == 0x33ULL);
        rc |= expect_true("a stream gap, on the same carrier, holds no slot's voice",
                          state->dmr_enc_class_held[0] == 0U && state->dmr_enc_class_held[1] == 0U);
        free_test_runtime(opts, state);
    }
    /* The no-carrier pass stays on the carrier: it holds nothing, and a hold a move set stands through it (a gap while
       retuning can run one before the next carrier's first voice). */
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    noCarrier(opts, state);
    rc |= expect_true("a no-carrier pass holds no slot's voice",
                      state->dmr_enc_class_held[0] == 0U && state->dmr_enc_class_held[1] == 0U);
    dsd_engine_carrier_boundary(opts, state, DSD_CARRIER_BOUNDARY_TUNE, 0);
    noCarrier(opts, state);
    rc |= expect_true("a hold stands through a no-carrier pass",
                      state->dmr_enc_class_held[0] == 1U && state->dmr_enc_class_held[1] == 1U);
    free_test_runtime(opts, state);
    return rc;
}

/* A run's first stream start on a state an earlier run used (a host may run one state twice): its source boundary
   against the earlier run's stream (another device, or any I/Q replay start) forgets that carrier's evidence, as
   before, but the run's first landing is never held. A later start in the run on another source holds as any source
   change does. */
int
test_run_first_landing_is_never_held(void) {
    static const struct {
        const char* earlier;
        const char* now;
        const char* name;
    } cases[] = {
        {"rtl:0", "rtl:1", "another device"},
        {"iqreplay:capture.iq.json", "iqreplay:capture.iq.json", "an I/Q replay start"},
    };

    int rc = 0;
    for (size_t c = 0; c < sizeof cases / sizeof cases[0]; c++) {
        dsd_opts* opts = NULL;
        dsd_state* state = NULL;
        if (init_test_runtime(&opts, &state) != 0) {
            return 1;
        }
        opts->rtl_dev_index = 0;
        DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", cases[c].earlier);
        dsd_engine_note_stream_source(opts, state, 0);
        /* What the earlier run left: a call's privacy and a move's hold. */
        seed_dmr_basic_privacy_call(state, 0ULL);
        dmr_enc_class_hold(state);
        opts->rtl_dev_index = 1;
        DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", cases[c].now);
        dsd_engine_note_run_stream_source(opts, state);
        char what[160];
        DSD_SNPRINTF(what, sizeof what,
                     "the next run's first start, %s: its source boundary forgets the call's privacy", cases[c].name);
        rc |= expect_true(what, state->dmr_so == 0U && state->dmr_fid == 0U);
        DSD_SNPRINTF(what, sizeof what, "the next run's first start, %s: its first landing is not held", cases[c].name);
        rc |= expect_true(what, state->dmr_enc_class_held[0] == 0U && state->dmr_enc_class_held[1] == 0U);
        opts->rtl_dev_index = 2;
        DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", cases[c].now);
        dsd_engine_note_stream_source(opts, state, 0);
        DSD_SNPRINTF(what, sizeof what, "a later start in the run, %s: a source change holds the slots' voice",
                     cases[c].name);
        rc |= expect_true(what, state->dmr_enc_class_held[0] == 1U && state->dmr_enc_class_held[1] == 1U);
        free_test_runtime(opts, state);
    }
    return rc;
}

/* The source key of a stream on a dongle chosen by serial (rtl/sn/<serial>): that dongle wherever it is found, so two
   serials found at one index are two sources and one serial found at another index is the same one; a dongle chosen
   by index keeps its index key. */
static uint64_t
rtl_source_key_for(dsd_opts* opts, dsd_state* state, const char* spec, const char* serial, int index) {
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", spec);
    DSD_SNPRINTF(opts->rtl_dev_serial, sizeof opts->rtl_dev_serial, "%s", serial);
    opts->rtl_dev_index = index;
    dsd_engine_note_stream_source(opts, state, 0);
    return state->carrier_source_key;
}

int
test_rtl_serial_source_key(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    const uint64_t a0 = rtl_source_key_for(opts, state, "rtl:00000001", "00000001", 0);
    const uint64_t b0 = rtl_source_key_for(opts, state, "rtl:00000002", "00000002", 0);
    const uint64_t a2 = rtl_source_key_for(opts, state, "rtl:serial=00000001", "00000001", 2);
    const uint64_t i0 = rtl_source_key_for(opts, state, "rtl:0", "", 0);
    const uint64_t i0_again = rtl_source_key_for(opts, state, "rtl:0:851.375M", "", 0);
    const uint64_t i1 = rtl_source_key_for(opts, state, "rtl:1", "", 1);
    int rc = expect_true("two serials found at one index are two sources", a0 != b0);
    rc |= expect_true("one serial found at another index is one source", a0 == a2);
    rc |= expect_true("a serial is not the index it was found at", a0 != i0);
    rc |= expect_true("an index keeps its key", i0 == i0_again && i0 != i1);
    free_test_runtime(opts, state);
    return rc;
}

/* The frequency entry itself (its command: svc_rtl_tune_only(), then svc_operator_tune_carrier_boundary()) forgets the
   left call's DMR privacy. */
int
test_frequency_entry_forgets_dmr_call_privacy(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    reset_rtl_profile_fakes();
    dsd_trunk_tuning_requests_reset();
    opts->audio_in_type = AUDIO_IN_RTL;
    state->rtl_ctx = (RtlSdrContext*)state;
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    seed_dmr_basic_privacy_call(state, 70ULL);
    int rc = expect_true("the entry tunes", svc_rtl_tune_only(opts, state, 985012500U) == 0);
    svc_operator_tune_carrier_boundary(opts, state, 0);
    rc |= expect_dmr_privacy_forgotten("a frequency entry", state, 70ULL);
    state->rtl_ctx = NULL;
    free_test_runtime(opts, state);
    return rc;
}

/* A -Y walk's tune that lands on the scan's row is a scan step's boundary (dsd_engine_scan_untyped_poll()): the next
   row's frames before their own LC decrypt with nothing the left row's call set. */
int
test_scan_walk_landing_forgets_dmr_call_privacy(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    if (setup_untyped_keyed_list(opts, state, 986012500, 987012500) != 0) {
        free_test_runtime(opts, state);
        return 1;
    }
    rc |= expect_true("lands row 0", land_untyped_row(opts, state, 0));
    seed_dmr_basic_privacy_call(state, 0ULL);
    g_rtl_timeout_outstanding = 1;
    g_rtl_tune_result = RTL_STREAM_TUNE_TIMEOUT;
    rc |= expect_true("walks into a timeout",
                      dsd_engine_channel_scan_walk_row(opts, state, 1, 1) == DSD_SCAN_WALK_PENDING);
    g_rtl_timeout_outstanding = 0;
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    land_outstanding_tune(&g_retune_in_flight, DSD_TRUNK_TUNE_RESULT_OK);
    rc |= expect_true("the walk lands", dsd_engine_scan_untyped_poll(opts, state) == DSD_MANUAL_TUNE_LANDED);
    /* The rows' key sets decide the working key here; the slot keys from no talkgroup the left call keyed from. */
    rc |= expect_true("a -Y walk's landing: no privacy bit or FID is left",
                      state->dmr_so == 0U && state->dmr_soR == 0U && state->dmr_fid == 0U && state->dmr_fidR == 0U
                          && state->dmr_enc_class[0] == DMR_ENC_CLASS_NONE);
    rc |= expect_true("a -Y walk's landing: the slot keeps no left talkgroup", state->dmr_tg_autoload.slot_tg[0] == 0U);
    state->rtl_ctx = NULL;
    free_test_runtime(opts, state);
    return rc;
}

/* A run's first landing holds no DMR slot's voice; every later carrier move does (dsd_state::run_landed). A -Y scan the
   run starts with (scanner_mode at the run's start) steps only once its start frequency, where the run's stream opens,
   has gone quiet: that stream start is the run's first landing, on a fresh state and on a reused one alike, so the
   first row entry after it forgets what the state held (a Basic Privacy call) and holds both slots, as every later row
   entry does. A trunk scan the run starts with parks before anything decodes: its first park is the run's first
   landing (the park judge cases). A scan started from the menu after the run's first stream landed the receiver on a
   carrier makes a carrier move like any other at its first row entry: it holds. */
int
test_scan_first_landing_is_never_held(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    if (setup_untyped_keyed_list(opts, state, 986012500, 987012500) != 0) {
        free_test_runtime(opts, state);
        return 1;
    }
    for (int reused = 0; reused <= 1; reused++) {
        const char* how = reused ? "a reused state's scanning run" : "a fresh state's scanning run";
        char what[160];
        opts->scanner_mode = 1;
        dsd_engine_note_run_start(opts, state);
        /* The run's stream opens on its start frequency, which the run decodes until the first step. */
        dsd_engine_note_run_stream_source(opts, state);
        DSD_SNPRINTF(what, sizeof what, "%s: its stream start is the run's first landing (run_landed %u)", how,
                     (unsigned)state->run_landed);
        rc |= expect_true(what, state->run_landed == 1U && state->dmr_enc_class_held[0] == 0U
                                    && state->dmr_enc_class_held[1] == 0U);
        seed_dmr_basic_privacy_call(state, 0ULL);
        DSD_SNPRINTF(what, sizeof what, "%s: the first -Y row entry lands", how);
        rc |= expect_true(what, land_untyped_row(opts, state, 0));
        DSD_SNPRINTF(what, sizeof what, "%s: the first -Y row entry forgets the privacy it found", how);
        rc |= expect_true(what, state->dmr_so == 0U && state->dmr_fid == 0U);
        DSD_SNPRINTF(what, sizeof what, "%s: the first -Y row entry, after the start frequency, holds both slots", how);
        rc |= expect_true(what, state->dmr_enc_class_held[0] == 1U && state->dmr_enc_class_held[1] == 1U);
        DSD_SNPRINTF(what, sizeof what, "%s: the next row entry lands", how);
        rc |= expect_true(what, land_untyped_row(opts, state, 1));
        DSD_SNPRINTF(what, sizeof what, "%s: a later row entry in the run holds both slots' voice", how);
        rc |= expect_true(what, state->dmr_enc_class_held[0] == 1U && state->dmr_enc_class_held[1] == 1U);
    }
    /* A run that starts with its trunk scan has not landed until the scan's first park. */
    opts->scanner_mode = 0;
    opts->trunk_scan_enabled = 1;
    dsd_engine_note_run_start(opts, state);
    rc |= expect_true("a run that starts with its trunk scan has not landed before its first park",
                      state->run_landed == 0U);
    opts->trunk_scan_enabled = 0;
    /* A run with no scan at its start: its first stream is its first landing. The user then starts -Y from the menu. */
    dsd_engine_note_run_start(opts, state);
    dsd_engine_note_run_stream_source(opts, state);
    opts->scanner_mode = 1;
    seed_dmr_basic_privacy_call(state, 0ULL);
    rc |= expect_true("a scan started from the menu: its first row entry lands", land_untyped_row(opts, state, 0));
    rc |= expect_true("a scan started from the menu after the receiver landed: its first row entry holds both slots",
                      state->dmr_enc_class_held[0] == 1U && state->dmr_enc_class_held[1] == 1U);
    state->rtl_ctx = NULL;
    free_test_runtime(opts, state);
    return rc;
}

/* The DMR trunk machine's ways off a voice channel with no release: a grant for another channel, a Capacity Plus
   status follow (dmr_cspdu_cap_plus_3e_follow()'s tune, then the machine's note) and a Capacity Plus rest move. */
typedef enum {
    DMR_HOP_GRANT = 0,
    DMR_HOP_STATUS_FOLLOW,
    DMR_HOP_REST_MOVE,
} dmr_hop_kind;

#define DMR_HOP_CC   451000000L
#define DMR_HOP_VC1  452012500L
#define DMR_HOP_VC2  452037500L
#define DMR_HOP_LCN1 0x0010U
#define DMR_HOP_LCN2 0x0011U
#define DMR_HOP_REST 452062500L
#define DMR_HOP_LSN  3U

static void
dmr_hop_clock_at(double seconds) {
    dsd_decode_clock_use_test(1000000ULL * 1000000000ULL + (uint64_t)(seconds * 1e9));
}

void
dmr_hop_put_bits(uint8_t* bits, size_t start, uint32_t value, size_t nbits) {
    for (size_t i = 0; i < nbits; i++) {
        bits[start + i] = (uint8_t)((value >> ((nbits - 1U) - i)) & 1U);
    }
}

/* A CRC-valid Tier III TV_GRANT (opcode 49) for slot 1 of @p lpcn. */
static void
dmr_hop_csbk(dsd_opts* opts, dsd_state* state, uint16_t lpcn, uint32_t tg, uint32_t src) {
    uint8_t bits[256];
    uint8_t bytes[48];
    DSD_MEMSET(bits, 0, sizeof bits);
    DSD_MEMSET(bytes, 0, sizeof bytes);
    bytes[0] = 49U;
    dmr_hop_put_bits(bits, 16U, lpcn, 12U);
    dmr_hop_put_bits(bits, 32U, tg, 24U);
    dmr_hop_put_bits(bits, 56U, src, 24U);
    dmr_cspdu(opts, state, bits, bytes, 1U, 0U);
}

/* An active voice frame, so its crypto is never skipped as silence (dmr_ambe49_should_skip_crypto()). */
int
dmr_hop_active_frame(char frame[4][24]) {
    char ambe_d[49];
    mbe_process_result decoded;
    for (int seed = 1; seed < 96; ++seed) {
        DSD_MEMSET(frame, 0, (size_t)4U * 24U);
        frame[(seed + 0) % 4][(seed * 5 + 3) % 24] = 1;
        frame[(seed + 1) % 4][(seed * 7 + 11) % 24] = 1;
        frame[(seed + 2) % 4][(seed * 13 + 17) % 24] = 1;
        frame[(seed + 3) % 4][(seed * 19 + 23) % 24] = 1;
        if (mbe_decodeAmbe3600x2450Frame((const char (*)[24])frame, ambe_d, &decoded) >= 0
            && !dmr_ambe49_should_skip_crypto(ambe_d)) {
            return 0;
        }
    }
    return 1;
}

/* @p frame decoded as the next carrier's voice on @p slot (0 for slot 1), with an MBE recording attached: the 49 bits
   recorded (and played). 1 when it was recorded. */
static int
dmr_hop_record_frame_on(dsd_opts* opts, dsd_state* state, int slot, char frame[4][24], char recorded[49]) {
    FILE* recording = tmpfile();
    if (recording == NULL) {
        return 0;
    }
    opts->floating_point = 1;
    opts->dmr_stereo = 1;
    opts->errorbars = 0;
    if (slot == 1) {
        opts->mbe_out_fR = recording;
    } else {
        opts->mbe_out_f = recording;
    }
    state->synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    state->currentslot = slot;
    processMbeFrame(opts, state, DSD_VOICE_PROTOCOL_DMR, NULL, frame, NULL);
    int ok = fseek(recording, 0, SEEK_SET) == 0;
    opts->mbe_in_f = recording;
    ok = ok && readAmbe2450Data(opts, state, recorded) == 0;
    opts->mbe_in_f = opts->mbe_out_f = opts->mbe_out_fR = NULL;
    (void)fclose(recording);
    return ok;
}

/* @p frame decoded as the next carrier's first voice on slot 1: dmr_hop_record_frame_on() there. */
int
dmr_hop_record_frame(dsd_opts* opts, dsd_state* state, char frame[4][24], char recorded[49]) {
    return dmr_hop_record_frame_on(opts, state, 0, frame, recorded);
}

/* The row the left call (talkgroup 101) committed carries its Motorola annotations. */
static int
dmr_hop_left_row_keeps_its_tags(const dsd_state* state) {
    for (int i = 0; i < DSD_EVENT_HISTORY_LEN; i++) {
        const Event_History* row = &state->event_history_s[0].Event_History_Items[i];
        if (row->target_id == 101U && strstr(row->event_string, "TXI;") && strstr(row->event_string, "PRIORITY;")) {
            return 1;
        }
    }
    return 0;
}

/* One Hamming(17,12,3) word of a short LC (ETSI TS 102 361-1 B.3.10). */
static void
dmr_hop_slc_word(uint8_t out[17], const uint8_t payload[12]) {
    for (int i = 0; i < 12; i++) {
        out[i] = payload[i] & 1U;
    }
    out[12] = out[0] ^ out[1] ^ out[2] ^ out[3] ^ out[6] ^ out[7] ^ out[9];
    out[13] = out[0] ^ out[1] ^ out[2] ^ out[3] ^ out[4] ^ out[7] ^ out[8] ^ out[10];
    out[14] = out[1] ^ out[2] ^ out[3] ^ out[4] ^ out[5] ^ out[8] ^ out[9] ^ out[11];
    out[15] = out[0] ^ out[1] ^ out[4] ^ out[5] ^ out[7] ^ out[10];
    out[16] = out[0] ^ out[1] ^ out[2] ^ out[5] ^ out[6] ^ out[8] ^ out[11];
}

/* A Capacity Plus SLCO (0xF, site 1) naming rest LSN @p lsn, CRC-8 checked, in the four CACH fragments that carry it,
   each fed to dmr_cach() as a burst's CACH would be, after a burst whose CACH carries the first fragment too: the
   assembler drops the first CACH handed over after a retune moved the stream timeline (dmr_cach()). 1 when the short LC
   was built. */
static int
dmr_hop_cap_plus_rest_slco(dsd_opts* opts, dsd_state* state, uint8_t lsn) {
    static const uint8_t tact[4][7] = {
        {0, 0, 0, 0, 0, 0, 0}, {0, 0, 0, 1, 0, 1, 1}, {0, 0, 1, 0, 1, 1, 0}, {0, 0, 1, 1, 1, 0, 1}};
    static const uint8_t lcss[4] = {1U, 3U, 3U, 2U};
    uint8_t slco[36];
    DSD_MEMSET(slco, 0, sizeof slco);
    dmr_hop_put_bits(slco, 0U, 0xFU, 4U);
    dmr_hop_put_bits(slco, 4U, 0x10U, 8U); // Motorola: Capacity Plus
    dmr_hop_put_bits(slco, 16U, lsn, 4U);
    dmr_hop_put_bits(slco, 22U, 1U, 3U);
    int crc_ok = 0;
    for (uint32_t nonce = 0U; nonce <= 0xFFU && !crc_ok; nonce++) {
        dmr_hop_put_bits(slco, 28U, nonce, 8U);
        crc_ok = crc8(slco, 36U) == 0U;
    }
    uint8_t expanded[68];
    uint8_t raw[68];
    DSD_MEMSET(expanded, 0, sizeof expanded);
    for (int word = 0; word < 3; word++) {
        dmr_hop_slc_word(&expanded[(size_t)word * 17U], &slco[(size_t)word * 12U]);
    }
    for (size_t col = 0; col < 17U; col++) { /* the fourth row: even column parity (TS 102 361-1 B.2.1) */
        expanded[51U + col] = (uint8_t)(expanded[col] ^ expanded[17U + col] ^ expanded[34U + col]);
    }
    for (int i = 0; i < 67; i++) {
        raw[(i * 4) % 67] = expanded[i];
    }
    raw[67] = expanded[67];
    for (int burst = 0; burst < 5; burst++) {
        const int fragment = burst > 0 ? burst - 1 : 0;
        uint8_t cach[25];
        DSD_MEMSET(cach, 0, sizeof cach);
        DSD_MEMCPY(cach, tact[lcss[fragment]], 7U);
        DSD_MEMCPY(&cach[7], &raw[(size_t)fragment * 17U], 17U);
        state->symbol_clock += 144U; /* one burst on: the fragments ride consecutive CACH opportunities */
        (void)dmr_cach(opts, state, cach);
    }
    return crc_ok;
}

/* The Capacity Plus rest move dmr_slco() makes to look for the held talkgroup (202, not on either slot) on the rest
   channel a busy site announces: a control channel tune, which no DMR machine follow or release surrounds. */
static int
dmr_hop_rest_move(dsd_opts* opts, dsd_state* state) {
    state->trunk_chan_map[DMR_HOP_LSN] = DMR_HOP_REST;
    state->tg_hold = 202U;
    state->dmrburstL = state->dmrburstR = 16;
    int rc = expect_true("a Capacity Plus SLCO naming the rest channel",
                         dmr_hop_cap_plus_rest_slco(opts, state, DMR_HOP_LSN));
    rc |= expect_true("the rest move tunes the rest channel",
                      g_rigctl_setfreq_freq == DMR_HOP_REST && state->trunk_cc_freq == DMR_HOP_REST);
    return rc;
}

/* Follows the slot 1 call on talkgroup 101 to VC1 and makes it an encrypted Motorola call (FID 0x10, privacy bit, TXI
   and priority service options) with ALG 0x21, key ID 5 and the MI its superframes stepped to, the -1 key loaded, its
   MI chain trusted; then leaves VC1 for VC2 by @p kind. */
static int
dmr_hop_follow_then_leave(dsd_opts* opts, dsd_state* state, dmr_hop_kind kind) {
    opts->trunk_enable = opts->use_rigctl = 1;
    opts->audio_in_type = AUDIO_IN_NULL;
    opts->setmod_bw = 0;
    opts->trunk_tune_group_calls = 1;
    opts->trunk_tune_private_calls = 1;
    opts->trunk_hangtime = 0.0f;
    opts->rtlsdr_center_freq = (uint32_t)DMR_HOP_CC;
    state->trunk_cc_freq = DMR_HOP_CC;
    state->trunk_chan_map[DMR_HOP_LCN1] = DMR_HOP_VC1;
    state->trunk_chan_map[DMR_HOP_LCN2] = DMR_HOP_VC2;
    state->synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    g_rigctl_setfreq_ok = 1;
    dsd_trunk_tuning_requests_reset();
    dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){.tune_to_freq_request = dsd_engine_trunk_tune_to_freq_request,
                                                        .tune_to_cc_request = dsd_engine_trunk_tune_to_cc_request,
                                                        .return_to_cc_request = dsd_engine_return_to_cc_request});
    dmr_hop_clock_at(0.0);
    dmr_sm_init(opts, state);
    dmr_hop_csbk(opts, state, DMR_HOP_LCN1, 101U, 1001U);
    int rc = expect_true("the machine follows the grant to VC1", state->trunk_vc_freq[0] == DMR_HOP_VC1);

    dmr_hop_clock_at(1.0);
    state->dmr_confidence_voice_open[0] = 1;
    state->dmr_confidence_voice_m[0] = dsd_decode_now_mono_s();
    dmr_sm_emit_voice_sync(opts, state, 0);
    const dsd_call_observation lc = {
        .protocol = DSD_SYNC_DMR_BS_VOICE_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = 101U,
        .policy_target_id = 101U,
        .ota_source_id = 1001U,
        .service_options = 0x73U,
        .has_service_metadata = 1U,
        .observed_m = dsd_decode_now_mono_s(),
    };
    rc |= expect_true("the call's voice LC", dsd_call_state_observe(state, &lc, DSD_CALL_BOUNDARY_CONTINUE) >= 0);
    state->dmr_fid = 0x10U;
    state->dmr_so = 0x73U;
    state->payload_algid = 0x21;
    state->payload_keyid = 0x05;
    state->payload_mi = 0xA1B2C3D4ULL;
    state->payload_miP = 0x1122334455667788ULL;
    state->payload_miN = 0x8877665544332211ULL;
    state->R = 0x0102030405ULL;
    state->scalar_key_present[0] = state->scalar_key_present[1] = 1U;
    state->dmr_vc_ref_state[0] = DMR_VC_REF_VALID;
    state->dmr_vc_untrusted[0] = 0U;
    state->dropL = 256;
    state->DMRvcL = 0;

    dmr_hop_clock_at(1.5);
    if (kind == DMR_HOP_GRANT) {
        dmr_hop_csbk(opts, state, DMR_HOP_LCN2, 202U, 2002U);
    } else if (kind == DMR_HOP_REST_MOVE) {
        return rc | dmr_hop_rest_move(opts, state);
    } else {
        const long receiver = dmr_sm_receiver_frequency(opts);
        rc |= expect_true("the status follow's tune",
                          dsd_trunk_tuning_hook_tune_to_freq(opts, state, DMR_HOP_VC2, 0, NULL)
                              == DSD_TRUNK_TUNE_RESULT_OK);
        dmr_sm_note_status_follow(opts, state, DMR_HOP_VC2, 0, receiver, DSD_TRUNK_TUNE_RESULT_OK, 0U);
    }
    rc |= expect_true("the machine leaves VC1 for VC2", state->trunk_vc_freq[0] == DMR_HOP_VC2);
    return rc;
}

static void
dmr_hop_done(dsd_opts* opts, dsd_state* state) {
    dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){0});
    dsd_trunk_tuning_requests_reset();
    dmr_sm_init(opts, state);
    dsd_decode_clock_use_system();
    g_rigctl_setfreq_ok = 0;
}

/* A group call LC on talkgroup @p tg on @p slot (0 for slot 1), of LC @p type (1 voice header, 3 embedded), whose
   check passed or failed by @p crc: FID @p fid, service options @p so. */
static void
dmr_hop_lc_on(dsd_opts* opts, dsd_state* state, int slot, uint8_t type, uint32_t crc, uint8_t fid, uint8_t so,
              uint32_t tg) {
    uint8_t bits[96];
    DSD_MEMSET(bits, 0, sizeof bits);
    dmr_hop_put_bits(bits, 8U, fid, 8U);
    dmr_hop_put_bits(bits, 16U, so, 8U);
    dmr_hop_put_bits(bits, 24U, tg, 24U);
    dmr_hop_put_bits(bits, 48U, 3003U, 24U);
    uint32_t errors = 0U;
    state->currentslot = slot;
    state->lastsynctype = DSD_SYNC_DMR_BS_VOICE_POS;
    dmr_flco(opts, state, bits, crc, &errors, type);
}

/* A CRC-checked voice LC header on slot 1 for a group call on talkgroup @p tg: FID @p fid, service options @p so. */
static void
dmr_hop_voice_lc(dsd_opts* opts, dsd_state* state, uint8_t fid, uint8_t so, uint32_t tg) {
    dmr_hop_lc_on(opts, state, 0, 1U, 1U, fid, so, tg);
}

/* A CRC-checked DMRA PI header on @p slot (0 for slot 1) naming ALG ID @p alg (0x21 RC4; 0x26 or above names no cipher
   the decoder knows), key ID 5, MI 0x11223344. */
void
dmr_hop_pi_header_on(dsd_opts* opts, dsd_state* state, int slot, uint8_t alg) {
    uint8_t pi[10] = {alg, 0x10U, 0x05U, 0x11U, 0x22U, 0x33U, 0x44U, 0x00U, 0x01U, 0x2FU};
    state->currentslot = slot;
    state->lastsynctype = DSD_SYNC_DMR_BS_VOICE_POS;
    dmr_pi(opts, state, pi, 1U, 0U);
}

/* A CRC-checked DMRA PI header on slot 1: RC4 (ALG 0x21), key ID 5, MI 0x11223344, for talkgroup 303. */
static void
dmr_hop_pi_header(dsd_opts* opts, dsd_state* state) {
    dmr_hop_pi_header_on(opts, state, 0, 0x21U);
}

/* After a voice channel hop with no release, the next carrier's frames before their own PI or LC decrypt with nothing
   of the left call's: no ALG, key ID or MI, and no MI chain the left call's superframes stepped (a rigctl tune keeps
   the symbol timeline, so a trusted chain would step on and decrypt with it). Until the call there says whether it is
   encrypted, its frames are held: neither played nor recorded (test_dmr_voice_held_until_the_call_says()). Once its
   voice LC header says clear, its frame is played and recorded as it came, not run through the left call's keystream.
   The left call's history row, which its end renders after the tune, keeps the annotations its FID names. The key
   loaded with -1 stays the user's. */
int
test_dmr_trunk_hop_leaves_no_call_crypto(void) {
    static const char* const names[] = {"a grant for another channel", "a status follow"};
    char frame[4][24];
    int rc = expect_true("an active voice frame", dmr_hop_active_frame(frame) == 0);
    char reference[49] = {0};
    {
        dsd_opts* opts = NULL;
        dsd_state* state = NULL;
        if (init_test_runtime(&opts, &state) != 0) {
            return 1;
        }
        rc |= expect_true("the frame on a fresh decoder is recorded",
                          dmr_hop_record_frame(opts, state, frame, reference));
        free_test_runtime(opts, state);
    }
    for (int kind = DMR_HOP_GRANT; kind <= DMR_HOP_STATUS_FOLLOW; kind++) {
        dsd_opts* opts = NULL;
        dsd_state* state = NULL;
        if (init_test_runtime(&opts, &state) != 0) {
            return 1;
        }
        char what[160];
        rc |= dmr_hop_follow_then_leave(opts, state, (dmr_hop_kind)kind);
        DSD_SNPRINTF(what, sizeof what, "%s: the left call's row keeps TXI and PRIORITY", names[kind]);
        rc |= expect_true(what, dmr_hop_left_row_keeps_its_tags(state));
        DSD_SNPRINTF(what, sizeof what, "%s: no ALG, key ID or MI is left (ALG %02X KID %02X MI %llX)", names[kind],
                     (unsigned)state->payload_algid, (unsigned)state->payload_keyid, state->payload_mi);
        rc |= expect_true(what, state->payload_algid == 0 && state->payload_algidR == 0 && state->payload_keyid == 0
                                    && state->payload_keyidR == 0 && state->payload_mi == 0ULL
                                    && state->payload_miR == 0ULL && state->payload_miP == 0ULL
                                    && state->payload_miN == 0ULL);
        DSD_SNPRINTF(what, sizeof what, "%s: no MI chain is trusted", names[kind]);
        rc |= expect_true(what, state->dmr_vc_ref_state[0] == DMR_VC_REF_NONE
                                    && state->dmr_vc_ref_state[1] == DMR_VC_REF_NONE && state->dmr_vc_untrusted[0] == 1U
                                    && state->dmr_vc_untrusted[1] == 1U);
        DSD_SNPRINTF(what, sizeof what, "%s: no privacy bit or FID is left, the -1 key stays", names[kind]);
        rc |= expect_true(what, state->dmr_so == 0U && state->dmr_fid == 0U && state->R == 0x0102030405ULL);
        char recorded[49] = {0};
        DSD_SNPRINTF(what, sizeof what, "%s: a frame before the call's LC or PI header is held", names[kind]);
        rc |= expect_true(what, !dmr_hop_record_frame(opts, state, frame, recorded) && state->mbe_slot_muted[0] == 1U);
        dmr_hop_voice_lc(opts, state, 0x00U, 0x00U, 303U);
        DSD_SNPRINTF(what, sizeof what, "%s: once its LC says clear, its frame is recorded as it came", names[kind]);
        rc |= expect_true(what, dmr_hop_record_frame(opts, state, frame, recorded)
                                    && memcmp(recorded, reference, sizeof recorded) == 0);
        dmr_hop_done(opts, state);
        free_test_runtime(opts, state);
    }
    return rc;
}

/* The Capacity Plus rest move off a voice channel (the SLCO's control channel tune, with no release) leaves the left
   call's decryption behind as a follow does: no ALG, key ID or MI, no MI chain its superframes stepped and no privacy
   bit, so the rest channel's frames before their own PI or LC are not run through the left call's keystream. They are
   held until the call says whether it is encrypted; once its LC says clear, its frame is recorded as it came. The key
   loaded with -1 stays the user's. */
int
test_dmr_rest_move_leaves_no_call_crypto(void) {
    char frame[4][24];
    int rc = expect_true("an active voice frame", dmr_hop_active_frame(frame) == 0);
    char reference[49] = {0};
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    rc |= expect_true("the frame on a fresh decoder is recorded", dmr_hop_record_frame(opts, state, frame, reference));
    free_test_runtime(opts, state);
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    rc |= dmr_hop_follow_then_leave(opts, state, DMR_HOP_REST_MOVE);
    char what[160];
    DSD_SNPRINTF(what, sizeof what, "a rest move: no ALG, key ID or MI is left (ALG %02X KID %02X MI %llX)",
                 (unsigned)state->payload_algid, (unsigned)state->payload_keyid, state->payload_mi);
    rc |= expect_true(what, state->payload_algid == 0 && state->payload_algidR == 0 && state->payload_keyid == 0
                                && state->payload_keyidR == 0 && state->payload_mi == 0ULL && state->payload_miR == 0ULL
                                && state->payload_miP == 0ULL && state->payload_miN == 0ULL);
    rc |= expect_true("a rest move: no MI chain is trusted",
                      state->dmr_vc_ref_state[0] == DMR_VC_REF_NONE && state->dmr_vc_ref_state[1] == DMR_VC_REF_NONE
                          && state->dmr_vc_untrusted[0] == 1U && state->dmr_vc_untrusted[1] == 1U);
    rc |= expect_true("a rest move: no privacy bit is left, the -1 key stays",
                      state->dmr_so == 0U && state->dmr_soR == 0U && state->R == 0x0102030405ULL);
    state->tg_hold = 0U; // the hold would mute the slot's call on talkgroup 101, whose frame this stands in for
    char recorded[49] = {0};
    rc |= expect_true("a rest move: a frame before the call's LC or PI header is held",
                      !dmr_hop_record_frame(opts, state, frame, recorded) && state->mbe_slot_muted[0] == 1U);
    dmr_hop_voice_lc(opts, state, 0x00U, 0x00U, 303U);
    rc |= expect_true("a rest move: once its LC says clear, the rest channel's frame is recorded as it came",
                      dmr_hop_record_frame(opts, state, frame, recorded)
                          && memcmp(recorded, reference, sizeof recorded) == 0);
    dmr_hop_done(opts, state);
    free_test_runtime(opts, state);
    return rc;
}

/* How the call on the carrier the receiver moved to says whether it is encrypted, and the keys loaded for it. */
typedef enum {
    DMR_HELD_CLEAR_HEADER_FIRST = 0, /* a normal grant: the voice LC header (clear) before any voice */
    DMR_HELD_CLEAR_LATE,             /* joined mid-call: voice first, then an LC saying clear */
    DMR_HELD_BP_LATE,                /* voice first, then an LC saying Basic Privacy, with a -b key */
    DMR_HELD_PI_KEYED,               /* voice first, then a PI header naming RC4, with that -1 key loaded */
    DMR_HELD_PI_NO_KEY,              /* voice first, then a PI header naming RC4, no key */
} dmr_held_case;

static void
dmr_held_keys(dsd_state* state, dmr_held_case c) {
    state->R = c == DMR_HELD_PI_KEYED ? 0x0102030405ULL : 0ULL;
    state->scalar_key_present[0] = state->scalar_key_present[1] = c == DMR_HELD_PI_KEYED ? 1U : 0U;
    state->K = c == DMR_HELD_BP_LATE ? 70ULL : 0ULL;
    state->basic_key_present = c == DMR_HELD_BP_LATE ? 1U : 0U;
}

static void
dmr_held_announce(dsd_opts* opts, dsd_state* state, dmr_held_case c) {
    if (c == DMR_HELD_PI_KEYED || c == DMR_HELD_PI_NO_KEY) {
        dmr_hop_pi_header(opts, state);
    } else if (c == DMR_HELD_BP_LATE) {
        dmr_hop_voice_lc(opts, state, 0x10U, 0x40U, 303U);
    } else {
        dmr_hop_voice_lc(opts, state, 0x00U, 0x00U, 303U);
    }
}

/* A fresh decoder (a session's first landing) hearing the case's call: the frame after the call says, in @p after (1
   when recorded). A frame before it plays as on any first landing, unheld (1 in @p before_recorded), as it came
   (@p before). */
static int
dmr_held_reference(dmr_held_case c, char frame[4][24], int* before_recorded, char before[49], char after[49]) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 0;
    }
    dmr_held_keys(state, c);
    if (c == DMR_HELD_CLEAR_HEADER_FIRST) {
        dmr_held_announce(opts, state, c);
        *before_recorded = 1;
    } else {
        *before_recorded = dmr_hop_record_frame(opts, state, frame, before);
        dmr_held_announce(opts, state, c);
    }
    const int recorded = dmr_hop_record_frame(opts, state, frame, after);
    free_test_runtime(opts, state);
    return recorded;
}

/* The receiver leaves for another carrier by a voice channel hop with no release (@p release 0), or releases its call
   (1); then the case's call. Its frames before its own LC or PI header says whether it is encrypted are held: neither
   played nor recorded. From then on the normal rules apply, as on a fresh decoder that heard the same: a clear call
   plays, Basic Privacy decrypts with the -b key, an RC4 call decrypts with its key and stays muted without one. */
static int
dmr_held_case_run(dmr_held_case c, int release, char frame[4][24]) {
    static const char* const names[] = {"voice LC header first", "clear, joined mid-call", "Basic Privacy with -b",
                                        "PI header, keyed", "PI header, no key"};
    const char* how = release ? "after a release" : "after a hop";
    char what[192];
    int before_ref = 0;
    char as_it_came[49] = {0};
    char reference[49] = {0};
    const int reference_recorded = dmr_held_reference(c, frame, &before_ref, as_it_came, reference);
    DSD_SNPRINTF(what, sizeof what, "%s: a fresh decoder plays the frame before the call says", names[c]);
    int rc = expect_true(what, before_ref);
    if (c == DMR_HELD_BP_LATE || c == DMR_HELD_PI_KEYED) {
        DSD_SNPRINTF(what, sizeof what, "%s: a fresh decoder decrypts the frame after it", names[c]);
        rc |= expect_true(what, memcmp(reference, as_it_came, sizeof reference) != 0);
    }
    DSD_SNPRINTF(what, sizeof what, "%s: a fresh decoder %s the frame after it", names[c],
                 c == DMR_HELD_PI_NO_KEY ? "mutes" : "plays");
    rc |= expect_true(what, reference_recorded == (c != DMR_HELD_PI_NO_KEY));

    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    if (release) {
        state->payload_algid = 0x21;
        state->dmr_so = 0x40U;
        state->nxdn_session.active = 1U;
        state->nxdn_session.iv_waits = 1U;
        dsd_engine_release_tuned_call_state(opts, state);
        rc |= expect_true("a release drops the NXDN cipher session",
                          state->nxdn_session.active == 0U && state->nxdn_session.iv_waits == 0U);
    } else {
        rc |= dmr_hop_follow_then_leave(opts, state, DMR_HOP_GRANT);
    }
    dmr_held_keys(state, c);
    char recorded[49] = {0};
    if (c == DMR_HELD_CLEAR_HEADER_FIRST) {
        dmr_held_announce(opts, state, c);
    } else {
        DSD_SNPRINTF(what, sizeof what, "%s %s: a frame before the call says is held, not recorded", names[c], how);
        rc |= expect_true(what, !dmr_hop_record_frame(opts, state, frame, recorded) && state->mbe_slot_muted[0] == 1U);
        dmr_held_announce(opts, state, c);
    }
    const int after = dmr_hop_record_frame(opts, state, frame, recorded);
    if (c == DMR_HELD_PI_NO_KEY) {
        DSD_SNPRINTF(what, sizeof what, "%s %s: with no key the call stays muted", names[c], how);
        rc |= expect_true(what, !after && state->mbe_slot_muted[0] == 1U);
    } else {
        DSD_SNPRINTF(what, sizeof what, "%s %s: once the call says, its frame plays as on a fresh decoder", names[c],
                     how);
        rc |= expect_true(what, after && memcmp(recorded, reference, sizeof recorded) == 0);
    }
    if (!release) {
        dmr_hop_done(opts, state);
    }
    free_test_runtime(opts, state);
    return rc;
}

/* After the receiver moves off a carrier or releases its call, each slot's encryption is unknown until its call's own
   LC or PI header says, and its voice is held till then; a session's first landing is not. */
int
test_dmr_voice_held_until_the_call_says(void) {
    char frame[4][24];
    int rc = expect_true("an active voice frame", dmr_hop_active_frame(frame) == 0);
    for (int release = 0; release <= 1; release++) {
        for (int c = DMR_HELD_CLEAR_HEADER_FIRST; c <= DMR_HELD_PI_NO_KEY; c++) {
            rc |= dmr_held_case_run((dmr_held_case)c, release, frame);
        }
    }
    return rc;
}

/* The frame as a fresh decoder (a session's first landing) records it with the keys @p setup loads: 1 when recorded. */
int
dmr_hold_fresh_frame(void (*setup)(dsd_opts*, dsd_state*), char frame[4][24], char recorded[49]) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 0;
    }
    if (setup != NULL) {
        setup(opts, state);
    }
    const int ok = dmr_hop_record_frame(opts, state, frame, recorded);
    free_test_runtime(opts, state);
    return ok;
}

/* -4 -b 70: Basic Privacy forced onto every frame, whatever the call says. */
static void
dmr_hold_force_basic_key(dsd_opts* opts, dsd_state* state) {
    (void)opts;
    state->R = 0ULL;
    state->scalar_key_present[0] = state->scalar_key_present[1] = 0U;
    state->M = 1;
    state->K = 70ULL;
    state->basic_key_present = 1U;
}

/* No key at all. */
void
dmr_hold_no_key(dsd_opts* opts, dsd_state* state) {
    (void)opts;
    state->R = 0ULL;
    state->scalar_key_present[0] = state->scalar_key_present[1] = 0U;
    state->M = 0;
    state->K = 0ULL;
    state->basic_key_present = 0U;
}

/* A key forced onto every frame (-4 with a -b key) keys a held slot's frames as before: they play, keyed as on a fresh
   decoder, though the call has not said yet whether it is encrypted. */
int
test_dmr_hold_forced_key_plays(char frame[4][24]) {
    char as_it_came[49] = {0};
    char reference[49] = {0};
    int rc = expect_true("-4 -b: a fresh decoder records the frame as it came without a key",
                         dmr_hold_fresh_frame(dmr_hold_no_key, frame, as_it_came));
    rc |= expect_true("-4 -b: a fresh decoder keys every frame",
                      dmr_hold_fresh_frame(dmr_hold_force_basic_key, frame, reference)
                          && memcmp(reference, as_it_came, sizeof reference) != 0);
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    rc |= dmr_hop_follow_then_leave(opts, state, DMR_HOP_GRANT);
    dmr_hold_force_basic_key(opts, state);
    char recorded[49] = {0};
    rc |= expect_true("-4 -b after a hop: a frame before the call says plays, keyed as on a fresh decoder",
                      dmr_hop_record_frame(opts, state, frame, recorded) && state->mbe_slot_muted[0] == 0U
                          && memcmp(recorded, reference, sizeof recorded) == 0);
    dmr_hop_done(opts, state);
    free_test_runtime(opts, state);
    return rc;
}

/* The vendor keys and the generic keystream, each applied to every voice frame whatever the call says. */
static void
dmr_hold_anytone_key(dsd_opts* opts, dsd_state* state) {
    dmr_hold_no_key(opts, state);
    char key[] = "1234";
    anytone_bp_keystream_creation(state, key, 0);
}

static void
dmr_hold_tyt_basic_key(dsd_opts* opts, dsd_state* state) {
    dmr_hold_no_key(opts, state);
    state->tyt_bp = 1;
    state->tyt_bp_key = 0x1234U;
}

static void
dmr_hold_tyt_ap_key(dsd_opts* opts, dsd_state* state) {
    dmr_hold_no_key(opts, state);
    tyt_ap_pc4_keystream_creation(state, "0123456789ABCDEF0123456789ABCDEF", 0);
}

static void
dmr_hold_retevis_key(dsd_opts* opts, dsd_state* state) {
    dmr_hold_no_key(opts, state);
    retevis_rc2_keystream_creation(state, "0123456789ABCDEF0123456789ABCDEF", 0);
}

static void
dmr_hold_tyt_ep_key(dsd_opts* opts, dsd_state* state) {
    dmr_hold_no_key(opts, state);
    tyt_ep_aes_keystream_creation(state, "0123456789ABCDEF 0123456789ABCDEF", 0);
}

static void
dmr_hold_kenwood_key(dsd_opts* opts, dsd_state* state) {
    dmr_hold_no_key(opts, state);
    char key[] = "12345";
    ken_dmr_scrambler_keystream_creation(state, key, 0);
}

static void
dmr_hold_baofeng_key(dsd_opts* opts, dsd_state* state) {
    dmr_hold_no_key(opts, state);
    (void)baofeng_ap_pc5_keystream_creation(state, "0123456789ABCDEF0123456789ABCDEF", 0);
}

static void
dmr_hold_csi_key(dsd_opts* opts, dsd_state* state) {
    dmr_hold_no_key(opts, state);
    (void)connect_systems_ee72_key_creation(state, "0123456789ABCDEF01", 0);
}

/* -4 -H: a Hytera Basic Privacy key forced onto every frame. */
static void
dmr_hold_force_hytera_key(dsd_opts* opts, dsd_state* state) {
    dmr_hold_no_key(opts, state);
    state->M = 1;
    state->K1 = 0x0123456789ABCDEFULL;
    state->hytera_key_segments = 1U;
}

static void
dmr_hold_straight_keystream(dsd_opts* opts, dsd_state* state) {
    dmr_hold_no_key(opts, state);
    straight_mod_xor_keystream_creation(state, "49:123456789ABC80", 0);
}

/* Every key forced onto every frame plays a held slot's frames as a fresh decoder plays them, the vendor keys (-A,
   -2, -!, -@, -5, -9, --dmr-baofeng-pc5, --dmr-csi-ee72), a Hytera key under -4 and the generic -S keystream alike:
   the call need not say it is encrypted for them. The TYT Basic and Connect Systems keys key the frame before the vocoder, so this frame
   reaches it as it came; the others key it in the vocoder. */
int
test_dmr_hold_vendor_keys_play(char frame[4][24]) {
    static const struct {
        const char* name;
        void (*setup)(dsd_opts*, dsd_state*);
        int keys_in_vocoder;
    } kinds[] = {
        {"-A (AnyTone)", dmr_hold_anytone_key, 1},        {"-2 (TYT Basic)", dmr_hold_tyt_basic_key, 0},
        {"-! (TYT AP)", dmr_hold_tyt_ap_key, 1},          {"-@ (Retevis AP)", dmr_hold_retevis_key, 1},
        {"-5 (TYT EP)", dmr_hold_tyt_ep_key, 1},          {"-9 (Kenwood)", dmr_hold_kenwood_key, 1},
        {"--dmr-baofeng-pc5", dmr_hold_baofeng_key, 1},   {"--dmr-csi-ee72", dmr_hold_csi_key, 0},
        {"-4 -H (Hytera)", dmr_hold_force_hytera_key, 1}, {"-S", dmr_hold_straight_keystream, 1},
    };

    char as_it_came[49] = {0};
    int rc = expect_true("vendor keys: a fresh decoder records the frame as it came without a key",
                         dmr_hold_fresh_frame(dmr_hold_no_key, frame, as_it_came));
    char what[192];
    for (size_t k = 0; k < sizeof kinds / sizeof kinds[0]; k++) {
        char reference[49] = {0};
        DSD_SNPRINTF(what, sizeof what, "%s: a fresh decoder records the frame%s", kinds[k].name,
                     kinds[k].keys_in_vocoder ? ", keyed" : "");
        rc |= expect_true(what, dmr_hold_fresh_frame(kinds[k].setup, frame, reference)
                                    && (memcmp(reference, as_it_came, sizeof reference) != 0)
                                           == (kinds[k].keys_in_vocoder != 0));
        dsd_opts* opts = NULL;
        dsd_state* state = NULL;
        if (init_test_runtime(&opts, &state) != 0) {
            return 1;
        }
        rc |= dmr_hop_follow_then_leave(opts, state, DMR_HOP_GRANT);
        kinds[k].setup(opts, state);
        char recorded[49] = {0};
        DSD_SNPRINTF(what, sizeof what, "%s after a hop: a frame before the call says plays as on a fresh decoder",
                     kinds[k].name);
        rc |= expect_true(what, dmr_hop_record_frame(opts, state, frame, recorded) && state->mbe_slot_muted[0] == 0U
                                    && state->dmr_enc_class_held[0] == 1U
                                    && memcmp(recorded, reference, sizeof recorded) == 0);
        dmr_hop_done(opts, state);
        free_test_runtime(opts, state);
    }
    return rc;
}

/* What follows a hop on slot 1 before the frame: a PI header naming no cipher the decoder knows (ALG 0x30, zeroed),
   then a clear voice LC header. The PI says the call is encrypted with nothing to judge its frames by: they stay
   held. Its LC ends the hold. */
int
test_dmr_hold_pi_naming_no_cipher(char frame[4][24]) {
    char as_it_came[49] = {0};
    int rc = expect_true("a PI naming no cipher: a fresh decoder records the frame",
                         dmr_hold_fresh_frame(dmr_hold_no_key, frame, as_it_came));
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    rc |= dmr_hop_follow_then_leave(opts, state, DMR_HOP_GRANT);
    dmr_hold_no_key(opts, state);
    dmr_hop_pi_header_on(opts, state, 0, 0x30U);
    char recorded[49] = {0};
    rc |= expect_true("a PI naming no cipher after a hop: no ALG ID is taken", state->payload_algid == 0);
    rc |= expect_true("a PI naming no cipher after a hop: the frame stays held, not played as clear",
                      !dmr_hop_record_frame(opts, state, frame, recorded) && state->mbe_slot_muted[0] == 1U
                          && state->dmr_enc_class_held[0] == 1U);
    dmr_hop_voice_lc(opts, state, 0x00U, 0x00U, 303U);
    rc |= expect_true("a PI naming no cipher after a hop: once its LC says clear, the frame plays as it came",
                      dmr_hop_record_frame(opts, state, frame, recorded)
                          && memcmp(recorded, as_it_came, sizeof recorded) == 0);
    dmr_hop_done(opts, state);
    free_test_runtime(opts, state);
    return rc;
}

/* An embedded LC whose 5-bit checksum failed says nothing: the slot stays held. One whose check passed (a RAS
   acceptance under -F counts, CRCCorrect 1 with the slot's RAS flag) ends the hold. */
int
test_dmr_hold_failed_embedded_lc(char frame[4][24]) {
    char as_it_came[49] = {0};
    int rc = expect_true("a failed embedded LC: a fresh decoder records the frame",
                         dmr_hold_fresh_frame(dmr_hold_no_key, frame, as_it_came));
    for (int ras = 0; ras <= 1; ras++) {
        dsd_opts* opts = NULL;
        dsd_state* state = NULL;
        if (init_test_runtime(&opts, &state) != 0) {
            return 1;
        }
        rc |= dmr_hop_follow_then_leave(opts, state, DMR_HOP_GRANT);
        dmr_hold_no_key(opts, state);
        dmr_hop_lc_on(opts, state, 0, 3U, 0U, 0x00U, 0x00U, 303U);
        char recorded[49] = {0};
        rc |= expect_true("an embedded LC whose checksum failed after a hop: the frame stays held",
                          !dmr_hop_record_frame(opts, state, frame, recorded) && state->mbe_slot_muted[0] == 1U
                              && state->dmr_enc_class_held[0] == 1U);
        state->event_crc_invalid[0] = ras ? DSD_CRC_RAS_UNVERIFIED : 0U;
        dmr_hop_lc_on(opts, state, 0, 3U, 1U, 0x00U, 0x00U, 303U);
        state->event_crc_invalid[0] = 0U;
        rc |= expect_true(ras ? "a RAS-accepted embedded LC after a hop: the frame plays as it came"
                              : "a checked embedded LC after a hop: the frame plays as it came",
                          dmr_hop_record_frame(opts, state, frame, recorded)
                              && memcmp(recorded, as_it_came, sizeof recorded) == 0);
        dmr_hop_done(opts, state);
        free_test_runtime(opts, state);
    }
    return rc;
}

/* -b 70 without -4: a Basic Privacy key the call's privacy bit asks for, forced onto nothing. */
static void
dmr_hold_basic_key(dsd_opts* opts, dsd_state* state) {
    dmr_hold_force_basic_key(opts, state);
    state->M = 0;
}

/* A key that is loaded but not forced keys nothing while a slot is held: an embedded LC whose checksum failed, asking
   for Basic Privacy (FID 0x10, privacy bit), neither plays nor records the frame. Only a checked LC ends the hold,
   and the frame then plays keyed, as on a fresh decoder that heard the same LC. */
int
test_dmr_hold_failed_embedded_lc_privacy_bit(char frame[4][24]) {
    char as_it_came[49] = {0};
    int rc = expect_true("a failed Basic Privacy LC: a fresh decoder records the frame",
                         dmr_hold_fresh_frame(dmr_hold_no_key, frame, as_it_came));
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    rc |= dmr_hop_follow_then_leave(opts, state, DMR_HOP_GRANT);
    dmr_hold_basic_key(opts, state);
    char recorded[49] = {0};
    rc |= expect_true("a Basic Privacy key after a hop: the frame is held",
                      !dmr_hop_record_frame(opts, state, frame, recorded) && state->mbe_slot_muted[0] == 1U);
    dmr_hop_lc_on(opts, state, 0, 3U, 0U, 0x10U, 0x40U, 303U);
    rc |= expect_true("an embedded LC asking for Basic Privacy whose checksum failed: the frame stays held",
                      !dmr_hop_record_frame(opts, state, frame, recorded) && state->mbe_slot_muted[0] == 1U
                          && state->dmr_enc_class_held[0] == 1U);
    dmr_hop_lc_on(opts, state, 0, 3U, 1U, 0x10U, 0x40U, 303U);
    rc |= expect_true("a checked one ends the hold: the frame plays keyed",
                      dmr_hop_record_frame(opts, state, frame, recorded) && state->mbe_slot_muted[0] == 0U
                          && state->dmr_enc_class_held[0] == 0U && memcmp(recorded, as_it_came, sizeof recorded) != 0);
    dmr_hop_done(opts, state);
    free_test_runtime(opts, state);
    return rc;
}

/* A checked voice LC the decoder reads no privacy from (Tait, FID 0x58) says as much as such a call ever does: the
   frame after it plays as a fresh decoder plays it, not held. */
int
test_dmr_hold_unread_lc_shape(char frame[4][24]) {
    char as_it_came[49] = {0};
    int rc = expect_true("a Tait LC: a fresh decoder records the frame",
                         dmr_hold_fresh_frame(dmr_hold_no_key, frame, as_it_came));
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    rc |= dmr_hop_follow_then_leave(opts, state, DMR_HOP_GRANT);
    dmr_hold_no_key(opts, state);
    dmr_hop_voice_lc(opts, state, 0x58U, 0x00U, 303U);
    char recorded[49] = {0};
    rc |= expect_true("a Tait LC after a hop: the frame plays as on a fresh decoder",
                      dmr_hop_record_frame(opts, state, frame, recorded)
                          && memcmp(recorded, as_it_came, sizeof recorded) == 0);
    dmr_hop_done(opts, state);
    free_test_runtime(opts, state);
    return rc;
}

/* A checked LC in a shape the decoder reads no privacy from ends a hold on what the call says, never on what data no
   check passed left on the slot. A Kirisun voice LC header (FID 0x0A) asking for encryption ends it encrypted: with no
   key the frame is muted, not played as clear. A Tait one (FID 0x58) after an embedded Motorola LC whose checksum
   failed (FID 0x10, privacy bit) ends it as on a first landing that heard only the Tait LC: the frame plays as it came,
   not muted by the failed LC's privacy bit. */
int
test_dmr_hold_unread_lc_classifies_the_slot(char frame[4][24]) {
    char as_it_came[49] = {0};
    int rc = expect_true("an unread LC shape: a fresh decoder records the frame",
                         dmr_hold_fresh_frame(dmr_hold_no_key, frame, as_it_came));
    for (int c = 0; c < 2; c++) {
        dsd_opts* opts = NULL;
        dsd_state* state = NULL;
        if (init_test_runtime(&opts, &state) != 0) {
            return 1;
        }
        rc |= dmr_hop_follow_then_leave(opts, state, DMR_HOP_GRANT);
        dmr_hold_no_key(opts, state);
        char recorded[49] = {0};
        if (c == 0) {
            dmr_hop_voice_lc(opts, state, 0x0AU, 0x40U, 303U);
            rc |= expect_true("an encrypted Kirisun LC after a hop: the slot reads encrypted, held no more",
                              state->dmr_enc_class_held[0] == 0U && (state->dmr_so & 0x40U) != 0U);
            rc |=
                expect_true("an encrypted Kirisun LC after a hop: with no key the frame is muted, not played as clear",
                            !dmr_hop_record_frame(opts, state, frame, recorded) && state->mbe_slot_muted[0] == 1U);
        } else {
            dmr_hop_lc_on(opts, state, 0, 3U, 0U, 0x10U, 0x40U, 303U);
            dmr_hop_voice_lc(opts, state, 0x58U, 0x00U, 303U);
            rc |= expect_true("a Tait LC after a failed Motorola LC: the failed LC's FID and privacy bit go",
                              state->dmr_enc_class_held[0] == 0U && state->dmr_so == 0U && state->dmr_fid == 0U);
            rc |= expect_true("a Tait LC after a failed Motorola LC: the frame plays as it came",
                              dmr_hop_record_frame(opts, state, frame, recorded) && state->mbe_slot_muted[0] == 0U
                                  && memcmp(recorded, as_it_came, sizeof recorded) == 0);
        }
        dmr_hop_done(opts, state);
        free_test_runtime(opts, state);
    }
    return rc;
}

/* Each slot's hold is its own: only that slot's LC or PI header ends it. */
int
test_dmr_hold_per_slot(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    dmr_enc_class_hold(state);
    dmr_hop_voice_lc(opts, state, 0x00U, 0x00U, 303U);
    int rc = expect_true("slot 1's LC ends slot 1's hold only",
                         state->dmr_enc_class_held[0] == 0U && state->dmr_enc_class_held[1] == 1U);
    dmr_hop_pi_header_on(opts, state, 0, 0x21U);
    rc |= expect_true("slot 1's PI header leaves slot 2 held", state->dmr_enc_class_held[1] == 1U);
    dmr_hop_lc_on(opts, state, 1, 1U, 1U, 0x00U, 0x00U, 404U);
    rc |= expect_true("slot 2's LC ends slot 2's hold", state->dmr_enc_class_held[1] == 0U);
    dmr_enc_class_hold(state);
    dmr_hop_pi_header_on(opts, state, 1, 0x21U);
    rc |= expect_true("slot 2's PI header ends slot 2's hold only",
                      state->dmr_enc_class_held[0] == 1U && state->dmr_enc_class_held[1] == 0U);
    free_test_runtime(opts, state);
    return rc;
}

/* The single-slot decoder under trunking (-fr -T) runs a BS carrier's voice on both slots, and a voice LC header
   decoded on its own (the first sync on a freshly tuned voice channel) stays on its burst's slot. Slot 2's header ends
   slot 2's hold, never slot 1's, and its service options and classification are slot 2's: a Basic Privacy header there
   keys slot 2's voice from its first frame, as the dual-slot decoder does. */
static void
dmr_hold_mono_trunked(dsd_opts* opts, dsd_state* state) {
    opts->dmr_mono = 1;
    opts->trunk_enable = 1;
    opts->trunk_tune_enc_calls = 1;
    state->dmr_stereo = 0;
    state->dmr_ms_mode = 0;
    state->dmr_mono_slot = 1;
}

int
test_dmr_hold_mono_trunked_slot2_header(char frame[4][24]) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    dmr_hold_mono_trunked(opts, state);
    dmr_enc_class_hold(state);
    dmr_hop_lc_on(opts, state, 1, 1U, 1U, 0x00U, 0x00U, 404U);
    int rc = expect_true("-fr -T: slot 2's voice LC header ends slot 2's hold, not slot 1's",
                         state->dmr_enc_class_held[1] == 0U && state->dmr_enc_class_held[0] == 1U);
    free_test_runtime(opts, state);

    /* The dual-slot decoder hearing slot 2's Basic Privacy header with -b 70, then slot 2's frame. */
    char reference[49] = {0};
    char as_it_came[49] = {0};
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    rc |= expect_true("a fresh decoder records slot 2's frame as it came",
                      dmr_hop_record_frame_on(opts, state, 1, frame, as_it_came));
    state->K = 70ULL;
    state->basic_key_present = 1U;
    dmr_hop_lc_on(opts, state, 1, 1U, 1U, 0x10U, 0x40U, 404U);
    rc |= expect_true("the dual-slot decoder keys slot 2's frame after its BP header",
                      dmr_hop_record_frame_on(opts, state, 1, frame, reference)
                          && memcmp(reference, as_it_came, sizeof reference) != 0);
    free_test_runtime(opts, state);

    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    dmr_hold_mono_trunked(opts, state);
    state->K = 70ULL;
    state->basic_key_present = 1U;
    dmr_hop_lc_on(opts, state, 1, 1U, 1U, 0x10U, 0x40U, 404U);
    rc |= expect_true("-fr -T: slot 2's BP header sets slot 2's FID, service options and classification",
                      state->dmr_fidR == 0x10U && (state->dmr_soR & 0x40U) != 0U
                          && state->dmr_enc_class[1] == DMR_ENC_CLASS_ENC && state->dmr_so == 0U && state->dmr_fid == 0U
                          && state->dmr_enc_class[0] == DMR_ENC_CLASS_NONE);
    char recorded[49] = {0};
    rc |= expect_true("-fr -T: slot 2's first frame after its BP header decrypts as on the dual-slot decoder",
                      dmr_hop_record_frame_on(opts, state, 1, frame, recorded)
                          && memcmp(recorded, reference, sizeof recorded) == 0);
    free_test_runtime(opts, state);
    return rc;
}

/* The slot's call as the call state holds it: 1 when it is active on talkgroup @p tg. */
static int
dmr_fold_slot_call_on(const dsd_state* state, uint8_t slot, uint64_t tg) {
    dsd_call_snapshot call;
    return dsd_call_state_get(state, slot, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE
           && call.ota_target_id == tg;
}

/* An LC decoded on its own by the single-slot decoder under trunking (-fr -T), on slot 2 (currentslot 1) of a BS
   carrier whose voice that decoder runs on both slots: it stays on slot 2, as on the dual-slot decoder (docs/cli.md:
   the decoder logs the slot its bursts' CACH proved). Its call is published on slot 2 and its tag prints SLOT 2;
   slot 2's terminator ends slot 2's call, not slot 1's; and its crypto is judged by slot 2's ALG ID and key (RC4 from
   slot 2's PI header, with the slot 2 key loaded). */
int
test_dmr_mono_trunked_lc_stays_on_its_slot(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    dmr_hold_mono_trunked(opts, state);
    dmr_hop_lc_on(opts, state, 0, 1U, 1U, 0x00U, 0x00U, 303U);
    int rc = expect_true("-fr -T: slot 1's call is on slot 1", dmr_fold_slot_call_on(state, 0U, 303U));

    dsd_test_capture_stderr cap;
    if (dsd_test_capture_stderr_begin(&cap, "mono-trunked-slot2-lc") != 0) {
        free_test_runtime(opts, state);
        return 1;
    }
    dmr_hold_mono_trunked(opts, state);
    dmr_hop_lc_on(opts, state, 1, 1U, 1U, 0x00U, 0x00U, 404U);
    (void)dsd_test_capture_stderr_end(&cap);
    char log[4096];
    const int read_ok = dsd_test_capture_stderr_read(&cap, log, sizeof log) == 0;
    rc |= expect_true("-fr -T: slot 2's voice LC header prints its own slot",
                      read_ok && strstr(log, "SLOT 2") != NULL && strstr(log, "SLOT 1") == NULL);
    rc |= expect_true("-fr -T: slot 2's voice LC header publishes its call on slot 2",
                      dmr_fold_slot_call_on(state, 1U, 404U));
    rc |= expect_true("-fr -T: slot 2's voice LC header leaves slot 1's call as it was",
                      dmr_fold_slot_call_on(state, 0U, 303U));

    dmr_hold_mono_trunked(opts, state);
    dmr_hop_lc_on(opts, state, 1, 2U, 1U, 0x00U, 0x00U, 404U);
    dsd_call_snapshot ended;
    rc |= expect_true("-fr -T: slot 2's terminator ends slot 2's call",
                      dsd_call_state_get(state, 1U, &ended) > 0 && ended.phase == DSD_CALL_PHASE_ENDED);
    rc |=
        expect_true("-fr -T: slot 2's terminator leaves slot 1's call active", dmr_fold_slot_call_on(state, 0U, 303U));

    state->RR = 0x0102030405ULL;
    state->scalar_key_present[1] = 1U;
    dmr_hold_mono_trunked(opts, state);
    dmr_hop_pi_header_on(opts, state, 1, 0x21U);
    dmr_hold_mono_trunked(opts, state);
    dmr_hop_lc_on(opts, state, 1, 1U, 1U, 0x10U, 0x40U, 505U);
    dsd_call_snapshot keyed;
    rc |= expect_true("-fr -T: slot 2's encrypted call is judged by slot 2's ALG ID and key",
                      dsd_call_state_get(state, 1U, &keyed) > 0 && keyed.ota_target_id == 505U && keyed.algid == 0x21U
                          && keyed.crypto == DSD_CALL_CRYPTO_DECRYPTABLE);
    rc |= expect_true("-fr -T: slot 2's encrypted call leaves slot 1's crypto alone",
                      state->payload_algid == 0 && state->dmr_so == 0U && dmr_fold_slot_call_on(state, 0U, 303U));
    free_test_runtime(opts, state);
    return rc;
}

static long
dmr_hold_rigctl_on_cc(const dsd_opts* opts) {
    (void)opts;
    return DMR_HOP_CC;
}

/* A Basic Privacy call (FID 0x10, the privacy bit) keyed with -b 70. */
static void
dmr_hold_bp_call(dsd_opts* opts, dsd_state* state) {
    dmr_hold_no_key(opts, state);
    state->dmr_fid = 0x10U;
    state->dmr_so = 0x40U;
    state->K = 70ULL;
    state->basic_key_present = 1U;
}

/* A grant for the carrier the receiver is on (a composite control channel's own payload) leaves nothing, by the DMR
   machine's judgement, whatever the engine's reading of the tuner says (here: a rigctl session whose frequency
   dsd-neo never set). The call it keeps playing there is not held, and keeps its privacy: a clear call plays as it
   came, and a Basic Privacy call (@p bp) still decrypts with its key, as on a fresh decoder that heard it. */
static int
dmr_composite_cc_grant_case(char frame[4][24], int bp) {
    const char* what_call = bp ? "a Basic Privacy call" : "a clear call";
    char reference[49] = {0};
    char what[192];
    DSD_SNPRINTF(what, sizeof what, "a composite grant, %s: a fresh decoder records the frame", what_call);
    int rc = expect_true(what, dmr_hold_fresh_frame(bp ? dmr_hold_bp_call : dmr_hold_no_key, frame, reference));
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    opts->trunk_enable = opts->use_rigctl = 1;
    opts->audio_in_type = AUDIO_IN_NULL;
    opts->setmod_bw = 0;
    opts->trunk_tune_group_calls = 1;
    opts->trunk_hangtime = 0.0f;
    opts->rtlsdr_center_freq = 0U;
    state->trunk_cc_freq = DMR_HOP_CC;
    state->trunk_chan_map[DMR_HOP_LCN1] = DMR_HOP_CC;
    state->synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    g_rigctl_setfreq_ok = 1;
    dsd_rigctl_query_hooks_set((dsd_rigctl_query_hooks){.get_current_freq_hz = dmr_hold_rigctl_on_cc});
    dsd_trunk_tuning_requests_reset();
    dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){.tune_to_freq_request = dsd_engine_trunk_tune_to_freq_request,
                                                        .tune_to_cc_request = dsd_engine_trunk_tune_to_cc_request,
                                                        .return_to_cc_request = dsd_engine_return_to_cc_request});
    dmr_hop_clock_at(0.0);
    dmr_sm_init(opts, state);
    if (bp) {
        dmr_hold_bp_call(opts, state);
    }
    dmr_hop_csbk(opts, state, DMR_HOP_LCN1, 101U, 1001U);
    DSD_SNPRINTF(what, sizeof what, "a composite grant, %s: the machine follows it on the control channel's carrier",
                 what_call);
    rc |= expect_true(what, state->trunk_vc_freq[0] == DMR_HOP_CC);
    DSD_SNPRINTF(what, sizeof what, "a composite grant, %s: no slot's voice is held", what_call);
    rc |= expect_true(what, state->dmr_enc_class_held[0] == 0U && state->dmr_enc_class_held[1] == 0U);
    if (bp) {
        rc |= expect_true("a composite grant, a Basic Privacy call: its privacy bit and FID stay",
                          state->dmr_so == 0x40U && state->dmr_fid == 0x10U);
    }
    char recorded[49] = {0};
    DSD_SNPRINTF(what, sizeof what, "a composite grant, %s: the call it keeps plays as on a fresh decoder", what_call);
    rc |= expect_true(what, dmr_hop_record_frame(opts, state, frame, recorded)
                                && memcmp(recorded, reference, sizeof recorded) == 0);
    dsd_rigctl_query_hooks_set((dsd_rigctl_query_hooks){0});
    dmr_hop_done(opts, state);
    free_test_runtime(opts, state);
    return rc;
}

int
test_dmr_composite_cc_grant_holds_nothing(char frame[4][24]) {
    return dmr_composite_cc_grant_case(frame, 0) | dmr_composite_cc_grant_case(frame, 1);
}

/* A checked Kirisun PI header naming ALG ID 0 says the call is encrypted with no cipher the decoder knows: it forces no
   classification, so a held slot stays held rather than playing as clear. */
int
test_dmr_hold_kirisun_pi_naming_no_cipher(char frame[4][24]) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = dmr_hop_follow_then_leave(opts, state, DMR_HOP_GRANT);
    dmr_hold_no_key(opts, state);
    uint8_t pi[10] = {0x00U, 0x0AU, 0x00U, 0x11U, 0x22U, 0x33U, 0x44U, 0x00U, 0x01U, 0x2FU};
    state->currentslot = 0;
    state->lastsynctype = DSD_SYNC_DMR_BS_VOICE_POS;
    dmr_pi(opts, state, pi, 1U, 0U);
    char recorded[49] = {0};
    rc |= expect_true("a Kirisun PI with ALG ID 0 after a hop: no classification is forced",
                      state->dmr_enc_class[0] == DMR_ENC_CLASS_NONE);
    rc |= expect_true("a Kirisun PI with ALG ID 0 after a hop: the frame stays held, not played as clear",
                      !dmr_hop_record_frame(opts, state, frame, recorded) && state->mbe_slot_muted[0] == 1U
                          && state->dmr_enc_class_held[0] == 1U);
    dmr_hop_done(opts, state);
    free_test_runtime(opts, state);
    return rc;
}

/* A Hytera Enhanced PI header on slot 1 whose own checksum passed, naming ALG ID @p alg (0x02 Hytera Enhanced RC4, 0
   none), key ID 5. */
static void
dmr_hold_hytera_pi(dsd_opts* opts, dsd_state* state, uint8_t alg) {
    uint8_t pi[10] = {alg, 0x68U, 0x05U, 0x11U, 0x22U, 0x33U, 0x44U, 0x55U, 0x00U, 0x00U};
    pi[9] = dmr_hytera_checksum(pi, 9U);
    state->currentslot = 0;
    state->lastsynctype = DSD_SYNC_DMR_BS_VOICE_POS;
    dmr_pi(opts, state, pi, 0U, 0U);
}

/* A Hytera Enhanced LC on slot 1 (ALG ID @p alg, whose low six bits are its FLCO 0x02; FID 0x68, key ID 5) whose own
   checksum passed, read past the FEC failure its shape always reports. */
static void
dmr_hold_hytera_lc_alg(dsd_opts* opts, dsd_state* state, uint8_t alg) {
    uint8_t bytes[9] = {alg, 0x68U, 0x05U, 0x11U, 0x22U, 0x33U, 0x44U, 0x55U, 0x00U};
    bytes[8] = dmr_hytera_checksum(bytes, 8U);
    uint8_t bits[96];
    DSD_MEMSET(bits, 0, sizeof bits);
    for (size_t i = 0; i < sizeof bytes; i++) {
        dmr_hop_put_bits(bits, i * 8U, bytes[i], 8U);
    }
    uint32_t errors = 1U;
    state->currentslot = 0;
    state->lastsynctype = DSD_SYNC_DMR_BS_VOICE_POS;
    dmr_flco(opts, state, bits, 0U, &errors, 3U);
}

/* The Hytera Enhanced LC naming RC4 (ALG ID 0x02). */
static void
dmr_hold_hytera_lc(dsd_opts* opts, dsd_state* state) {
    dmr_hold_hytera_lc_alg(opts, state, 0x02U);
}

/* A checked PI header or Hytera Enhanced LC naming an ALG ID the decoder has no cipher for, after a hop: a Kirisun PI
   with ALG ID 0x80 and service options without the privacy bit (which the vocoder would read as clear), a DMRA PI with
   ALG ID 0x23 (no RC4, DES or AES), a Hytera Enhanced LC with ALG ID 0x42. Each keeps the slot held and trusts no MI
   chain: the frame is neither played nor recorded. */
int
test_dmr_hold_unknown_cipher(char frame[4][24]) {
    static const char* const names[] = {"a Kirisun PI with ALG ID 0x80", "a DMRA PI with ALG ID 0x23",
                                        "a Hytera LC with ALG ID 0x42"};
    int rc = 0;
    for (int c = 0; c < 3; c++) {
        dsd_opts* opts = NULL;
        dsd_state* state = NULL;
        if (init_test_runtime(&opts, &state) != 0) {
            return 1;
        }
        rc |= dmr_hop_follow_then_leave(opts, state, DMR_HOP_GRANT);
        dmr_hold_no_key(opts, state);
        if (c == 0) {
            uint8_t pi[10] = {0x80U, 0x0AU, 0x00U, 0x11U, 0x22U, 0x33U, 0x44U, 0x00U, 0x01U, 0x2FU};
            state->currentslot = 0;
            state->lastsynctype = DSD_SYNC_DMR_BS_VOICE_POS;
            dmr_pi(opts, state, pi, 1U, 0U);
        } else if (c == 1) {
            dmr_hop_pi_header_on(opts, state, 0, 0x23U);
        } else {
            dmr_hold_hytera_lc_alg(opts, state, 0x42U);
        }
        char what[160];
        DSD_SNPRINTF(what, sizeof what, "%s after a hop: the slot stays held and trusts no MI chain", names[c]);
        rc |= expect_true(what, state->dmr_enc_class_held[0] == 1U && state->dmr_crypto_pi_verified[0] == 0U);
        char recorded[49] = {0};
        DSD_SNPRINTF(what, sizeof what, "%s after a hop: the frame is not played or recorded", names[c]);
        rc |= expect_true(what, !dmr_hop_record_frame(opts, state, frame, recorded) && state->mbe_slot_muted[0] == 1U);
        dmr_hop_done(opts, state);
        free_test_runtime(opts, state);
    }
    return rc;
}

/* A Hytera Enhanced PI header naming ALG ID 0 says the call is encrypted with no cipher the decoder knows, as a DMRA or
   Kirisun one does: a held slot stays held. One naming its cipher ends the hold, and so does a Hytera Enhanced LC,
   which carries what such a PI carries (its FLCO 0x02 is its ALG ID's low six bits, so it never names ALG ID 0). */
int
test_dmr_hold_hytera_pi_and_lc(char frame[4][24]) {
    int rc = 0;
    for (int c = 0; c < 3; c++) {
        static const char* const names[] = {"a Hytera PI with ALG ID 0", "a Hytera PI naming RC4", "a Hytera LC"};
        dsd_opts* opts = NULL;
        dsd_state* state = NULL;
        if (init_test_runtime(&opts, &state) != 0) {
            return 1;
        }
        rc |= dmr_hop_follow_then_leave(opts, state, DMR_HOP_GRANT);
        dmr_hold_no_key(opts, state);
        if (c == 2) {
            dmr_hold_hytera_lc(opts, state);
        } else {
            dmr_hold_hytera_pi(opts, state, c == 0 ? 0x00U : 0x02U);
        }
        char what[160];
        DSD_SNPRINTF(what, sizeof what, "%s after a hop: the slot is %s", names[c],
                     c == 0 ? "still held" : "held no more");
        rc |= expect_true(what, state->dmr_enc_class_held[0] == (c == 0 ? 1U : 0U));
        char recorded[49] = {0};
        DSD_SNPRINTF(what, sizeof what, "%s after a hop: the frame is not played or recorded", names[c]);
        rc |= expect_true(what, !dmr_hop_record_frame(opts, state, frame, recorded) && state->mbe_slot_muted[0] == 1U);
        dmr_hop_done(opts, state);
        free_test_runtime(opts, state);
    }
    return rc;
}

/* A grant-identified call on the carrier the receiver moved to, still held: an embedded LC whose checksum failed writes
   the slot's live FID 0x10 and service options @p so, then a terminator whose check failed ends the call recoverably
   and stashes them for the heal. The next voice frame heals the call and the heal puts them back: they are still no
   check of the call's, so the frame stays held, neither played as clear nor keyed with the -b key the privacy bit asks
   for. A checked LC then ends the hold. */
static int
dmr_hold_heal_case(char frame[4][24], uint8_t so) {
    const char* how = so != 0U ? "asking for Basic Privacy" : "with no privacy bit";
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = dmr_hop_follow_then_leave(opts, state, DMR_HOP_GRANT);
    if (so != 0U) {
        dmr_hold_basic_key(opts, state);
    } else {
        dmr_hold_no_key(opts, state);
    }
    dmr_hop_clock_at(2.0);
    state->dmr_confidence_voice_open[0] = 1;
    state->dmr_confidence_voice_m[0] = dsd_decode_now_mono_s();
    dmr_sm_emit_voice_sync(opts, state, 0);
    dmr_hop_lc_on(opts, state, 0, 3U, 0U, 0x10U, so, 202U);
    dmr_hop_lc_on(opts, state, 0, 2U, 0U, 0x10U, so, 202U);
    char what[192];
    DSD_SNPRINTF(what, sizeof what, "an unverified terminator after a failed embedded LC %s: stashed, still held", how);
    rc |= expect_true(what, state->dmr_heal_valid[0] == 1U && state->dmr_enc_class_held[0] == 1U);
    char recorded[49] = {0};
    DSD_SNPRINTF(what, sizeof what, "the frame that heals the call after a failed embedded LC %s stays held", how);
    rc |= expect_true(what, !dmr_hop_record_frame(opts, state, frame, recorded) && state->mbe_slot_muted[0] == 1U
                                && state->dmr_enc_class_held[0] == 1U);
    DSD_SNPRINTF(what, sizeof what, "the heal after a failed embedded LC %s put its live FID back", how);
    rc |= expect_true(what, state->dmr_fid == 0x10U && state->dmr_heal_valid[0] == 0U);
    dmr_hop_lc_on(opts, state, 0, 3U, 1U, 0x10U, so, 202U);
    DSD_SNPRINTF(what, sizeof what, "a checked LC %s ends the hold: the frame plays", how);
    rc |= expect_true(what, dmr_hop_record_frame(opts, state, frame, recorded) && state->mbe_slot_muted[0] == 0U
                                && state->dmr_enc_class_held[0] == 0U);
    dmr_hop_done(opts, state);
    free_test_runtime(opts, state);
    return rc;
}

int
test_dmr_hold_heal_keeps_hold(char frame[4][24]) {
    return dmr_hold_heal_case(frame, 0x00U) | dmr_hold_heal_case(frame, 0x40U);
}

/* While a slot is held, two embedded LCs whose checksum failed say clear (FID 0x10, no privacy bit), which would
   establish the slot's classification as clear. The checked LC that ends the hold asks for Basic Privacy: its own
   word decides, so the frame plays keyed with the -b key, as on a fresh decoder that heard that LC, never as it came.
   The same holds after a heal restored what such LCs wrote. */
int
test_dmr_hold_ends_on_the_checked_word(char frame[4][24]) {
    char as_it_came[49] = {0};
    char reference[49] = {0};
    int rc = expect_true("the checked word: a fresh decoder records the frame",
                         dmr_hold_fresh_frame(dmr_hold_no_key, frame, as_it_came));
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    dmr_hold_basic_key(opts, state);
    dmr_hop_lc_on(opts, state, 0, 3U, 1U, 0x10U, 0x40U, 303U);
    rc |= expect_true("the checked word: a fresh decoder keys the frame after a checked Basic Privacy LC",
                      dmr_hop_record_frame(opts, state, frame, reference)
                          && memcmp(reference, as_it_came, sizeof reference) != 0);
    free_test_runtime(opts, state);
    for (int healed = 0; healed <= 1; healed++) {
        const char* how = healed ? "after a heal" : "after two failed embedded LCs";
        if (init_test_runtime(&opts, &state) != 0) {
            return 1;
        }
        rc |= dmr_hop_follow_then_leave(opts, state, DMR_HOP_GRANT);
        dmr_hold_basic_key(opts, state);
        dmr_hop_clock_at(2.0);
        state->dmr_confidence_voice_open[0] = 1;
        state->dmr_confidence_voice_m[0] = dsd_decode_now_mono_s();
        dmr_sm_emit_voice_sync(opts, state, 0);
        dmr_hop_lc_on(opts, state, 0, 3U, 0U, 0x10U, 0x00U, 303U);
        char recorded[49] = {0};
        if (healed) {
            dmr_hop_lc_on(opts, state, 0, 2U, 0U, 0x10U, 0x00U, 303U);
            rc |= expect_true("the checked word: the frame that heals the call stays held",
                              !dmr_hop_record_frame(opts, state, frame, recorded) && state->mbe_slot_muted[0] == 1U);
        } else {
            dmr_hop_lc_on(opts, state, 0, 3U, 0U, 0x10U, 0x00U, 303U);
        }
        char what[192];
        DSD_SNPRINTF(what, sizeof what, "the checked word %s: the slot reads clear, held", how);
        rc |= expect_true(what, dmr_enc_class_established_clear(state, 0U) && state->dmr_enc_class_held[0] == 1U);
        dmr_hop_lc_on(opts, state, 0, 3U, 1U, 0x10U, 0x40U, 303U);
        DSD_SNPRINTF(what, sizeof what,
                     "the checked word %s: a checked Basic Privacy LC ends the hold, the frame keyed", how);
        rc |= expect_true(what, dmr_hop_record_frame(opts, state, frame, recorded) && state->mbe_slot_muted[0] == 0U
                                    && state->dmr_enc_class_held[0] == 0U
                                    && memcmp(recorded, reference, sizeof recorded) == 0);
        dmr_hop_done(opts, state);
        free_test_runtime(opts, state);
    }
    return rc;
}

/* With encryption lockout on, an established Basic Privacy call on talkgroup 123 keyed from the keys file plays on; an
   embedded LC whose checksum failed naming talkgroup 202 (no key) with the privacy bit is no check of anything: it locks
   no talkgroup out and releases none, whatever talkgroup it names. */
int
test_dmr_enc_lockout_needs_a_checked_lc(void) {
    int rc = 0;
    for (int locked = 0; locked <= 1; locked++) {
        dsd_opts* opts = NULL;
        dsd_state* state = NULL;
        if (init_test_runtime(&opts, &state) != 0) {
            return 1;
        }
        opts->trunk_enable = 1;
        opts->trunk_tune_enc_calls = 0;
        seed_dmr_basic_privacy_call(state, 0ULL);
        if (locked) {
            (void)dsd_enc_lockout_note(state, 202U, 1, DSD_ENC_LOCKOUT_ALGID_UNKNOWN, 0);
        }
        dmr_hop_lc_on(opts, state, 0, 3U, 0U, 0x10U, locked ? 0x00U : 0x40U, 202U);
        rc |= expect_true(locked ? "lockout: an unchecked clear LC releases no talkgroup"
                                 : "lockout: an unchecked LC naming a keyless talkgroup locks nothing out",
                          dsd_enc_lockout_entry_active(state, 202U, 1) == locked);
        free_test_runtime(opts, state);
    }
    return rc;
}

/* --dmr-force-algid 0x21 (M = 0x21) on the dual-slot decoder, no key. After a carrier boundary held slot 1, an embedded
   LC whose checksum failed set the privacy bit, and the next frame installed the forced ALG ID as a fallback (0x21, key
   ID 0xFF): unverified. The call's checked clear voice LC header then ends the hold on its own word, the fallback with
   it, so its frame plays as it came; so does a checked header in a shape the decoder reads no privacy from (Tait FID
   0x58), which ends the hold as on a first landing. */
int
test_dmr_hold_checked_clear_lc_drops_the_forced_fallback(char frame[4][24]) {
    char as_it_came[49] = {0};
    int rc = expect_true("forced fallback: a fresh decoder records the frame as it came",
                         dmr_hold_fresh_frame(dmr_hold_no_key, frame, as_it_came));
    for (int tait = 0; tait <= 1; tait++) {
        dsd_opts* opts = NULL;
        dsd_state* state = NULL;
        if (init_test_runtime(&opts, &state) != 0) {
            return 1;
        }
        dmr_hold_no_key(opts, state);
        state->M = 0x21;
        dmr_enc_class_hold(state);
        dmr_hop_lc_on(opts, state, 0, 3U, 0U, 0x00U, 0x40U, 101U);
        char recorded[49] = {0};
        (void)dmr_hop_record_frame(opts, state, frame, recorded);
        const char* lc = tait ? "Tait" : "standard";
        char what[160];
        DSD_SNPRINTF(what, sizeof what, "forced fallback (%s): the held frame installed the fallback", lc);
        rc |= expect_true(what, state->payload_algid == 0x21 && state->payload_keyid == 0xFF);
        dmr_hop_lc_on(opts, state, 0, 1U, 1U, tait ? 0x58U : 0x00U, 0x00U, 101U);
        DSD_SNPRINTF(what, sizeof what, "forced fallback (%s): the checked clear header drops it", lc);
        rc |= expect_true(what, state->payload_algid == 0 && state->payload_keyid == 0);
        DSD_SNPRINTF(what, sizeof what, "forced fallback (%s): the clear call's frame plays as it came", lc);
        rc |= expect_true(what, dmr_hop_record_frame(opts, state, frame, recorded) && state->mbe_slot_muted[0] == 0U
                                    && memcmp(recorded, as_it_came, sizeof recorded) == 0);
        free_test_runtime(opts, state);
    }
    return rc;
}

/* After a carrier boundary held slot 1, a checked DMRA PI header naming ALG ID 0x23 (no cipher the decoder has) keeps
   the hold but takes the ALG ID, key ID and MI. The call's checked voice LC header then says the voice is clear: it
   ends the hold on its own word, and that unusable cipher with it, so the frame plays as it came. */
int
test_dmr_hold_checked_clear_lc_drops_an_unusable_pi_cipher(char frame[4][24]) {
    char as_it_came[49] = {0};
    int rc = expect_true("unusable PI cipher: a fresh decoder records the frame as it came",
                         dmr_hold_fresh_frame(dmr_hold_no_key, frame, as_it_came));
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    dmr_hold_no_key(opts, state);
    dmr_enc_class_hold(state);
    dmr_hop_pi_header_on(opts, state, 0, 0x23U);
    rc |= expect_true("unusable PI cipher: the PI keeps the hold and takes its ALG ID",
                      state->payload_algid == 0x23 && state->dmr_enc_class_held[0] == 1U);
    dmr_hop_lc_on(opts, state, 0, 1U, 1U, 0x00U, 0x00U, 101U);
    rc |= expect_true("unusable PI cipher: the checked clear header drops its ALG ID, key ID and MI",
                      state->payload_algid == 0 && state->payload_keyid == 0 && state->payload_mi == 0ULL);
    char recorded[49] = {0};
    rc |= expect_true("unusable PI cipher: the clear call's frame plays as it came",
                      dmr_hop_record_frame(opts, state, frame, recorded) && state->mbe_slot_muted[0] == 0U
                          && memcmp(recorded, as_it_came, sizeof recorded) == 0);
    free_test_runtime(opts, state);
    return rc;
}

/* After a carrier boundary held slot 1, a checked Kirisun PI header naming ALG ID @p alg, a cipher the decoder has
   none of, keeps the hold, takes that ALG ID and sets the Kirisun encrypted late-entry mode. The call's checked clear
   voice LC header, in Kirisun shape (FID 0x0A, whose privacy bit the decoder reads) or standard, then ends the hold on
   its own word: the ALG ID, key ID and MI go, and so does the Kirisun encrypted mode, so the clear call plays as it
   came. A checked Kirisun LC declaring encryption keeps them. */
int
test_dmr_hold_checked_clear_lc_drops_an_unusable_kirisun_cipher(char frame[4][24]) {
    char as_it_came[49] = {0};
    int rc = expect_true("unusable Kirisun cipher: a fresh decoder records the frame as it came",
                         dmr_hold_fresh_frame(dmr_hold_no_key, frame, as_it_came));
    for (int kirisun_lc = 0; kirisun_lc <= 1; kirisun_lc++) {
        dsd_opts* opts = NULL;
        dsd_state* state = NULL;
        if (init_test_runtime(&opts, &state) != 0) {
            return 1;
        }
        dmr_hold_no_key(opts, state);
        dmr_enc_class_hold(state);
        uint8_t pi[10] = {kirisun_lc ? 0x23U : 0x80U, 0x0AU, 0x00U, 0x11U, 0x22U, 0x33U, 0x44U, 0x00U, 0x01U, 0x2FU};
        state->currentslot = 0;
        state->lastsynctype = DSD_SYNC_DMR_BS_VOICE_POS;
        dmr_pi(opts, state, pi, 1U, 0U);
        const char* lc = kirisun_lc ? "Kirisun" : "standard";
        char what[160];
        DSD_SNPRINTF(what, sizeof what, "unusable Kirisun cipher (%s LC): the PI keeps the hold, its ALG ID and mode",
                     lc);
        rc |= expect_true(what, state->payload_algid != 0 && state->dmr_enc_class_held[0] == 1U
                                    && state->dmr_le_vendor[0] == DMR_LE_VENDOR_KIRISUN_ENC);
        dmr_hop_lc_on(opts, state, 0, 1U, 1U, kirisun_lc ? 0x0AU : 0x00U, 0x00U, 101U);
        DSD_SNPRINTF(what, sizeof what,
                     "unusable Kirisun cipher (%s LC): the checked clear header drops it and its mode", lc);
        rc |= expect_true(what, state->payload_algid == 0 && state->payload_keyid == 0 && state->payload_mi == 0ULL
                                    && state->dmr_le_vendor[0] != DMR_LE_VENDOR_KIRISUN_ENC);
        char recorded[49] = {0};
        DSD_SNPRINTF(what, sizeof what, "unusable Kirisun cipher (%s LC): the clear call's frame plays as it came", lc);
        rc |= expect_true(what, dmr_hop_record_frame(opts, state, frame, recorded) && state->mbe_slot_muted[0] == 0U
                                    && memcmp(recorded, as_it_came, sizeof recorded) == 0);
        free_test_runtime(opts, state);
    }
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    dmr_hold_no_key(opts, state);
    dmr_enc_class_hold(state);
    uint8_t pi[10] = {0x23U, 0x0AU, 0x00U, 0x11U, 0x22U, 0x33U, 0x44U, 0x00U, 0x01U, 0x2FU};
    state->currentslot = 0;
    state->lastsynctype = DSD_SYNC_DMR_BS_VOICE_POS;
    dmr_pi(opts, state, pi, 1U, 0U);
    dmr_hop_lc_on(opts, state, 0, 1U, 1U, 0x0AU, 0x40U, 101U);
    rc |= expect_true("unusable Kirisun cipher: a checked Kirisun LC declaring encryption keeps it and its mode",
                      state->payload_algid == 0x23 && state->dmr_le_vendor[0] == DMR_LE_VENDOR_KIRISUN_ENC);
    free_test_runtime(opts, state);
    return rc;
}

/* A grant already opened the held slot's call when a checked Kirisun PI header names ALG ID 0x23, a cipher the decoder
   has none of: the call is published encrypted. Its checked clear Kirisun LC ends the hold and drops the cipher, and
   says so to the call as well: the call reads clear with no ALG ID, and the ALG ID DMR last published for it is
   gone, so a heal after a terminator whose check failed puts no 0x23 back and the call's next frame plays. */
int
test_dmr_hold_kirisun_clear_lc_reaches_the_call(char frame[4][24]) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = dmr_hop_follow_then_leave(opts, state, DMR_HOP_GRANT);
    dmr_hold_no_key(opts, state);
    dmr_hop_clock_at(2.0);
    state->dmr_confidence_voice_open[0] = 1;
    state->dmr_confidence_voice_m[0] = dsd_decode_now_mono_s();
    dmr_sm_emit_voice_sync(opts, state, 0);
    uint8_t pi[10] = {0x23U, 0x0AU, 0x00U, 0x11U, 0x22U, 0x33U, 0x44U, 0x00U, 0x01U, 0x2FU};
    state->currentslot = 0;
    state->lastsynctype = DSD_SYNC_DMR_BS_VOICE_POS;
    dmr_pi(opts, state, pi, 1U, 0U);
    dsd_call_snapshot call;
    rc |= expect_true("Kirisun clear LC: the PI keeps the hold and the call reads encrypted",
                      state->dmr_enc_class_held[0] == 1U && dsd_call_state_get(state, 0U, &call) > 0
                          && call.crypto != DSD_CALL_CRYPTO_CLEAR);
    dmr_hop_lc_on(opts, state, 0, 3U, 1U, 0x0AU, 0x00U, 202U);
    rc |= expect_true("Kirisun clear LC: the hold ends and the cipher goes",
                      state->dmr_enc_class_held[0] == 0U && state->payload_algid == 0);
    rc |= expect_true("Kirisun clear LC: the call reads clear with no ALG ID",
                      dsd_call_state_get(state, 0U, &call) > 0 && call.crypto == DSD_CALL_CRYPTO_CLEAR
                          && call.algid == 0U);
    rc |= expect_true("Kirisun clear LC: DMR's last published ALG ID for the call is gone",
                      state->dmr_live_pub_epoch[0] != call.epoch || state->dmr_live_pub_algid[0] == 0);
    dmr_hop_lc_on(opts, state, 0, 2U, 0U, 0x0AU, 0x00U, 202U);
    char recorded[49] = {0};
    rc |= expect_true("Kirisun clear LC: after a heal the call's frame plays, no 0x23 put back",
                      dmr_hop_record_frame(opts, state, frame, recorded) && state->mbe_slot_muted[0] == 0U
                          && state->payload_algid == 0);
    dmr_hop_done(opts, state);
    free_test_runtime(opts, state);
    return rc;
}

#endif
