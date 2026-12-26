// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* ENGINE_NO_CARRIER_RESET cases: carrier and receive boundaries: tone checks, legacy rigctl steps, recordings and replay. */

#include <dsd-neo/core/access_code.h>
#include <dsd-neo/core/analog_tone.h>
#include <dsd-neo/core/audio.h>
#include <dsd-neo/core/audio_activity.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/channel_mode.h>
#include <dsd-neo/core/events.h>
#include <dsd-neo/core/file_io.h>
#include <dsd-neo/core/nxdn_channel_access.h>
#include <dsd-neo/core/nxdn_session.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/p25p2_playout.h>
#include <dsd-neo/core/power.h>
#include <dsd-neo/core/receive.h>
#include <dsd-neo/core/receive_types.h>
#include <dsd-neo/core/received_identity.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/core/talkgroup_policy.h>
#include <dsd-neo/core/time_format.h>
#include <dsd-neo/core/voice_chain.h>
#include <dsd-neo/dsp/analog_rx.h>
#include <dsd-neo/dsp/speech_agc.h>
#include <dsd-neo/engine/analog_call.h>
#include <dsd-neo/engine/channel_scan.h>
#include <dsd-neo/engine/engine.h>
#include <dsd-neo/engine/frame_processing.h>
#include <dsd-neo/engine/scan_voice_gate.h>
#include <dsd-neo/engine/trunk_tuning.h>
#include <dsd-neo/io/rtl_stream_c.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/sockets.h>
#include <dsd-neo/platform/timing.h>
#include <dsd-neo/protocol/dmr/dmr.h>
#include <dsd-neo/protocol/dmr/dmr_t3_channels.h>
#include <dsd-neo/protocol/nxdn/nxdn.h>
#include <dsd-neo/protocol/p25/p25_sm_watchdog.h>
#include <dsd-neo/protocol/p25/p25_trunk_sm.h>
#include <dsd-neo/protocol/tetra/tetra_dmo.h>
#include <dsd-neo/protocol/tetra/tetra_fec.h>
#include <dsd-neo/protocol/tetra/tetra_voice.h>
#include <dsd-neo/runtime/analog_channel.h>
#include <dsd-neo/runtime/analog_tones.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/rdio_export.h>
#include <dsd-neo/runtime/receive_policy.h>
#include <dsd-neo/runtime/rtl_stream_metrics_hooks.h>
#include <dsd-neo/runtime/scan_mode.h>
#include <dsd-neo/runtime/trunk_scan_hooks.h>
#include <dsd-neo/runtime/trunk_tuning_hooks.h>
#include <dsd-neo/runtime/udp_audio_hooks.h>

#include <math.h>
#include <mbelib-neo/mbelib.h>
#include <sndfile.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "analog_call_test_support.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "dsd-neo/io/rtl_stream_fwd.h"
#include "no_carrier_reset_fixture.h"
#include "speech_synth.h"
#include "test_support.h"
#include "tetra_state.h"
#include "tetra_voice_state.h"

#ifdef DSD_NEO_TEST_RTL_WRAP
/* A tone the analog tap published before the step. Every case that uses these helpers needs
   the RTL wrap, so they share its guard; without it they would be unused functions. */
void
seed_rx_tone_publication(dsd_state* state, int tenths) {
    state->analog_rx.carrier_open = 1;
    state->analog_rx.tone_state = DSD_ANALOG_TONE_STATE_LOCKED;
    state->analog_rx.tone_kind = DSD_ANALOG_TONE_KIND_CTCSS;
    state->analog_rx.ctcss_tenths_hz = tenths;
}

int
rx_tone_publication_cleared(const dsd_state* state, uint32_t seeded_generation) {
    return state->analog_rx.tone_state == DSD_ANALOG_TONE_STATE_INACTIVE
           && state->analog_rx.tone_kind == DSD_ANALOG_TONE_KIND_NONE && state->analog_rx.ctcss_tenths_hz == 0
           && state->analog_rx.carrier_open == 0 && state->analog_rx.generation != seeded_generation;
}

/* The legacy -Y step by rigctl on PCM input, the one radio-off builds have: a hop that lands
   clears the received tone (issue #522), and a refused one leaves the receiver -- and so its
   tone -- where they were. */
int
test_rx_tone_rigctl_scan_step(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    opts->scanner_mode = 1;
    mark_scan_list_imported(opts);
    opts->audio_in_type = AUDIO_IN_WAV;
    opts->use_rigctl = 1;
    opts->rigctl_sockfd = DSD_INVALID_SOCKET;
    opts->setmod_bw = 0;
    opts->trunk_hangtime = 1;
    // Frequencies no other case uses: engine.c caches the last rigctl tune across cases.
    state->trunk_lcn_freq[0] = 951012500;
    state->trunk_lcn_freq[1] = 952012500;
    state->lcn_freq_count = 2;
    state->lcn_freq_roll = 0;
    seed_rx_tone_publication(state, 1318);
    const uint32_t generation = state->analog_rx.generation;

    g_rigctl_setfreq_ok = 0;
    state->last_cc_sync_time = time(NULL) - 11;
    noCarrier(opts, state);
    /* The refused row is passed (issue #666): only the cursor moves. */
    rc |= expect_true("rigctl-step-refused-keeps-rx-tone",
                      state->lcn_freq_roll == 1 && state->analog_rx.tone_state == DSD_ANALOG_TONE_STATE_LOCKED
                          && state->analog_rx.ctcss_tenths_hz == 1318 && state->analog_rx.generation == generation);

    g_rigctl_setfreq_ok = 1;
    g_rigctl_setfreq_calls = 0;
    state->last_cc_sync_time = time(NULL) - 11;
    noCarrier(opts, state);
    rc |= expect_true("rigctl-step-moved",
                      g_rigctl_setfreq_calls > 0 && g_rigctl_setfreq_freq == 952012500 && state->lcn_freq_roll == 2);
    rc |= expect_true("rigctl-step-clears-rx-tone", rx_tone_publication_cleared(state, generation));
    g_rigctl_setfreq_ok = 0;
    free_test_runtime(opts, state);
    return rc;
}

/* Issue #589: the legacy rigctl leg (the untyped -Y step here, and the direct control-channel return) skips a
   frequency it sent last. What it sent describes one connection: once rigctl reconnects, the new connection's peer --
   another one, or the same one restarted -- was sent nothing, so it goes out again. -B is asked for at each step
   (through the capturing call on audio input, issue #621), and the client's record of the peer skips a repeat; that
   record is the one every writer updates (a live width, a scan's restore) and a reconnect hands over unconfirmed or
   starts afresh (RigctlRebindPeer()), so a -B some other request replaced goes out again. */
int
test_rigctl_reconnect_forgets_the_legacy_tune_cache(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    opts->scanner_mode = 1;
    mark_scan_list_imported(opts);
    opts->audio_in_type = AUDIO_IN_WAV;
    opts->use_rigctl = 1;
    opts->rigctl_sockfd = DSD_INVALID_SOCKET;
    opts->setmod_bw = 12500;
    opts->trunk_hangtime = 1;
    // A frequency no other case uses: engine.c caches the last rigctl tune across cases.
    state->trunk_lcn_freq[0] = 953012500;
    state->lcn_freq_count = 1;
    state->lcn_freq_roll = 0;
    g_rigctl_setfreq_ok = 1;
    g_rigctl_setfreq_calls = 0;
    g_rigctl_setmod_calls = 0;
    g_rigctl_rowmod_calls = 0;
    g_rigctl_rowmod_refuse = 0;

    for (int i = 0; i < 2; i++) {
        state->last_cc_sync_time = time(NULL) - 11;
        noCarrier(opts, state);
    }
    rc |= expect_true("rigctl-step-suppresses-a-repeat-on-one-connection",
                      g_rigctl_setfreq_calls == 1 && g_rigctl_rowmod_calls == 2 && g_rigctl_rowmod_bw == 12500
                          && g_rigctl_setmod_calls == 0);

    dsd_engine_rigctl_tune_cache_forget();
    state->last_cc_sync_time = time(NULL) - 11;
    noCarrier(opts, state);
    rc |= expect_true("rigctl-step-after-a-reconnect-sends-both-again",
                      g_rigctl_setfreq_calls == 2 && g_rigctl_setfreq_freq == 953012500 && g_rigctl_rowmod_calls == 3
                          && g_rigctl_rowmod_bw == 12500);
    g_rigctl_setfreq_ok = 0;
    free_test_runtime(opts, state);
    return rc;
}

/* One legacy -Y step by rigctl on PCM input: the counters are cleared, -t has run out, and the step lands unless the
   peer refuses. Returns whether the peer was asked for the next row's frequency (each step that gets that far tunes
   another row than the last one sent, so it sends one: a list of two alternates, and a refused step passes its row
   (issue #666), so a list that has refusals needs three). */
static int
legacy_rigctl_step(dsd_opts* opts, dsd_state* state) {
    g_rigctl_setfreq_calls = 0;
    g_rigctl_setmod_calls = 0;
    g_rigctl_rowmod_calls = 0;
    g_rigctl_rowmod_kind = -1;
    g_rigctl_rowmod_bw = 0;
    g_rigctl_session_marks = 0;
    g_rigctl_kindmod_calls = 0;
    g_rigctl_kindmod_kind = -1;
    g_rigctl_kindmod_bw = -1;
    state->last_cc_sync_time = time(NULL) - 11;
    noCarrier(opts, state);
    return g_rigctl_setfreq_calls > 0;
}

/* Issue #621: on the FM monitor of audio input a rigctl peer demodulates, the legacy -Y step asks for the configured
   NFM width (the passband this client sets, through the capturing call), and -B stands in once it is unset; a digital
   session asks for -B through the same capturing call, since on audio input it is the passband the peer is heard
   through, and marks it the session's too. A refusal fails the step as the -B of this leg always has. -B is asked for
   at each step, so a later -B on a digital session goes out again rather than leave the peer on the monitor's
   passband. Where the session runs the peer's own passband (-B 0, or the FM monitor with neither), the step asks for
   that (SetModulationKind() at 0, which sends the passband read before this client changed it and nothing to a peer
   back on its own or never asked), best-effort: a refusal still steps. */
int
test_legacy_rigctl_step_asks_the_configured_nfm_width(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    opts->scanner_mode = 1;
    mark_scan_list_imported(opts);
    opts->audio_in_type = AUDIO_IN_WAV;
    opts->use_rigctl = 1;
    opts->rigctl_sockfd = DSD_INVALID_SOCKET;
    opts->setmod_bw = 12000;
    opts->trunk_hangtime = 1;
    // Frequencies no other case uses: engine.c caches the last rigctl tune across cases.
    state->trunk_lcn_freq[0] = 957012500;
    state->trunk_lcn_freq[1] = 958012500;
    state->trunk_lcn_freq[2] = 958512500;
    state->lcn_freq_count = 3;
    state->lcn_freq_roll = 0;
    g_rigctl_setfreq_ok = 1;
    g_rigctl_rowmod_refuse = 0;

    /* A digital session: -B, through the capturing call, the session's. */
    rc |= expect_true("legacy-digital-sends-b", legacy_rigctl_step(opts, state) && g_rigctl_rowmod_calls == 1
                                                    && g_rigctl_rowmod_kind == DSD_ANALOG_DEMOD_FM
                                                    && g_rigctl_rowmod_bw == 12000 && g_rigctl_setmod_calls == 0
                                                    && g_rigctl_session_marks == 1);

    /* The FM monitor with a configured NFM width: that width, and no -B. */
    opts->analog_only = 1;
    opts->monitor_input_audio = 1;
    opts->analog_demod = DSD_ANALOG_DEMOD_FM;
    opts->analog_nfm_bandwidth_hz = 12500;
    rc |= expect_true("legacy-fm-asks-configured-width",
                      legacy_rigctl_step(opts, state) && g_rigctl_rowmod_calls == 1
                          && g_rigctl_rowmod_kind == DSD_ANALOG_DEMOD_FM && g_rigctl_rowmod_bw == 12500
                          && g_rigctl_setmod_calls == 0 && g_rigctl_setfreq_calls == 1);
    /* The legacy list holds no scan scope and has no leave restore: the passband is the session's (issue #621). */
    rc |= expect_true("legacy-fm-width-is-the-sessions", g_rigctl_session_marks == 1);

    /* A refused width fails the step before the frequency moves. */
    g_rigctl_rowmod_refuse = 1;
    rc |= expect_true("legacy-refused-width-fails-the-step",
                      !legacy_rigctl_step(opts, state) && g_rigctl_rowmod_calls == 1 && g_rigctl_setfreq_calls == 0
                          && state->lcn_freq_roll == 3);
    g_rigctl_rowmod_refuse = 0;

    /* Cleared: -B stands in, through the capturing call; a refusal fails the step as -B always did here. */
    opts->analog_nfm_bandwidth_hz = 0;
    rc |= expect_true("legacy-fm-b-stands-in", legacy_rigctl_step(opts, state) && g_rigctl_rowmod_calls == 1
                                                   && g_rigctl_rowmod_kind == DSD_ANALOG_DEMOD_FM
                                                   && g_rigctl_rowmod_bw == 12000 && g_rigctl_setmod_calls == 0
                                                   && g_rigctl_session_marks == 1);
    g_rigctl_rowmod_refuse = 1;
    rc |= expect_true("legacy-refused-b-fails-the-step",
                      !legacy_rigctl_step(opts, state) && g_rigctl_rowmod_calls == 1 && g_rigctl_setfreq_calls == 0);
    g_rigctl_rowmod_refuse = 0;

    /* Back on a digital session: the -B the leg sent before the monitor's passbands goes out again. */
    opts->analog_only = 0;
    opts->monitor_input_audio = 0;
    rc |= expect_true("legacy-digital-resends-b", legacy_rigctl_step(opts, state) && g_rigctl_rowmod_calls == 1
                                                      && g_rigctl_rowmod_bw == 12000 && g_rigctl_setmod_calls == 0
                                                      && g_rigctl_session_marks == 1);

    /* Without -B or a width on the FM monitor, the peer's own passband: asked for as FM at 0, which the client's record
       sends only to undo a passband this client set. */
    opts->analog_only = 1;
    opts->monitor_input_audio = 1;
    opts->setmod_bw = 0;
    rc |= expect_true("legacy-fm-peer-own-asks-the-peers-own",
                      legacy_rigctl_step(opts, state) && g_rigctl_setmod_calls == 0 && g_rigctl_rowmod_calls == 0
                          && g_rigctl_kindmod_calls == 1 && g_rigctl_kindmod_kind == DSD_ANALOG_DEMOD_FM
                          && g_rigctl_kindmod_bw == 0);
    /* ...and so does a digital session without -B; refused, the step still lands. */
    opts->analog_only = 0;
    opts->monitor_input_audio = 0;
    g_rigctl_kindmod_refuse = 1;
    rc |= expect_true("legacy-digital-without-b-asks-the-peers-own-best-effort",
                      legacy_rigctl_step(opts, state) && g_rigctl_kindmod_calls == 1
                          && g_rigctl_kindmod_kind == DSD_ANALOG_DEMOD_FM && g_rigctl_kindmod_bw == 0
                          && g_rigctl_setmod_calls == 0 && g_rigctl_setfreq_calls == 1);
    g_rigctl_kindmod_refuse = 0;
    g_rigctl_setfreq_ok = 0;
    free_test_runtime(opts, state);
    return rc;
}

/* Issue #621: a live width on the FM monitor changes the peer's passband outside the legacy leg. The leg used to keep
   its own copy of the -B it sent, which that write left stale: back on a digital session, held on the monitor in
   between, the next step took -B for applied and sent nothing, leaving the peer on the monitor's width. It now asks
   for -B at each step and the client's record of the peer, which the live write updated, decides. */
int
test_legacy_rigctl_step_resends_b_after_a_live_width(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    opts->scanner_mode = 1;
    mark_scan_list_imported(opts);
    opts->audio_in_type = AUDIO_IN_WAV;
    opts->use_rigctl = 1;
    opts->rigctl_sockfd = (dsd_socket_t)77; // a live peer for the live edit; every request to it is wrapped
    opts->setmod_bw = 12000;
    opts->trunk_hangtime = 1;
    // Frequencies no other case uses: engine.c caches the last rigctl tune across cases.
    state->trunk_lcn_freq[0] = 959012500;
    state->trunk_lcn_freq[1] = 960012500;
    state->lcn_freq_count = 2;
    state->lcn_freq_roll = 0;
    g_rigctl_setfreq_ok = 1;
    g_rigctl_rowmod_refuse = 0;

    rc |= expect_true("live-width-digital-sends-b",
                      legacy_rigctl_step(opts, state) && g_rigctl_rowmod_calls == 1 && g_rigctl_rowmod_bw == 12000);
    /* The analog monitor with a live 25 kHz width, held there (no step). */
    opts->analog_only = 1;
    opts->monitor_input_audio = 1;
    opts->analog_demod = DSD_ANALOG_DEMOD_FM;
    opts->analog_nfm_bandwidth_hz = 25000;
    g_rigctl_rowmod_calls = 0;
    rc |= expect_true("live-width-applied", dsd_engine_scan_rigctl_apply_modulation(opts, state) == 1
                                                && g_rigctl_rowmod_calls == 1 && g_rigctl_rowmod_bw == 25000);
    /* Back to digital: the next step asks for -B 12000 again. */
    opts->analog_only = 0;
    opts->monitor_input_audio = 0;
    opts->analog_nfm_bandwidth_hz = 0;
    rc |= expect_true("live-width-then-digital-resends-b",
                      legacy_rigctl_step(opts, state) && g_rigctl_rowmod_calls == 1 && g_rigctl_rowmod_bw == 12000);
    g_rigctl_setfreq_ok = 0;
    opts->rigctl_sockfd = DSD_INVALID_SOCKET;
    free_test_runtime(opts, state);
    return rc;
}

/* On an input the peer does not demodulate -- a symbol file, or an RTL-family input whose I/Q DSD-neo demodulates
   itself -- a rigctl peer only follows the frequency: the leg asks for -B as it always did, with nothing read or marked
   (issue #621 captures -B only where the peer demodulates the input). */
int
test_legacy_rigctl_step_follows_b_where_the_peer_does_not_demodulate(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    opts->scanner_mode = 1;
    mark_scan_list_imported(opts);
    opts->audio_in_type = AUDIO_IN_SYMBOL_BIN;
    opts->use_rigctl = 1;
    opts->rigctl_sockfd = DSD_INVALID_SOCKET;
    opts->setmod_bw = 12000;
    opts->trunk_hangtime = 1;
    // Frequencies no other case uses: engine.c caches the last rigctl and RTL tunes across cases.
    state->trunk_lcn_freq[0] = 961012500;
    state->trunk_lcn_freq[1] = 962012500;
    state->lcn_freq_count = 2;
    state->lcn_freq_roll = 0;
    g_rigctl_setfreq_ok = 1;
    rc |= expect_true("legacy-symbol-input-follows-b", legacy_rigctl_step(opts, state) && g_rigctl_setmod_calls == 1
                                                           && g_rigctl_setmod_bw == 12000 && g_rigctl_rowmod_calls == 0
                                                           && g_rigctl_session_marks == 0);
#ifdef USE_RADIO
    /* An RTL-family input beside the peer: the same, and the RTL front end is tuned too. */
    reset_rtl_profile_fakes();
    dsd_trunk_tuning_requests_reset();
    opts->audio_in_type = AUDIO_IN_RTL;
    state->rtl_ctx = (RtlSdrContext*)state;
    rc |= expect_true("legacy-radio-input-follows-b", legacy_rigctl_step(opts, state) && g_rigctl_setmod_calls == 1
                                                          && g_rigctl_setmod_bw == 12000 && g_rigctl_rowmod_calls == 0
                                                          && g_rigctl_session_marks == 0 && g_rtl_tune_calls == 1);
#endif
    g_rigctl_setfreq_ok = 0;
    free_test_runtime(opts, state);
    return rc;
}

/* Issue #621: the legacy leg's direct control-channel return tells a scan's request from the session's as every other
   rigctl leg does (dsd_channel_modes_rigctl_request_is_session()): with a typed -Y list configured before its first
   row's scope is entered, the -B it follows with on audio input is a scan's, not marked the session's, though the scope
   alone would call it the session's; with an untyped list it is the session's. */
int
test_legacy_rigctl_cc_return_weighs_a_typed_list(void) {
    int rc = 0;
    for (int typed = 0; typed < 2; typed++) {
        dsd_opts* opts = NULL;
        dsd_state* state = NULL;
        if (init_test_runtime(&opts, &state) != 0) {
            return 1;
        }
        dsd_trunk_tuning_requests_reset();
        opts->use_rigctl = 1;
        opts->rigctl_sockfd = DSD_INVALID_SOCKET;
        opts->audio_in_type = AUDIO_IN_WAV;
        opts->trunk_enable = 1;
        opts->scanner_mode = 1;
        mark_scan_list_imported(opts);
        opts->setmod_bw = 12500;
        if (typed) {
            rc |= expect_true("legacy-cc-return-typed-list", dsd_channel_mode_set(state, 0, DSD_SCAN_MODE_DMR) == 0);
        }
        g_rigctl_setfreq_ok = 1;
        g_rigctl_setfreq_calls = 0;
        g_rigctl_rowmod_calls = 0;
        g_rigctl_rowmod_refuse = 0;
        g_rigctl_session_marks = 0;
        opts->trunk_is_tuned = 1;
        // Frequencies no other case uses: engine.c caches the last rigctl tune across cases.
        state->trunk_cc_freq = typed ? 971012500 : 972012500;
        state->p25_cc_freq = 0;
        state->lastsynctype = DSD_SYNC_DMR_BS_DATA_POS;
        state->last_vc_sync_time = 0;
        noCarrier(opts, state);
        rc |= expect_true(typed ? "legacy-cc-return-on-a-typed-list-is-a-scans"
                                : "legacy-cc-return-on-an-untyped-list-is-the-sessions",
                          g_rigctl_setfreq_calls == 1 && g_rigctl_rowmod_calls == 1 && g_rigctl_rowmod_bw == 12500
                              && g_rigctl_session_marks == (typed ? 0 : 1));
        free_test_runtime(opts, state);
    }
    g_rigctl_setfreq_ok = 0;
    return rc;
}
#endif

#ifdef DSD_NEO_TEST_RTL_WRAP
/* What the tap publishes for an analog carrier under a tone policy (issue #527): the carrier and the verdict. */
static void
seed_tone_gate(dsd_state* state, int gate) {
    state->analog_rx.carrier_open = 1;
    state->analog_rx.gate = gate;
}

/*
 * The legacy untyped -Y (a -fA channel map with no mode column), the analog scanning people run today, stepped by
 * rigctl on PCM input, the path radio-off builds have (issue #527). A carrier the tone policy is still checking holds
 * the row while it lasts, under "Tone check", and stamps nothing; traffic it rejected moves on at the next noCarrier
 * pass, though the hangtime has long to run; the operator's hold keeps the row, muted, until it is released; and with
 * no detection running (the -8 monitor under digital decoding) no verdict is in force to step on.
 */
int
test_tone_rejection_steps_the_legacy_scan(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    opts->scanner_mode = 1;
    mark_scan_list_imported(opts);
    opts->audio_in_type = AUDIO_IN_WAV;
    opts->use_rigctl = 1;
    opts->rigctl_sockfd = DSD_INVALID_SOCKET;
    opts->setmod_bw = 0;
    opts->analog_only = 1;
    opts->monitor_input_audio = 1;
    opts->analog_demod = DSD_ANALOG_DEMOD_FM;
    opts->trunk_hangtime = 30;
    // Frequencies no other case uses: engine.c caches the last rigctl tune across cases.
    state->trunk_lcn_freq[0] = 955012500;
    state->trunk_lcn_freq[1] = 956012500;
    state->lcn_freq_count = 2;
    state->lcn_freq_roll = 0;
    g_rigctl_setfreq_ok = 1;

    seed_tone_gate(state, DSD_ANALOG_TONE_GATE_PENDING);
    state->last_cc_sync_time = time(NULL);
    noCarrier(opts, state);
    rc |= expect_true("tone-check-holds", state->lcn_freq_roll == 0);
    dsd_engine_scan_y_timing_tick(opts, state, dsd_decode_now_mono_s(), (double)time(NULL));
    rc |= expect_true("tone-check-reason", state->scan_timing.reason == (uint8_t)DSD_SCAN_STAY_TONE_PENDING);
    /* The check holds the row by its verdict alone, since it stamps no hangtime anchor: a pass with -t long run out
       keeps the row too. */
    state->last_cc_sync_time = time(NULL) - 40;
    g_rigctl_setfreq_calls = 0;
    noCarrier(opts, state);
    rc |= expect_true("tone-check-holds-past-t", g_rigctl_setfreq_calls == 0 && state->lcn_freq_roll == 0);
    seed_tone_gate(state, DSD_ANALOG_TONE_GATE_ALLOWED);
    dsd_engine_scan_y_timing_tick(opts, state, dsd_decode_now_mono_s(), (double)time(NULL));
    rc |= expect_true("allowed-carrier-reason", state->scan_timing.reason == (uint8_t)DSD_SCAN_STAY_CARRIER);

    seed_tone_gate(state, DSD_ANALOG_TONE_GATE_REJECTED);
    g_rigctl_setfreq_calls = 0;
    noCarrier(opts, state);
    rc |= expect_true("rejected-steps",
                      g_rigctl_setfreq_calls > 0 && g_rigctl_setfreq_freq == 955012500 && state->lcn_freq_roll == 1);
    /* The step ended the reception: nothing is left for the next row to step on. */
    rc |= expect_true("step-clears-verdict", state->analog_rx.gate == DSD_ANALOG_TONE_GATE_OFF);

    seed_tone_gate(state, DSD_ANALOG_TONE_GATE_REJECTED);
    state->last_cc_sync_time = time(NULL);
    state->lcn_scan_hold = 1;
    g_rigctl_setfreq_calls = 0;
    noCarrier(opts, state);
    rc |= expect_true("hold-keeps-rejected-row", g_rigctl_setfreq_calls == 0 && state->lcn_freq_roll == 1);
    state->lcn_scan_hold = 0;
    noCarrier(opts, state);
    rc |= expect_true("release-steps", g_rigctl_setfreq_calls > 0 && state->lcn_freq_roll == 2);

    /* No detection, no verdict in force: a published REJECTED from an earlier session steps nothing. */
    opts->analog_only = 0;
    seed_tone_gate(state, DSD_ANALOG_TONE_GATE_REJECTED);
    state->last_cc_sync_time = time(NULL);
    g_rigctl_setfreq_calls = 0;
    noCarrier(opts, state);
    rc |= expect_true("no-detection-no-step", g_rigctl_setfreq_calls == 0);
    g_rigctl_setfreq_ok = 0;
    free_test_runtime(opts, state);
    return rc;
}
#endif

#ifdef DSD_NEO_TEST_RTL_WRAP
/*
 * A -Y list with nowhere else to go keeps rejected traffic muted where it is, as a fixed frequency does (issue #527):
 * a one-row list, or one whose other rows are avoided, neither steps at the next pass nor once -t has run out, so the
 * reception is not ended and judged again every second. A second usable row moves it on as usual.
 */
int
test_tone_rejection_stays_on_a_single_row(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    opts->scanner_mode = 1;
    mark_scan_list_imported(opts);
    opts->audio_in_type = AUDIO_IN_WAV;
    opts->use_rigctl = 1;
    opts->rigctl_sockfd = DSD_INVALID_SOCKET;
    opts->setmod_bw = 0;
    opts->analog_only = 1;
    opts->monitor_input_audio = 1;
    opts->analog_demod = DSD_ANALOG_DEMOD_FM;
    opts->trunk_hangtime = 1;
    // Frequencies no other case uses: engine.c caches the last rigctl tune across cases.
    state->trunk_lcn_freq[0] = 957012500;
    state->trunk_lcn_freq[1] = 958012500;
    state->lcn_freq_count = 1;
    state->lcn_freq_roll = 1; /* row 0 is on air */
    g_rigctl_setfreq_ok = 1;

    seed_tone_gate(state, DSD_ANALOG_TONE_GATE_REJECTED);
    const uint32_t generation = state->analog_rx.generation;
    state->last_cc_sync_time = time(NULL) - 40;
    g_rigctl_setfreq_calls = 0;
    noCarrier(opts, state);
    noCarrier(opts, state);
    rc |= expect_true("single-row-stays", g_rigctl_setfreq_calls == 0 && state->lcn_freq_roll == 1);
    rc |= expect_true("single-row-keeps-reception", state->analog_rx.gate == DSD_ANALOG_TONE_GATE_REJECTED
                                                        && state->analog_rx.generation == generation);
    /* It stays for as long as the carrier lasts: "Carrier", with no timer, rather than a hangtime countdown that the
       carrier no longer restarts and that never steps. */
    dsd_engine_scan_y_timing_tick(opts, state, dsd_decode_now_mono_s(), (double)time(NULL));
    rc |= expect_true("single-row-reads-carrier", state->scan_timing.reason == (uint8_t)DSD_SCAN_STAY_CARRIER
                                                      && state->scan_timing.deadline_m < 0.0);

    /* A second row on the same frequency runs the same mode and policy, as every row of a list without modes does: a
       step would land there and reject the same traffic again, so it is nowhere to go either. */
    state->lcn_freq_count = 2;
    state->trunk_lcn_freq[1] = 957012500;
    noCarrier(opts, state);
    rc |= expect_true("same-frequency-row-stays", g_rigctl_setfreq_calls == 0 && state->lcn_freq_roll == 1
                                                      && state->analog_rx.gate == DSD_ANALOG_TONE_GATE_REJECTED
                                                      && state->analog_rx.generation == generation);
    state->trunk_lcn_freq[1] = 958012500;

    /* A second row the operator avoided is nowhere to go either. */
    state->lcn_freq_count = 2;
    rc |= expect_true("single-row-avoid", dsd_state_trunk_lcn_avoid_set(state, 1U, 1) == 0);
    noCarrier(opts, state);
    rc |= expect_true("avoided-row-stays", g_rigctl_setfreq_calls == 0 && state->lcn_freq_roll == 1
                                               && state->analog_rx.gate == DSD_ANALOG_TONE_GATE_REJECTED);
    (void)dsd_state_trunk_lcn_avoid_clear(state);
    noCarrier(opts, state);
    rc |= expect_true("second-row-steps",
                      g_rigctl_setfreq_calls > 0 && g_rigctl_setfreq_freq == 958012500 && state->lcn_freq_roll == 2);
    g_rigctl_setfreq_ok = 0;
    free_test_runtime(opts, state);
    return rc;
}
#endif

/* The TEST decode clock at @p ms past a fixed origin (5000 s); the real clocks are left alone. */
static void
decode_clock_at_ms(uint64_t ms) {
    dsd_decode_clock_use_test((5000ULL * 1000ULL + ms) * 1000000ULL);
}

#if defined(USE_RADIO) && defined(DSD_NEO_TEST_RTL_WRAP)
/*
 * The FSK no-sync reacquire watchdog is a decode decision, so it runs on the decode clock: a replay reaches the same
 * request at the same capture time however fast it is read. Driven through the TEST decode clock with no real time
 * passing: the gap that opened at decode +0 requests a reacquire at +11 s, not at +9 s, and the 0.75 s cooldown after
 * it is on the decode clock too: held at +11.5 s, the next request at +11.8 s.
 */
int
test_fsk_reacquire_watchdog_runs_on_the_decode_clock(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    dsd_rtl_stream_metrics_hooks hooks = {.output_kind = fake_rtl_fsk_output_kind};
    dsd_rtl_stream_metrics_hooks_set(&hooks);
    opts->audio_in_type = AUDIO_IN_RTL;
    state->rtl_ctx = (struct RtlSdrContext*)state;
    decode_clock_at_ms(0U);
    const time_t t0 = dsd_decode_time();
    const double t0_m = dsd_decode_now_mono_s();
    state->lastsynctype = DSD_SYNC_NONE;
    state->last_cc_sync_time = t0;
    state->last_cc_sync_time_m = t0_m;
    state->last_vc_sync_time = 0;
    state->last_vc_sync_time_m = 0.0;
    state->rtl_fsk_reacquire_last_sync_time = t0;
    state->rtl_fsk_reacquire_last_sync_m = t0_m;
    state->rtl_fsk_reacquire_gap_start_m = t0_m;
    state->rtl_fsk_reacquire_last_request_m = 0.0;
    g_rtl_fsk_reacquire_requests = 0;

    noCarrier(opts, state);
    rc |= expect_true("decode-clock fsk watchdog: none as the gap opens", g_rtl_fsk_reacquire_requests == 0);
    decode_clock_at_ms(9000U);
    noCarrier(opts, state);
    rc |= expect_true("decode-clock fsk watchdog: none at +9 s", g_rtl_fsk_reacquire_requests == 0);
    decode_clock_at_ms(11000U);
    noCarrier(opts, state);
    rc |= expect_true("decode-clock fsk watchdog: requests at +11 s",
                      g_rtl_fsk_reacquire_requests == 1
                          && fabs(state->rtl_fsk_reacquire_last_request_m - (t0_m + 11.0)) < 1e-6);
    decode_clock_at_ms(11500U);
    noCarrier(opts, state);
    rc |= expect_true("decode-clock fsk watchdog: cooldown holds at +11.5 s", g_rtl_fsk_reacquire_requests == 1);
    decode_clock_at_ms(11800U);
    noCarrier(opts, state);
    rc |= expect_true("decode-clock fsk watchdog: cooldown over at +11.8 s", g_rtl_fsk_reacquire_requests == 2);

    dsd_decode_clock_use_system();
    dsd_rtl_stream_metrics_hooks_set(NULL);
    free_test_runtime(opts, state);
    return rc;
}

/*
 * Issue #572: a replay left mid-run (an app-control restart or input switch, through
 * dsd_engine_decode_clock_leave_replay()) puts the decode clock back on the system clock without moving decode-mono
 * time back to the platform clock's origin, so the watchdog's stamps from the replay go on ageing. The gap that opened
 * at capture +0 requested a reacquire at +11 s on the replay's clock; right after the leave its 0.75 s cooldown still
 * holds, and 0.8 s of real time later it is over and the next request goes out. A clock that fell back to the
 * platform origin would leave both stamps ~1.8e9 s in the future, and the watchdog would never request again.
 */
int
test_fsk_reacquire_cooldown_runs_across_a_replay_leave(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    dsd_rtl_stream_metrics_hooks hooks = {.output_kind = fake_rtl_fsk_output_kind};
    dsd_rtl_stream_metrics_hooks_set(&hooks);
    opts->audio_in_type = AUDIO_IN_RTL;
    state->rtl_ctx = (struct RtlSdrContext*)state;
    dsd_decode_clock_use_replay(1788245497LL); /* 2026-09-01T06:51:37Z */
    const double t0_m = dsd_decode_now_mono_s();
    state->lastsynctype = DSD_SYNC_NONE;
    state->last_cc_sync_time = dsd_decode_time();
    state->last_cc_sync_time_m = t0_m;
    state->last_vc_sync_time = 0;
    state->last_vc_sync_time_m = 0.0;
    /* Ahead of every wall stamp the leave's rebase writes (2100-01-01), so the restamped sync stamps do not read as a
       new sync that restarts the gap: this case is about the cooldown. */
    state->rtl_fsk_reacquire_last_sync_time = (time_t)4102444800LL;
    state->rtl_fsk_reacquire_last_sync_m = t0_m;
    state->rtl_fsk_reacquire_gap_start_m = t0_m;
    state->rtl_fsk_reacquire_last_request_m = 0.0;
    g_rtl_fsk_reacquire_requests = 0;

    noCarrier(opts, state);
    rc |= expect_true("replay leave fsk watchdog: none as the gap opens", g_rtl_fsk_reacquire_requests == 0);
    dsd_decode_clock_set_media_ns(11ULL * 1000000000ULL);
    noCarrier(opts, state);
    rc |= expect_true("replay leave fsk watchdog: requests at capture +11 s", g_rtl_fsk_reacquire_requests == 1);

    dsd_engine_decode_clock_leave_replay(opts, state);
    rc |= expect_true("replay leave fsk watchdog: the decode clock is the system's",
                      dsd_decode_clock_source() == DSD_DECODE_CLOCK_SYSTEM);
    const double since_request = dsd_decode_now_mono_s() - state->rtl_fsk_reacquire_last_request_m;
    rc |= expect_true("replay leave fsk watchdog: the request is not in the future", since_request >= 0.0);
    rc |= expect_true("replay leave fsk watchdog: and was just now", since_request < 0.5);
    noCarrier(opts, state);
    rc |= expect_true("replay leave fsk watchdog: cooldown holds right after the leave",
                      g_rtl_fsk_reacquire_requests == 1);
    dsd_sleep_ms(800U);
    noCarrier(opts, state);
    rc |= expect_true("replay leave fsk watchdog: cooldown over 0.8 s after the leave",
                      g_rtl_fsk_reacquire_requests == 2);

    dsd_decode_clock_use_system();
    dsd_rtl_stream_metrics_hooks_set(NULL);
    free_test_runtime(opts, state);
    return rc;
}
#endif

/* The files a per-call WAV directory holds: the newest sidecar's name, and every name, for cleanup. */
typedef struct {
    const char* dir;
    char sidecar[DSD_TEST_PATH_MAX];
    int sidecars;
} replay_leave_listing;

static int
replay_leave_find_sidecar(const char* name, void* user) {
    replay_leave_listing* listing = (replay_leave_listing*)user;
    const size_t len = strlen(name);
    if (len > 5U && strcmp(name + len - 5U, ".json") == 0) {
        listing->sidecars++;
        (void)dsd_test_path_join(listing->sidecar, sizeof listing->sidecar, listing->dir, name);
    }
    return 0;
}

static int
replay_leave_remove_file(const char* name, void* user) {
    char path[DSD_TEST_PATH_MAX];
    if (dsd_test_path_join(path, sizeof path, (const char*)user, name) == 0) {
        (void)remove(path);
    }
    return 0;
}

/*
 * Issue #673: leaving a replay mid-run (an app-control stream restart or input switch) ends the calls decoded on it and
 * closes their per-call recordings while decode time is still the capture's. The capture here is dated ahead of the
 * device's clock, and per-call WAV was switched on 2 s into the call, so the WAV holds only what followed: its
 * rdio-scanner sidecar starts when the recording did, on the capture's clock. Closed after the clock was back on the
 * system's, the open stamp would have been pulled back to now, behind the call's own start, and the sidecar would
 * have claimed the call's first 2 s.
 */
int
test_replay_leave_exports_recordings_on_the_capture_clock(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    char dir[DSD_TEST_PATH_MAX];
    if (!dsd_test_mkdtemp(dir, sizeof dir, "dsdneo_replay_leave_rdio")) {
        DSD_FPRINTF(stderr, "replay leave export: dsd_test_mkdtemp failed\n");
        free_test_runtime(opts, state);
        return 1;
    }
    DSD_SNPRINTF(opts->wav_out_dir, sizeof opts->wav_out_dir, "%s", dir);
    opts->rdio_mode = DSD_RDIO_MODE_DIRWATCH;
    opts->dmr_stereo_wav = 1;
    const time_t capture_s = (time_t)4102444800LL; /* 2100-01-01T00:00:00Z, ahead of any device clock */
    dsd_decode_clock_use_replay((int64_t)capture_s);

    dsd_call_observation observation = {0};
    observation.protocol = DSD_SYNC_DMR_BS_VOICE_POS;
    observation.slot = 0U;
    observation.kind = DSD_CALL_KIND_GROUP_VOICE;
    observation.ota_target_id = 1201U;
    observation.policy_target_id = 1201U;
    observation.ota_source_id = 42U;
    int rc = expect_true("replay leave export: the call begins",
                         dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN) == 1);
    dsd_event_sync_slot(opts, state, 0U);

    /* 2 s in, per-call WAV is switched on, stamped as svc_enable_per_call_wav() stamps it, and records 1 s. */
    dsd_decode_clock_set_media_ns(2ULL * 1000000000ULL);
    opts->wav_out_f = open_wav_file(opts->wav_out_dir, opts->wav_out_file, sizeof opts->wav_out_file, 8000, 0);
    opts->wav_out_open_time = dsd_decode_time();
    static const short silence[8000] = {0};
    rc |= expect_true("replay leave export: the recording opens and records",
                      opts->wav_out_f != NULL && sf_write_short(opts->wav_out_f, silence, 8000) == 8000);
    dsd_decode_clock_set_media_ns(3ULL * 1000000000ULL);
    rc |= expect_true("replay leave export: the call goes on",
                      dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_CONTINUE) == 0);
    dsd_event_sync_slot(opts, state, 0U);

    /* The stream is stopped to restart it. */
    dsd_engine_decode_clock_leave_replay(opts, state);
    rc |= expect_true("replay leave export: the decode clock is the system's",
                      dsd_decode_clock_source() == DSD_DECODE_CLOCK_SYSTEM);
    rc |= expect_true("replay leave export: the call's row is committed on the capture's clock",
                      state->event_history_s[0].Event_History_Items[1].event_start_time == capture_s);

    replay_leave_listing listing;
    DSD_MEMSET(&listing, 0, sizeof listing);
    listing.dir = dir;
    (void)dsd_dir_list(dir, replay_leave_find_sidecar, &listing);
    rc |= expect_true("replay leave export: the recording is exported once", listing.sidecars == 1);
    char body[2048] = {0};
    FILE* f = listing.sidecars == 1 ? fopen(listing.sidecar, "rb") : NULL;
    if (f != NULL) {
        body[fread(body, 1, sizeof body - 1U, f)] = '\0';
        (void)fclose(f);
    }
    char want[64];
    DSD_SNPRINTF(want, sizeof want, "\"start_time\": %lld,", (long long)capture_s + 2LL);
    rc |= expect_true("replay leave export: the sidecar starts when the recording did", strstr(body, want) != NULL);
    DSD_SNPRINTF(want, sizeof want, "\"stop_time\": %lld,", (long long)capture_s + 3LL);
    rc |= expect_true("replay leave export: and stops 1 s later", strstr(body, want) != NULL);

    if (opts->wav_out_f != NULL) {
        opts->wav_out_f = close_wav_file(opts->wav_out_f);
    }
    (void)dsd_dir_list(dir, replay_leave_remove_file, dir);
    (void)dsd_test_rmdir(dir);
    dsd_decode_clock_use_system();
    free_test_runtime(opts, state);
    return rc;
}

/* The per-call recordings a WAV directory holds: the newest published one's name, and how many are still TEMP_. */
typedef struct {
    char name[DSD_TEST_PATH_MAX];
    int published;
    int temp;
} replay_leave_recordings;

static int
replay_leave_find_recording(const char* name, void* user) {
    replay_leave_recordings* found = (replay_leave_recordings*)user;
    if (strstr(name, "TEMP") != NULL) {
        found->temp++;
    } else if (strstr(name, ".wav") != NULL) {
        found->published++;
        DSD_SNPRINTF(found->name, sizeof found->name, "%s", name);
    }
    return 0;
}

/*
 * Issue #637: leaving a replay mid-run closes an NFM call's per-call recording with the call, against the row it is
 * committing and on the capture's clock. Left open, the next carrier boundary closed it against the slot's emptied
 * row: the recording lost the capture's date, its NFM system and its service name.
 */
int
test_replay_leave_closes_the_nfm_recording(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    char dir[DSD_TEST_PATH_MAX];
    if (!dsd_test_mkdtemp(dir, sizeof dir, "dsdneo_replay_leave_nfm")) {
        DSD_FPRINTF(stderr, "replay leave nfm: dsd_test_mkdtemp failed\n");
        free_test_runtime(opts, state);
        return 1;
    }
    DSD_SNPRINTF(opts->wav_out_dir, sizeof opts->wav_out_dir, "%s", dir);
    opts->dmr_stereo_wav = 1;
    opts->analog_only = 1;
    opts->monitor_input_audio = 1;
    opts->audio_in_type = AUDIO_IN_RTL;
    /* A radio input's analog calls need a squelch above the startup default (issue #667 D2). */
    opts->rtl_squelch_mode = DSD_SQUELCH_MODE_LEVEL;
    opts->rtl_squelch_level = dsd_squelch_level_from_sql(-60.0);
    int rc = expect_true("replay leave nfm: the tone-name rule parses",
                         dsd_receive_names_parse("--tone-name '141.3=Traveler'", &opts->receive.names, NULL, 0) == 0);
    rc |= expect_true("replay leave nfm: tone detection runs", dsd_analog_tone_detection_active(opts));
    const time_t capture_s = (time_t)4102444800LL; /* 2100-01-01T00:00:00Z, ahead of any device clock */
    dsd_decode_clock_use_replay((int64_t)capture_s);
    state->analog_rx.carrier_open = 1;
    state->analog_rx.tone_state = DSD_ANALOG_TONE_STATE_LOCKED;
    state->analog_rx.tone_kind = DSD_ANALOG_TONE_KIND_CTCSS;
    state->analog_rx.ctcss_tenths_hz = 1413;
    float block[960];
    for (int i = 0; i < 960; i++) {
        block[i] = 2000.0f; /* Monitor blocks use signed-16 PCM units in floats. */
    }
    /* A reception is a call once it ran DSD_ANALOG_CALL_MIN_MS (issue #667): 20 ms blocks on the capture's clock, from
       0.1 s in, so the call starts in the capture's first second. */
    for (int i = 0; i < DSD_ANALOG_CALL_MIN_MS / 20; i++) {
        dsd_decode_clock_set_media_ns(100000000ULL + (uint64_t)(i + 1) * 20000000ULL);
        dsd_test_analog_call_feed(opts, state, block, 960, 48000, 1);
    }
    rc |= expect_true("replay leave nfm: the call is on", dsd_engine_analog_call_active(state));

    /* The stream is stopped to restart it; the carrier boundary after it finds nothing left to close. */
    dsd_engine_decode_clock_leave_replay(opts, state);
    rc |= expect_true("replay leave nfm: the call ended with the replay", !dsd_engine_analog_call_active(state));
    dsd_test_analog_call_feed(opts, state, block, 960, 48000, 0);
    const Event_History* row = &state->event_history_s[0].Event_History_Items[1];
    rc |= expect_true("replay leave nfm: the row is committed on the capture's clock and named",
                      row->event_start_time == capture_s && strcmp(row->service_label, "Traveler") == 0);

    replay_leave_recordings found;
    DSD_MEMSET(&found, 0, sizeof found);
    (void)dsd_dir_list(dir, replay_leave_find_recording, &found);
    char date[16];
    (void)dsd_format_local_datetime(capture_s, DSD_LOCAL_DATETIME_DATE_COMPACT, date, sizeof date);
    rc |= expect_true("replay leave nfm: one recording is published", found.published == 1 && found.temp == 0);
    rc |= expect_true("replay leave nfm: under the capture's date", strncmp(found.name, date, strlen(date)) == 0);
    rc |= expect_true("replay leave nfm: as NFM, named by its tone",
                      dsd_test_nfm_recording_name_is(found.name, "850000000", "CTCSS_141.3", "Traveler"));

    (void)dsd_dir_list(dir, replay_leave_remove_file, dir);
    (void)dsd_test_rmdir(dir);
    dsd_decode_clock_use_system();
    free_test_runtime(opts, state);
    return rc;
}

/*
 * Issue #773 D7: a talkgroup row with stream=off and recording on. The call is recorded and its recording published as
 * usual, but it is not exported to rdio-scanner: the replay leave that ends the call closes the recording against the
 * row the event layer judged, and no sidecar is written (the API upload shares the one export call).
 */
int
test_stream_off_recording_is_kept_but_not_exported(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    char dir[DSD_TEST_PATH_MAX];
    if (!dsd_test_mkdtemp(dir, sizeof dir, "dsdneo_stream_off_rdio")) {
        DSD_FPRINTF(stderr, "stream off export: dsd_test_mkdtemp failed\n");
        free_test_runtime(opts, state);
        return 1;
    }
    DSD_SNPRINTF(opts->wav_out_dir, sizeof opts->wav_out_dir, "%s", dir);
    opts->rdio_mode = DSD_RDIO_MODE_DIRWATCH;
    opts->dmr_stereo_wav = 1;
    const time_t capture_s = (time_t)4102444800LL;
    dsd_decode_clock_use_replay((int64_t)capture_s);

    dsd_tg_policy_entry row;
    int rc =
        expect_true("stream off export: the row is made",
                    dsd_tg_policy_make_exact_entry(1201U, "A", "NO STREAM", DSD_TG_POLICY_SOURCE_IMPORTED, &row) == 0);
    row.audio = 1U;
    row.record = 1U;
    row.stream = 0U;
    rc |= expect_true("stream off export: the row is loaded", dsd_tg_policy_append_exact(state, &row) == 0);

    dsd_call_observation observation = {0};
    observation.protocol = DSD_SYNC_DMR_BS_VOICE_POS;
    observation.slot = 0U;
    observation.kind = DSD_CALL_KIND_GROUP_VOICE;
    observation.ota_target_id = 1201U;
    observation.policy_target_id = 1201U;
    observation.ota_source_id = 42U;
    rc |= expect_true("stream off export: the call begins",
                      dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN) == 1);
    dsd_event_sync_slot(opts, state, 0U);
    opts->wav_out_f = open_wav_file(opts->wav_out_dir, opts->wav_out_file, sizeof opts->wav_out_file, 8000, 0);
    opts->wav_out_open_time = dsd_decode_time();
    static const short silence[8000] = {0};
    rc |= expect_true("stream off export: the recording opens and records",
                      opts->wav_out_f != NULL && sf_write_short(opts->wav_out_f, silence, 8000) == 8000);
    dsd_decode_clock_set_media_ns(1ULL * 1000000000ULL);
    rc |= expect_true("stream off export: the call goes on",
                      dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_CONTINUE) == 0);
    dsd_event_sync_slot(opts, state, 0U);

    dsd_engine_decode_clock_leave_replay(opts, state);
    rc |= expect_true("stream off export: the call's row is committed",
                      state->event_history_s[0].Event_History_Items[1].target_id == 1201U);

    replay_leave_recordings found;
    DSD_MEMSET(&found, 0, sizeof found);
    (void)dsd_dir_list(dir, replay_leave_find_recording, &found);
    rc |= expect_true("stream off export: the recording is published", found.published == 1);
    replay_leave_listing listing;
    DSD_MEMSET(&listing, 0, sizeof listing);
    listing.dir = dir;
    (void)dsd_dir_list(dir, replay_leave_find_sidecar, &listing);
    rc |= expect_true("stream off export: no rdio-scanner sidecar is written", listing.sidecars == 0);

    if (opts->wav_out_f != NULL) {
        opts->wav_out_f = close_wav_file(opts->wav_out_f);
    }
    (void)dsd_dir_list(dir, replay_leave_remove_file, dir);
    (void)dsd_test_rmdir(dir);
    dsd_decode_clock_use_system();
    free_test_runtime(opts, state);
    return rc;
}

/* The manufacturer and branding a Hytera XPT control channel leaves on the state, and the checked XPT brand its
   received identity record notes (which selects the 16-bit address layout). */
static void
seed_xpt_identity(dsd_state* state) {
    state->dmr_mfid = 0x68;
    DSD_SNPRINTF(state->dmr_branding, sizeof state->dmr_branding, "%s", "  Hytera");
    DSD_SNPRINTF(state->dmr_branding_sub, sizeof state->dmr_branding_sub, "%s", "XPT ");
    dsd_rxid_note_dmr_brand(state, "Hytera XPT");
}

static int
xpt_identity_intact(const dsd_state* state) {
    return state->dmr_mfid == 0x68 && strcmp(state->dmr_branding, "  Hytera") == 0
           && strcmp(state->dmr_branding_sub, "XPT ") == 0;
}

static void
put_bits(uint8_t* bits, size_t at, uint32_t value, size_t width) {
    for (size_t i = 0; i < width; i++) {
        bits[at + i] = (uint8_t)((value >> (width - 1U - i)) & 1U);
    }
}

/*
 * Decode a standard group Preamble CSBK (opcode 61, feature set 0) to target 0x123456 from source 0x0ABCDE. Returns
 * the address width it printed: 24 as the standard reads it, 16 as an XPT site's short addresses read it (the low 16
 * bits of each: 0x3456, 0xBCDE), or 0 when neither line appeared.
 */
static int
preamble_csbk_address_bits(dsd_opts* opts, dsd_state* state) {
    uint8_t bits[256] = {0};
    uint8_t bytes[48] = {0};
    bytes[0] = 0x3DU;
    bytes[1] = 0x00U;
    put_bits(bits, 0U, bytes[0], 8U);
    put_bits(bits, 8U, bytes[1], 8U);
    bits[17] = 1U;
    put_bits(bits, 32U, 0x123456U, 24U);
    put_bits(bits, 56U, 0x0ABCDEU, 24U);
    dsd_test_capture_stderr cap;
    if (dsd_test_capture_stderr_begin(&cap, "preamble-csbk") != 0) {
        return -1;
    }
    dmr_cspdu(opts, state, bits, bytes, 1U, 0U);
    (void)dsd_test_capture_stderr_end(&cap);
    char log[4096];
    if (dsd_test_capture_stderr_read(&cap, log, sizeof log) != 0) {
        return -1;
    }
    if (strstr(log, "Source: 703710 - Target: 1193046") != NULL) {
        return 24;
    }
    if (strstr(log, "Source: 48350 - Target: 13398") != NULL) {
        return 16;
    }
    return 0;
}

/*
 * The DMR stale-follow clear is a decode decision: a control channel quiet for more than 10 s of decode time forgets
 * the manufacturer and branding it announced, so a replay forgets them at the same capture time however fast it is
 * read. Driven through the TEST decode clock with no real time passing, on a trunked setup that follows no voice
 * channel (nothing to preserve): the XPT identity stands at decode +10 s and is gone at +11 s. The address layout is
 * no branding: it follows the carrier's checked trunking system in the received identity record only while that is
 * fresh, so after the no-carrier pass a Preamble CSBK reads the standard 24-bit addresses until fresh evidence.
 */
int
test_dmr_stale_follow_clear_runs_on_the_decode_clock(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    opts->trunk_enable = 1;
    opts->trunk_is_tuned = 0;
    decode_clock_at_ms(0U);
    seed_xpt_identity(state);
    rc |=
        expect_true("stale-follow: an XPT site reads 16-bit addresses", preamble_csbk_address_bits(opts, state) == 16);
    state->last_cc_sync_time = dsd_decode_time();
    state->last_cc_sync_time_m = dsd_decode_now_mono_s();
    state->last_vc_sync_time = 0;
    state->last_vc_sync_time_m = 0.0;

    decode_clock_at_ms(10000U);
    noCarrier(opts, state);
    rc |= expect_true("stale-follow: +10 s keeps the XPT identity", xpt_identity_intact(state));
    decode_clock_at_ms(11000U);
    noCarrier(opts, state);
    rc |= expect_true("stale-follow: +11 s clears manufacturer and branding",
                      state->dmr_mfid == -1 && state->dmr_branding[0] == '\0' && state->dmr_branding_sub[0] == '\0');
    rc |= expect_true("stale-follow: then a Preamble CSBK reads 24-bit addresses",
                      preamble_csbk_address_bits(opts, state) == 24);

    dsd_decode_clock_use_system();
    free_test_runtime(opts, state);
    return rc;
}

/*
 * The conventional control for the case above: without trunking, noCarrier() drops the branding at every pass
 * whatever the clock says, while the manufacturer id still waits out more than 10 s of decode time since the last
 * control-channel sync. The input may be an external scanner's, which moves to another channel with no carrier
 * boundary the decoder sees: the XPT record the pass leaves stale selects no 16-bit layout.
 */
int
test_dmr_mfid_clear_runs_on_the_decode_clock_without_trunking(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    opts->trunk_enable = 0;
    decode_clock_at_ms(0U);
    seed_xpt_identity(state);
    state->last_cc_sync_time = dsd_decode_time();
    state->last_cc_sync_time_m = dsd_decode_now_mono_s();

    noCarrier(opts, state);
    rc |= expect_true("conventional: branding cleared at every pass",
                      state->dmr_branding[0] == '\0' && state->dmr_branding_sub[0] == '\0');
    rc |= expect_true("conventional: the stale XPT record selects no 16-bit layout",
                      preamble_csbk_address_bits(opts, state) == 24);
    rc |= expect_true("conventional: manufacturer kept at +0 s", state->dmr_mfid == 0x68);
    decode_clock_at_ms(10000U);
    noCarrier(opts, state);
    rc |= expect_true("conventional: manufacturer kept at +10 s", state->dmr_mfid == 0x68);
    decode_clock_at_ms(11000U);
    noCarrier(opts, state);
    rc |= expect_true("conventional: manufacturer cleared at +11 s", state->dmr_mfid == -1);

    dsd_decode_clock_use_system();
    free_test_runtime(opts, state);
    return rc;
}

/*
 * Issue #575: dmr_color_code, dpmr_color_code and nxdn_last_ran are read as the code of the carrier being decoded, so
 * a carrier boundary forgets them (16, -1 and (unsigned)-1, as initState() leaves them). DMR MS mode has no confidence
 * relock to rewrite the colour code: a call opens before its embedded code decodes, and a failed QR(16,7,6) decode
 * writes nothing, so the previous carrier's value would label the next call. The NXDN SACCH writes the RAN only once
 * the transmission is confirmed, and confirmation restarts at every no-carrier pass, so a call opening on its FACCH1
 * VCALL would read the previous transmission's RAN. The resets run in noCarrier() and in
 * dsd_engine_reset_no_carrier_state(), the reset channel_scan_commit() runs on a -Y row change. Trunk scan keeps the
 * DMR colour code with the DMR confidence lock, and the RAN, which its per-target snapshot saves and restores.
 */
/*
 * Issue #575: a confirmation gate's evidence is per-transmission, and the no-carrier pass restarts every gate so that
 * the next carrier proves itself again. A carrier boundary reaches the next carrier without that pass (an accepted
 * tune, a source change, a replay's recorded retune), so it restarts them itself, as it drops the DMR gate's lock with
 * the colour code: the calls it ended were the transmissions that evidence vouched for. It also moves the carrier
 * count the buffering decoders watch.
 */
int
test_carrier_boundary_restarts_the_evidence(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    state->nxdn_confirmed = 1;
    state->nxdn_confirm_weak_streak = 1;
    state->dpmr_confirmed = 1;
    state->dpmr_cch_evidence = 1;
    state->dpmr_cch_evidence_symbolcnt = 99U;
    state->dstar_confirmed = 1;
    state->m17_confirmed = 1;
    state->provoice_confirmed = 1;
    state->ysf_fich_confirmed = 1;
    state->p25_p1_nid_evidence = 1;
    state->p25_p1_nid_evidence_symbolcnt = 99U;
    state->tdma_carrier = 1U;
    state->x2tdma_corroborated = 1U;
    const uint32_t carrier_seq = state->carrier_seq;
    /* The speech decoders' error rate stands for what they hold of the carrier left's voice. */
    state->prev_mp->errorRate = 0.5F;
    state->prev_mp2->errorRate = 0.5F;

    dsd_engine_carrier_boundary(opts, state, DSD_CARRIER_BOUNDARY_TUNE, 0);

    rc |= expect_true("speech: the boundary restarts both slots' decoders",
                      state->prev_mp->errorRate < 0.1F && state->prev_mp2->errorRate < 0.1F);
    rc |= expect_true("evidence: the boundary restarts the NXDN gate",
                      state->nxdn_confirmed == 0 && state->nxdn_confirm_weak_streak == 0);
    rc |= expect_true("evidence: the boundary restarts the dPMR gate and its CCH evidence",
                      state->dpmr_confirmed == 0 && state->dpmr_cch_evidence == 0
                          && state->dpmr_cch_evidence_symbolcnt == 0U);
    rc |= expect_true("evidence: the boundary restarts the D-STAR gate", state->dstar_confirmed == 0);
    rc |= expect_true("evidence: the boundary restarts the M17 gate", state->m17_confirmed == 0);
    rc |= expect_true("evidence: the boundary restarts the ProVoice gate", state->provoice_confirmed == 0);
    rc |= expect_true("evidence: the boundary restarts the YSF FICH verdict", state->ysf_fich_confirmed == 0);
    rc |= expect_true("evidence: the boundary forgets the X2-TDMA transmission's corroboration",
                      state->x2tdma_corroborated == 0U);
    rc |= expect_true("evidence: the boundary drops the Phase 1 NID's evidence",
                      state->p25_p1_nid_evidence == 0 && state->p25_p1_nid_evidence_symbolcnt == 0U);
    rc |= expect_true("evidence: the boundary moves the carrier count", state->carrier_seq == carrier_seq + 1U);
    /* The next carrier proves on its own that it is two-slot TDMA: the Monitor's second-slot strip is not kept for
       it on the strength of the carrier left. */
    rc |= expect_true("evidence: the boundary forgets the two-slot TDMA verdict", state->tdma_carrier == 0U);
    /* A trunk-scan target switch, which crosses no boundary, forgets it the same way. */
    state->tdma_carrier = 1U;
    dsd_engine_forget_carrier_decoding(opts, state);
    rc |= expect_true("evidence: a target switch forgets the two-slot TDMA verdict", state->tdma_carrier == 0U);

    free_test_runtime(opts, state);
    return rc;
}

/* Issue #661: a capture never spans carriers. The boundary closes both MBE captures, so what the next carrier carries
   starts its own. */
int
test_carrier_boundary_closes_mbe_captures(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    FILE* left = tmpfile();
    FILE* right = tmpfile();
    if (!left || !right) {
        if (left) {
            (void)fclose(left);
        }
        if (right) {
            (void)fclose(right);
        }
        free_test_runtime(opts, state);
        return 1;
    }
    opts->mbe_out_f = left;
    opts->mbe_out = 1;
    opts->mbe_out_fR = right;
    opts->mbe_outR = 1;

    dsd_engine_carrier_boundary(opts, state, DSD_CARRIER_BOUNDARY_TUNE, 0);

    rc |= expect_true("capture: the boundary closes slot 1's", opts->mbe_out_f == NULL && opts->mbe_out == 0);
    rc |= expect_true("capture: the boundary closes slot 2's", opts->mbe_out_fR == NULL && opts->mbe_outR == 0);
    if (opts->mbe_out_f != NULL) {
        (void)fclose(opts->mbe_out_f);
        opts->mbe_out_f = NULL;
    }
    if (opts->mbe_out_fR != NULL) {
        (void)fclose(opts->mbe_out_fR);
        opts->mbe_out_fR = NULL;
    }
    free_test_runtime(opts, state);
    return rc;
}

/* Issue #637: a receive policy edit leaves the P25 Phase 2 playout of the calls it still admits alone, so their queued
   frames keep their pairing: a names-only edit drains nothing, and rejecting slot 2 discards slot 2's queue only. */
int
test_receive_boundary_keeps_admitted_p25p2_playout(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    stage_p25p2_frame(opts, state);
    dsd_p25p2_playout_stage(opts, state, 0, 1, 2U, NULL);
    const dsd_call_observation slot2 = {.protocol = DSD_SYNC_P25P2_POS,
                                        .slot = 1U,
                                        .kind = DSD_CALL_KIND_GROUP_VOICE,
                                        .ota_target_id = 200U,
                                        .policy_target_id = 200U};
    (void)dsd_call_state_observe(state, &slot2, DSD_CALL_BOUNDARY_BEGIN);
    state->p25_crypto_state[1] = DSD_P25_CRYPTO_CLEAR;
    state->p25_p2_audio_allowed[1] = 1;
    state->currentslot = 1;
    dsd_p25p2_playout_stage(opts, state, 1, 0, 3U, NULL);
    state->currentslot = 0;
    const int level0 = dsd_p25p2_playout_level(state, 0);
    const int level1 = dsd_p25p2_playout_level(state, 1);
    rc |= expect_true("p2-boundary: both slots queue audio", level0 > level1 && level1 > 0);

    rc |= expect_true("p2-boundary: names parsed",
                      dsd_receive_names_parse("--slot-name '1=Dispatch'", &opts->receive.names, NULL, 0) == 0);
    dsd_engine_receive_policy_boundary(opts, state, 0);
    rc |= expect_true("p2-boundary: a names-only edit drains nothing",
                      g_p25p2_blocks == 0 && dsd_p25p2_playout_level(state, 0) == level0
                          && dsd_p25p2_playout_level(state, 1) == level1);

    opts->receive.filters[DSD_RECEIVE_SLOT].enabled = 1;
    opts->receive.filters[DSD_RECEIVE_SLOT].block.bits[0] = UINT64_C(1) << 2; /* --slot-block 2 */
    dsd_engine_receive_policy_boundary(opts, state, 0);
    dsd_call_snapshot call;
    rc |= expect_true("p2-boundary: the rejected slot 2 call ends with its queue",
                      dsd_call_state_get(state, 1U, &call) > 0 && call.phase != DSD_CALL_PHASE_ACTIVE
                          && dsd_p25p2_playout_level(state, 1) == 0);
    rc |= expect_true("p2-boundary: the admitted slot 1 keeps its queue",
                      g_p25p2_blocks == 0 && dsd_p25p2_playout_level(state, 0) == level0
                          && dsd_call_state_get(state, 0U, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE);
    DSD_MEMSET(&opts->receive, 0, sizeof(opts->receive));
    dsd_p25p2_playout_reset(state, -1);
    dsd_udp_audio_hooks_set((dsd_udp_audio_hooks){0});
    free_test_runtime(opts, state);
    return rc;
}

/* Issue #637: a receive policy edit that rejects one DMR slot's call closes that call's MBE capture only: the other
   slot's admitted call carries on, so its recording is not split by the unrelated slot's policy change. */
int
test_receive_boundary_closes_only_rejected_capture(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    FILE* left = tmpfile();
    FILE* right = tmpfile();
    if (!left || !right) {
        if (left) {
            (void)fclose(left);
        }
        if (right) {
            (void)fclose(right);
        }
        free_test_runtime(opts, state);
        return 1;
    }
    state->dmr_color_code = 7U;
    for (uint8_t slot = 0; slot < 2U; slot++) {
        const dsd_call_observation voice = {
            .protocol = DSD_SYNC_DMR_BS_VOICE_POS, .slot = slot, .kind = DSD_CALL_KIND_GROUP_VOICE, .ota_target_id = 9};
        (void)dsd_call_state_observe(state, &voice, DSD_CALL_BOUNDARY_BEGIN);
    }
    opts->mbe_out_f = left;
    opts->mbe_out = 1;
    opts->mbe_out_fR = right;
    opts->mbe_outR = 1;
    opts->receive.filters[DSD_RECEIVE_SLOT].enabled = 1;
    opts->receive.filters[DSD_RECEIVE_SLOT].block.bits[0] = UINT64_C(1) << 2; /* --slot-block 2 */

    dsd_engine_receive_policy_boundary(opts, state, 0);

    dsd_call_snapshot call;
    rc |= expect_true("capture: the rejected slot 2 call ends",
                      dsd_call_state_get(state, 1U, &call) > 0 && call.phase != DSD_CALL_PHASE_ACTIVE);
    rc |= expect_true("capture: the admitted slot 1 call carries on",
                      dsd_call_state_get(state, 0U, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE);
    rc |= expect_true("capture: slot 1's capture stays open", opts->mbe_out_f == left && opts->mbe_out == 1);
    rc |= expect_true("capture: slot 2's capture closes", opts->mbe_out_fR == NULL && opts->mbe_outR == 0);
    if (opts->mbe_out_f != NULL) {
        (void)fclose(opts->mbe_out_f);
        opts->mbe_out_f = NULL;
    }
    if (opts->mbe_out_fR != NULL) {
        (void)fclose(opts->mbe_out_fR);
        opts->mbe_out_fR = NULL;
    }
    DSD_MEMSET(&opts->receive, 0, sizeof(opts->receive));
    free_test_runtime(opts, state);
    return rc;
}

/*
 * Issue #575: a carrier boundary between frames leaves every multi-frame assembly the decoders keep in dsd_state
 * half-built, and the next carrier's next piece can complete it: an NXDN SACCH superframe whose fourth segment passes its
 * own CRC publishes the carrier left's talkgroup and source at the new frequency, and confirms the new carrier on it.
 * The boundary drops each assembly that can publish an identity or a code, as the no-carrier pass does: the NXDN SACCH
 * superframe and alias blocks, the DMR data blocks, short LC fragments, embedded LC, late-entry MI and talker alias, the
 * P25 MAC fragments and talker aliases, the dPMR superframe part, the M17 LSF chunks, packet and signature, and the
 * YSF text.
 */
int
test_carrier_boundary_discards_partial_assemblies(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    for (int part = 0; part < 3; part++) {
        DSD_MEMSET(state->nxdn_sacch_frame_segment[part], 0, sizeof(state->nxdn_sacch_frame_segment[part]));
        state->nxdn_sacch_frame_segcrc[part] = 0;
    }
    state->nxdn_part_of_frame = 2;
    state->nxdn_alias_prop.seen_mask = 3;
    state->nxdn_alias_prop.fragment[0][0] = 'A';
    state->nxdn_alias_arib_total_segments = 3;
    state->nxdn_alias_arib_seen_mask = 1;
    state->nxdn_alias_arib_segments[0][0] = 7;
    DSD_MEMSET(state->dmr_cach_fragment, 0, sizeof(state->dmr_cach_fragment));
    state->dmr_cach_counter = 2;
    state->data_block_counter[0] = 3;
    state->data_header_valid[0] = 1;
    state->dmr_embedded_signalling[0][1][0] = 1;
    state->late_entry_mi_fragment[0][1][0] = 5U;
    state->dmr_le_vendor[0] = DMR_LE_VENDOR_HYTERA_ENH;
    state->dmr_le_vendor[1] = DMR_LE_VENDOR_KIRISUN_ENC;
    state->dmr_pi_precall_rx[0] = state->dmr_pi_precall_rx[1] = 3U;
    state->dmr_pi_precall_algid[1] = 0x21U;
    state->dmr_pi_precall_kid[1] = 0x05U;
    state->dmr_crypto_pi_verified[0] = state->dmr_crypto_pi_verified[1] = 1U;
    state->dmr_vc_ref_state[1] = 2U;
    state->dmr_le_candidate_valid[0] = 1U;
    state->dmr_le_frag_mask[1] = 0x1EU;
    state->dmr_voice_sync_run = 3U;
    state->dmr_alias_format[0] = 1;
    state->dmr_alias_block_len[0] = 4;
    state->dmr_alias_char_size[0] = 7;
    state->dmr_alias_block_segment[0][0][0][0] = 1;
    DSD_SNPRINTF(state->generic_talker_alias[0], sizeof(state->generic_talker_alias[0]), "%s", "OLD ALIAS");
    DSD_MEMSET(state->p25_mac_frag, 0x5A, sizeof(state->p25_mac_frag));
    DSD_MEMSET(state->p25_apx_alias_rx, 0x5A, sizeof(state->p25_apx_alias_rx));
    DSD_MEMSET(state->p25_l3h_alias_phase1, 0x5A, sizeof(state->p25_l3h_alias_phase1));
    DSD_MEMSET(state->p25_l3h_alias_talker, 0x5A, sizeof(state->p25_l3h_alias_talker));
    opts->dPMR_next_part_of_superframe = 2;
    state->m17_lsf[0] = 1;
    state->m17_pkt[0] = 1;
    state->m17_pbc_ct = 3;
    state->m17_signature[0] = 1;
    state->m17_signature_received_mask = 3;
    state->m17_signature_complete = 1;
    state->ysf_txt[0][0] = 'T';
    /* Phase 2: the ESS_B a 2V burst would decode, and the crypto of the call that ended. */
    state->ess_b[0][0] = 1;
    state->ess_b_llr[0][0] = 900;
    state->fourv_counter[0] = 2;
    state->payload_algid = 0x84;
    state->payload_keyid = 0x1234;
    state->payload_miP = 0x0102030405060708ULL;
    state->nxdn_payload_mi = 0x1122334455667788ULL; /* an NXDN call's received IV */
    state->nxdn_iv_on_air = 1U;
    state->nxdn_session.active = 1U; /* its session, the IV that waits for the next, and its cipher */
    DSD_MEMSET(state->nxdn_session.stream, 0x5A, sizeof(state->nxdn_session.stream));
    dsd_nxdn_session_hold_iv(state, 0x1122334455667788ULL);
    nxdn_cipher_force(state, 2U);

    dsd_engine_carrier_boundary(opts, state, DSD_CARRIER_BOUNDARY_TUNE, 0);

    int nxdn_cleared = state->nxdn_part_of_frame == 0;
    for (int part = 0; part < 4; part++) {
        nxdn_cleared &= state->nxdn_sacch_frame_segcrc[part] == 1 && state->nxdn_sacch_frame_segment[part][0] == 1;
    }
    rc |= expect_true("assemblies: the boundary drops the NXDN SACCH superframe", nxdn_cleared);
    rc |= expect_true("assemblies: the boundary drops the NXDN alias blocks",
                      state->nxdn_alias_prop.seen_mask == 0 && state->nxdn_alias_prop.fragment[0][0] == 0
                          && state->nxdn_alias_arib_total_segments == 0 && state->nxdn_alias_arib_seen_mask == 0
                          && state->nxdn_alias_arib_segments[0][0] == 0);
    rc |= expect_true("assemblies: the boundary drops the DMR short LC fragments and data blocks",
                      state->dmr_cach_fragment[0][0] == 1 && state->dmr_cach_counter == 0
                          && state->data_block_counter[0] == 1 && state->data_header_valid[0] == 0);
    rc |= expect_true("assemblies: the boundary drops the DMR embedded LC and late-entry MI",
                      state->dmr_embedded_signalling[0][1][0] == 0 && state->late_entry_mi_fragment[0][1][0] == 0U);
    /* Issue #657: the calls end at the boundary, and with them each slot's vendor late-entry mode. */
    rc |= expect_true("assemblies: the boundary drops the DMR vendor late-entry modes",
                      state->dmr_le_vendor[0] == DMR_LE_VENDOR_NONE && state->dmr_le_vendor[1] == DMR_LE_VENDOR_NONE);
    /* As does a PI held for the call a lost voice LC header would have opened. */
    rc |= expect_true("assemblies: the boundary drops the DMR pre-call PI crypto",
                      state->dmr_pi_precall_rx[0] == 0U && state->dmr_pi_precall_rx[1] == 0U
                          && state->dmr_pi_precall_algid[1] == 0U && state->dmr_pi_precall_kid[1] == 0U);
    /* Issue #729: and the slots' superframe chains, late-entry pieces, polarity run and PI-checked identifiers, whose ALG
       and key id the boundary just cleared: left, they would refuse the next carrier's SB identifiers. */
    rc |= expect_true("assemblies: the boundary drops the DMR voice crypto continuity",
                      state->dmr_crypto_pi_verified[0] == 0U && state->dmr_crypto_pi_verified[1] == 0U
                          && state->dmr_vc_ref_state[1] == 0U && state->dmr_le_candidate_valid[0] == 0U
                          && state->dmr_le_frag_mask[1] == 0U && state->dmr_voice_sync_run == 0U);
    rc |= expect_true("assemblies: the boundary drops the DMR talker alias and the alias shown",
                      state->dmr_alias_format[0] == 0 && state->dmr_alias_block_len[0] == 0
                          && state->dmr_alias_char_size[0] == 0 && state->dmr_alias_block_segment[0][0][0][0] == 0
                          && state->generic_talker_alias[0][0] == '\0');
    const unsigned char* mac = (const unsigned char*)state->p25_mac_frag;
    const unsigned char* apx = (const unsigned char*)state->p25_apx_alias_rx;
    const unsigned char* l3h = (const unsigned char*)state->p25_l3h_alias_phase1;
    rc |= expect_true("assemblies: the boundary drops the P25 MAC fragments and talker aliases",
                      mac[0] == 0 && apx[0] == 0 && l3h[0] == 0 && state->p25_l3h_alias_talker[0].transmission == 0U
                          && state->p25_l3h_alias_talker[1].confirmed[0] == '\0');
    rc |=
        expect_true("assemblies: the boundary drops the dPMR superframe part", opts->dPMR_next_part_of_superframe == 0);
    rc |= expect_true("assemblies: the boundary drops the M17 LSF chunks, packet and signature",
                      state->m17_lsf[0] == 0 && state->m17_pkt[0] == 0 && state->m17_pbc_ct == 0
                          && state->m17_signature[0] == 0 && state->m17_signature_received_mask == 0
                          && state->m17_signature_complete == 0);
    rc |= expect_true("assemblies: the boundary drops the YSF text", state->ysf_txt[0][0] == 0);
    rc |= expect_true("assemblies: the boundary drops the Phase 2 ESS_B and marks it the carrier left's",
                      state->ess_b[0][0] == 0 && state->ess_b_llr[0][0] == 0 && state->fourv_counter[0] == 0
                          && state->p25_p2_ess_b_stale[0] == 1U && state->p25_p2_ess_b_stale[1] == 1U);
    rc |= expect_true("assemblies: the boundary drops the ended call's P25 crypto",
                      state->payload_algid == 0 && state->payload_keyid == 0 && state->payload_miP == 0ULL);
    rc |= expect_true("assemblies: the boundary drops the NXDN working register and its received IV",
                      state->nxdn_payload_mi == 0ULL && state->nxdn_iv_on_air == 0U);
    rc |= expect_true("assemblies: the boundary drops the NXDN cipher session and the IV that waits",
                      state->nxdn_session.active == 0U && state->nxdn_session.iv_waits == 0U);
    rc |= expect_true("assemblies: the boundary erases the NXDN key stream",
                      state->nxdn_session.stream[0] == 0U && state->nxdn_session.stream[195] == 0U);
    rc |= expect_true("assemblies: a DES call's cipher is not the next carrier's",
                      state->nxdn_cipher_type == 0 && state->nxdn_cipher_class == 0U);

    /* A stream gap drops the session too, but the carrier is the same one: its call's cipher stands. */
    state->nxdn_session.active = 1U;
    nxdn_cipher_force(state, 2U);
    dsd_engine_forget_carrier_decoding(opts, state);
    rc |= expect_true("assemblies: a gap on the carrier drops the session and keeps the cipher",
                      state->nxdn_session.active == 0U && state->nxdn_cipher_type == 2);

    /* A scrambled call's cipher needs no IV and stays, as it did. */
    nxdn_cipher_force(state, 1U);
    dsd_engine_carrier_boundary(opts, state, DSD_CARRIER_BOUNDARY_TUNE, 0);
    rc |= expect_true("assemblies: a scrambled call's cipher stays", state->nxdn_cipher_type == 1);

    free_test_runtime(opts, state);
    return rc;
}

/* Discussion #900 B7: an MBC is consecutive bursts on one carrier, so the no-carrier reset (noCarrier() and the shared
   reset a -Y row change runs) ends the one being assembled on either slot: a continuation after it joins nothing. */
int
test_no_carrier_reset_disarms_the_mbc_assembly(void) {
    int rc = 0;
    for (int path = 0; path < 2; path++) {
        dsd_opts* opts = NULL;
        dsd_state* state = NULL;
        if (init_test_runtime(&opts, &state) != 0) {
            return 1;
        }
        state->dmr_mbc_armed[0] = 1U;
        state->dmr_mbc_armed[1] = 1U;
        if (path == 0) {
            noCarrier(opts, state);
        } else {
            dsd_engine_reset_no_carrier_state(opts, state);
        }
        rc |= expect_true(path == 0 ? "noCarrier disarms both slots' MBC" : "the shared reset disarms both slots' MBC",
                          state->dmr_mbc_armed[0] == 0U && state->dmr_mbc_armed[1] == 0U);
        free_test_runtime(opts, state);
    }
    return rc;
}

/*
 * Issue #574: the no-carrier reset drops the audio staged for the DMR stereo mixes, and with it each slot's fresh-media
 * mark. The first mix of the next DMR loop, a skipped burst's with nothing decoded yet, plays the zeroed buffers and must
 * not stamp audible audio for media the reset threw away; media staged after it stamps as ever. noCarrier() runs the
 * shared reset, dsd_engine_reset_no_carrier_state(), which a -Y row change also runs on its own.
 */
int
test_no_carrier_reset_discards_the_dmr_mix_media(void) {
    int rc = 0;
    dsd_audio_activity_arm();
    for (int path = 0; path < 2; path++) {
        for (int floating_point = 1; floating_point >= 0; floating_point--) {
            dsd_opts* opts = NULL;
            dsd_state* state = NULL;
            if (init_test_runtime(&opts, &state) != 0) {
                return 1;
            }
            opts->audio_out = 1;
            opts->audio_out_type = 8;
            opts->floating_point = floating_point;
            opts->pulse_digi_out_channels = 2;
            opts->slot1_on = 1;
            opts->slot2_on = 1;
            const unsigned int media = DSD_DMR_MIX_MEDIA_SHORT;
            dsd_audio_dmr_mix_media_staged(0, media);
            dsd_audio_dmr_mix_media_staged(1, media);

            if (path == 0) {
                noCarrier(opts, state);
            } else {
                dsd_engine_reset_no_carrier_state(opts, state);
            }

            state->synctype = DSD_SYNC_DMR_BS_VOICE_POS;
            char tag[128];
            const char* reset = path == 0 ? "noCarrier" : "the shared reset";
            // Both output formats play DMR through SS3 (#652).
            const char* mix = floating_point ? "SS3 (-y)" : "SS3";
            uint64_t stamp = 0U;
            dsd_audio_activity_reset();
            playSynthesizedVoiceSS3(opts, state);
            dsd_audio_activity_read(&stamp, NULL);
            DSD_SNPRINTF(tag, sizeof(tag), "dmr mix media: %s %s after %s stamps nothing", mix, "mix", reset);
            rc |= expect_true(tag, stamp == 0U);

            dsd_audio_dmr_mix_media_staged(0, media);
            dsd_audio_activity_reset();
            playSynthesizedVoiceSS3(opts, state);
            dsd_audio_activity_read(&stamp, NULL);
            DSD_SNPRINTF(tag, sizeof(tag), "dmr mix media: %s stamps media staged after %s", mix, reset);
            rc |= expect_true(tag, stamp != 0U);
            free_test_runtime(opts, state);
        }
    }
    dsd_audio_activity_reset();
    return rc;
}

/* Quiet speech through both slots' voice chains, as decoded speech: enough for each slot's speech AGC to commit and
   lift its gain. */
static int
teach_voice_level(const dsd_opts* opts, dsd_state* state) {
    enum { TEACH = 3 * 8000 };

    static float speech[TEACH];
    dsd_test_speech_params sp;
    dsd_test_speech_defaults(&sp, 41U);
    sp.level_dbfs = -45.0;
    if (dsd_test_synth_speech(speech, TEACH, 8000, &sp) != 0) {
        return 1;
    }
    const dsd_voice_frame_info learn = {(uint8_t)DSD_VOICE_MEDIA_SPEECH, 1U, 1U, 0U};
    float frame[DSD_VOICE_FRAME_SAMPLES];
    for (int slot = 0; slot < 2; slot++) {
        for (int off = 0; off + DSD_VOICE_FRAME_SAMPLES <= TEACH; off += DSD_VOICE_FRAME_SAMPLES) {
            DSD_MEMCPY(frame, speech + off, sizeof frame);
            dsd_voice_chain_run(opts, state, slot, frame, &learn);
        }
    }
    return 0;
}

/* Both slots' speech AGCs hold what @p before held (a copy taken with snapshot_voice_level()). */
static int
voice_level_kept(const dsd_state* state, const dsd_speech_agc_learned before[2]) {
    for (int slot = 0; slot < 2; slot++) {
        const dsd_speech_agc* agc = dsd_voice_level_agc(state, slot);
        /* The clocks a frame moves aside, the learned state is what it was. */
        if (!agc || agc->learned.commits != before[slot].commits || agc->learned.steps != before[slot].steps
            || agc->learned.run_len != before[slot].run_len
            || fabsf(agc->learned.gain_db - before[slot].gain_db) > 1e-6f
            || fabsf(agc->learned.atten_db - before[slot].atten_db) > 1e-6f
            || fabsf(agc->learned.power - before[slot].power) > 1e-12f
            || fabsf(agc->learned.noise_floor_db - before[slot].noise_floor_db) > 1e-6f) {
            return 0;
        }
    }
    return 1;
}

static void
snapshot_voice_level(const dsd_state* state, dsd_speech_agc_learned out[2]) {
    for (int slot = 0; slot < 2; slot++) {
        const dsd_speech_agc* agc = dsd_voice_level_agc(state, slot);
        if (agc) {
            out[slot] = agc->learned;
        } else {
            DSD_MEMSET(&out[slot], 0, sizeof out[slot]);
        }
    }
}

/* Both slots' speech AGCs are back at the start gain with nothing learned. */
static int
voice_level_started_over(const dsd_state* state) {
    for (int slot = 0; slot < 2; slot++) {
        const dsd_speech_agc* agc = dsd_voice_level_agc(state, slot);
        if (!agc || agc->learned.commits != 0 || fabsf(agc->learned.gain_db - DSD_VOICE_LEVEL_START_GAIN_DB) > 1e-6f) {
            return 0;
        }
    }
    return 1;
}

/* One DC frame of @p level through @p slot's chain as concealment (nothing learns from it): its last sample. */
static float
voice_level_probe(const dsd_opts* opts, dsd_state* state, int slot, float level) {
    float frame[DSD_VOICE_FRAME_SAMPLES];
    for (int n = 0; n < DSD_VOICE_FRAME_SAMPLES; n++) {
        frame[n] = level;
    }
    const dsd_voice_frame_info info = {(uint8_t)DSD_VOICE_MEDIA_CONCEALED, 1U, 1U, 0U};
    dsd_voice_chain_run(opts, state, slot, frame, &info);
    return frame[DSD_VOICE_FRAME_SAMPLES - 1];
}

/*
 * Issue #652: the no-carrier pass reset the digital output gain in float output (-y) only, to the -g setting. One gain
 * stage serves both formats now (issue #653), and its speech level (issue #518) is the slot's reception's: the
 * no-carrier pass, a fade, keeps what both slots' speech AGCs learned in either format (the next frames' transmission
 * decides), and a fixed gain playing when the carrier fades is the -g multiplier on both slots before and after it.
 */
int
test_no_carrier_keeps_the_digital_gain_in_either_format(void) {
    int rc = 0;
    for (int floating_point = 0; floating_point <= 1; floating_point++) {
        for (int fixed = 0; fixed <= 1; fixed++) {
            dsd_opts* opts = NULL;
            dsd_state* state = NULL;
            if (init_test_runtime(&opts, &state) != 0) {
                return 1;
            }
            opts->floating_point = floating_point;
            opts->use_hpf_d = 0;
            opts->audio_gain = 0.0f;
            opts->audio_gainR = 0.0f;
            rc |= expect_true("no carrier: the speech material", teach_voice_level(opts, state) == 0);
            char tag[128];
            if (fixed) {
                opts->audio_gain = 50.0f;
                opts->audio_gainR = 50.0f;
                for (int slot = 0; slot < 2; slot++) {
                    DSD_SNPRINTF(tag, sizeof(tag), "no carrier: %s fixed: slot %d plays x50 before the pass",
                                 floating_point ? "-y" : "s16", slot + 1);
                    rc |= expect_true(tag, fabsf(voice_level_probe(opts, state, slot, 100.0f) - 5000.0f) < 1e-3f);
                }
            }
            dsd_speech_agc_learned before[2];
            snapshot_voice_level(state, before);

            noCarrier(opts, state);

            DSD_SNPRINTF(tag, sizeof(tag), "no carrier: %s %s: the speech level keeps what it learned",
                         floating_point ? "-y" : "s16", fixed ? "fixed" : "auto");
            rc |= expect_true(tag, before[0].commits > 0 && before[1].commits > 0 && voice_level_kept(state, before));
            DSD_SNPRINTF(tag, sizeof(tag), "no carrier: %s %s: the setting stays", floating_point ? "-y" : "s16",
                         fixed ? "fixed" : "auto");
            rc |= expect_true(tag, fabsf(opts->audio_gain - (fixed ? 50.0f : 0.0f)) < 1e-6f
                                       && fabsf(opts->audio_gainR - (fixed ? 50.0f : 0.0f)) < 1e-6f);
            if (fixed) {
                for (int slot = 0; slot < 2; slot++) {
                    DSD_SNPRINTF(tag, sizeof(tag), "no carrier: %s fixed: slot %d plays x50 after the pass",
                                 floating_point ? "-y" : "s16", slot + 1);
                    rc |= expect_true(tag, fabsf(voice_level_probe(opts, state, slot, 100.0f) - 5000.0f) < 1e-3f);
                }
            } else {
                /* The next frame plays at the gain the slot learned, not at the start gain. */
                const dsd_speech_agc* agc = dsd_voice_level_agc(state, 0);
                const float want =
                    agc ? 100.0f * powf(10.0f, (agc->learned.gain_db + agc->learned.atten_db) / 20.0f) : 0.0f;
                DSD_SNPRINTF(tag, sizeof(tag), "no carrier: %s auto: the next frame plays at the learned gain",
                             floating_point ? "-y" : "s16");
                rc |=
                    expect_true(tag, want > 140.0f && fabsf(voice_level_probe(opts, state, 0, 100.0f) - want) < 0.05f);
            }
            free_test_runtime(opts, state);
        }
    }
    return rc;
}

/* Issue #518: the digital voice level is the carrier's reception. Every carrier boundary that leaves the carrier (a
   tune, a source or input change, a scan step, a replay retune) starts both slots' speech AGCs over at the start gain;
   a stream gap stays on the carrier and keeps them, so a resumed transmission plays on at its level. */
int
test_carrier_boundaries_start_the_voice_level_over(void) {
    static const dsd_carrier_boundary_kind k_leaving[] = {
        DSD_CARRIER_BOUNDARY_TUNE,      DSD_CARRIER_BOUNDARY_SOURCE,        DSD_CARRIER_BOUNDARY_INPUT_SWITCH,
        DSD_CARRIER_BOUNDARY_SCAN_STEP, DSD_CARRIER_BOUNDARY_REPLAY_RETUNE,
    };
    int rc = 0;
    for (size_t i = 0; i <= sizeof(k_leaving) / sizeof(k_leaving[0]); i++) {
        dsd_opts* opts = NULL;
        dsd_state* state = NULL;
        if (init_test_runtime(&opts, &state) != 0) {
            return 1;
        }
        opts->use_hpf_d = 0;
        opts->audio_gain = 0.0f;
        opts->audio_gainR = 0.0f;
        rc |= expect_true("voice level boundary: the speech material", teach_voice_level(opts, state) == 0);
        dsd_speech_agc_learned before[2];
        snapshot_voice_level(state, before);
        rc |= expect_true("voice level boundary: both slots learned", before[0].commits > 0 && before[1].commits > 0);
        char tag[128];
        if (i < sizeof(k_leaving) / sizeof(k_leaving[0])) {
            dsd_engine_carrier_boundary(opts, state, k_leaving[i], 0);
            DSD_SNPRINTF(tag, sizeof(tag), "voice level boundary kind %d: both slots start over", (int)k_leaving[i]);
            rc |= expect_true(tag, voice_level_started_over(state));
        } else {
            dsd_engine_carrier_boundary(opts, state, DSD_CARRIER_BOUNDARY_STREAM_GAP, 0);
            rc |= expect_true("voice level boundary: a stream gap keeps both slots", voice_level_kept(state, before));
        }
        free_test_runtime(opts, state);
    }
    return rc;
}

/* A TETRA speech decoder that plays quiet running speech, 240 samples per frame, whatever the bits say: the voice chain
   learns from it as from a talker. */
enum { TETRA_SPEECH_SAMPLES = 4 * 8000 };

static float g_tetra_speech[TETRA_SPEECH_SAMPLES];
static size_t g_tetra_speech_at;

static void*
tetra_speech_alloc(void) {
    return &g_tetra_speech_at;
}

static void
tetra_speech_reset(void* decoder) {
    (void)decoder;
}

static void
tetra_speech_release(void* decoder) {
    (void)decoder;
}

static int
tetra_speech_decode(void* decoder, const uint8_t* bits, int bad_frame, int16_t* pcm) {
    (void)decoder;
    (void)bits;
    (void)bad_frame;
    for (int i = 0; i < TETRA_VOICE_FRAME_SAMPLES; i++) {
        pcm[i] = (int16_t)lrintf(g_tetra_speech[g_tetra_speech_at]);
        g_tetra_speech_at = (g_tetra_speech_at + 1U) % TETRA_SPEECH_SAMPLES;
    }
    return 0;
}

/* Direct-mode speech from @p source to 1234 on the carrier: @p bursts full slots, two speech frames each. */
static void
tetra_dmo_speech(dsd_opts* opts, dsd_state* state, uint32_t source, int bursts) {
    tetra_state_t* ts = tetra_st(state);
    ts->tdma_valid = 1; /* the clock a BSCH set */
    ts->tn = 1;
    ts->dmo = 1;
    ts->dmo_crypt = TETRA_DMO_CRYPT_CLEAR;
    ts->calls.dmo.active = 1;
    ts->calls.dmo.dst = 1234;
    ts->calls.dmo.src = source;
    uint8_t full[TETRA_SPEECH_FULL_BITS];
    for (int i = 0; i < TETRA_SPEECH_FULL_BITS; i++) {
        full[i] = (uint8_t)((i * 5) & 1);
    }
    for (int b = 0; b < bursts; b++) {
        tetra_voice_full_slot(opts, state, full, 1);
    }
}

/* Issue #518, end to end through the engine: a TETRA stream gap (the engine's STREAM_GAP boundary) inside one
   transmission keeps the speech level the slot learned, because TETRA counts it the same transmission; speech from
   another party after the next gap is a new transmission, which starts the level over. */
int
test_tetra_stream_gap_keeps_the_voice_level_a_new_party_starts_it_over(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    dsd_test_speech_params sp;
    dsd_test_speech_defaults(&sp, 71U);
    sp.level_dbfs = -45.0;
    rc |= expect_true("tetra level: the speech material",
                      dsd_test_synth_speech(g_tetra_speech, TETRA_SPEECH_SAMPLES, 8000, &sp) == 0);
    g_tetra_speech_at = 0U;
    static const tetra_voice_codec k_speech_codec = {tetra_speech_alloc, tetra_speech_reset, tetra_speech_release,
                                                     tetra_speech_decode};
    tetra_voice_set_codec_for_test(&k_speech_codec);
    char out_path[DSD_TEST_PATH_MAX];
    const int out_fd = dsd_test_mkstemp(out_path, sizeof out_path, "tetra_level_out");
    rc |= expect_true("tetra level: the output file", out_fd >= 0);
    opts->audio_out = 1;
    opts->audio_out_type = 1;
    opts->audio_out_fd = out_fd;
    opts->pulse_digi_rate_out = 8000;
    opts->pulse_digi_out_channels = 1;
    opts->floating_point = 0;
    opts->audio_gain = 0.0f;
    opts->use_hpf_d = 0;
    opts->slot1_on = 1;
    opts->dmr_mute_encL = 1;
    dsd_decode_clock_use_test(1000000000000ULL);

    tetra_dmo_speech(opts, state, 0x10U, 34); /* about 2 s */
    const dsd_speech_agc* agc = dsd_voice_level_agc(state, 0);
    rc |= expect_true("tetra level: the talker's speech taught the slot",
                      agc != NULL && agc->learned.commits > 0 && agc->learned.gain_db > 3.0f);
    const dsd_speech_agc_learned before = agc ? agc->learned : (dsd_speech_agc_learned){0};
    const uint32_t seq = tetra_st(state)->voice.agc_tx_seq;

    dsd_engine_carrier_boundary(opts, state, DSD_CARRIER_BOUNDARY_STREAM_GAP, 0);
    tetra_dmo_speech(opts, state, 0x10U, 1);
    agc = dsd_voice_level_agc(state, 0);
    rc |= expect_true("tetra level: the gap left the same transmission", tetra_st(state)->voice.agc_tx_seq == seq);
    /* Its speech goes on from the learned level (and may go on learning): nothing started over. */
    rc |= expect_true("tetra level: the same talker after a stream gap plays on at the learned level",
                      agc != NULL && agc->learned.commits >= before.commits && agc->learned.steps >= before.steps
                          && fabsf(agc->learned.gain_db - before.gain_db) <= 1.0f);

    dsd_engine_carrier_boundary(opts, state, DSD_CARRIER_BOUNDARY_STREAM_GAP, 0);
    tetra_dmo_speech(opts, state, 0x11U, 1);
    agc = dsd_voice_level_agc(state, 0);
    rc |= expect_true("tetra level: another talker is the next transmission", tetra_st(state)->voice.agc_tx_seq != seq);
    rc |= expect_true("tetra level: another talker starts the level over at the opening gain",
                      agc != NULL && agc->learned.commits == 0 && agc->learned.steps == 0
                          && fabsf(agc->learned.gain_db - DSD_VOICE_LEVEL_OPEN_GAIN_DB) < 1e-6f);

    dsd_decode_clock_use_system();
    tetra_voice_set_codec_for_test(NULL);
    free_test_runtime(opts, state);
    if (out_fd >= 0) {
        (void)dsd_close(out_fd);
        (void)remove(out_path);
    }
    return rc;
}

/* The identity received on the carrier (dsd_state::rx_id) lives as long as the carrier: a carrier boundary forgets it,
   so a carrier that sends only part of an identity shows only that part, and the no-carrier pass keeps the values but
   marks them stale, so a retained identity never reads as live after a gap. */
int
test_received_identity_lifetime(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    dsd_rxid_note_p25_network(state, 0xBEE00U, 0x1A3U);
    dsd_rxid_note_p25_site(state, 0x1A3U, 2U, 3U);
    dsd_rxid_note_access(state, DSD_RXID_FAMILY_P25, (uint8_t)DSD_ACCESS_CODE_NAC, 0x293U);
    const uint32_t parts = DSD_RXID_P25_WACN | DSD_RXID_P25_SYSID | DSD_RXID_P25_SITE | DSD_RXID_ACCESS;

    noCarrier(opts, state);
    rc |= expect_true("rx-id: the no-carrier pass keeps the values",
                      state->rx_id.family == (uint8_t)DSD_RXID_FAMILY_P25 && state->rx_id.valid == parts
                          && state->rx_id.p25_wacn == 0xBEE00U && state->rx_id.access == 0x293U);
    rc |= expect_true("rx-id: the no-carrier pass marks them stale", state->rx_id.fresh == 0U);

    const uint32_t epoch = state->rx_id.epoch;
    state->symbol_clock = 5000U;
    rc |= expect_true("rx-id: no carrier left yet", !dsd_state_carrier_settling(state, 144U));
    state->nxdn96_sync.lock_type = (uint8_t)DSD_SYNC_NXDN_POS;
    state->nxdn96_sync.hits.kind[0] = (uint8_t)DSD_SYNC_NXDN_POS;
    state->m17_join_hits.kind[0] = 1U;
    state->p25_frame_nac = 0x293U;
    state->p25_frame_nac_valid = 1U;
    state->p25_p1_carrier_nac.valid = 1U;
    state->p25_p1_carrier_nac.candidate_valid = 1U;
    dsd_engine_carrier_boundary(opts, state, DSD_CARRIER_BOUNDARY_TUNE, 0);
    /* Issue #804: so is the last Phase 1 frame's NAC, which a network status is paired with. */
    rc |= expect_true("rx-id: the boundary forgets the Phase 1 frame NAC", state->p25_frame_nac_valid == 0U);
    rc |= expect_true("rx-id: the boundary forgets the NAC the Phase 1 NIDs established",
                      state->p25_p1_carrier_nac.valid == 0U && state->p25_p1_carrier_nac.candidate_valid == 0U);
    /* The sync join histories are the carrier left's evidence: no NXDN96 lock or hit, nor M17 word, pairs across it. */
    rc |= expect_true("rx-id: the boundary forgets the sync join histories",
                      state->nxdn96_sync.lock_type == 0U && state->nxdn96_sync.hits.kind[0] == 0U
                          && state->m17_join_hits.kind[0] == 0U);
    rc |= expect_true("rx-id: a carrier boundary forgets the record",
                      state->rx_id.family == (uint8_t)DSD_RXID_FAMILY_NONE && state->rx_id.valid == 0U
                          && state->rx_id.epoch != epoch);
    /* And what the frame sync and the decoders hold buffered is the carrier left's until the new one refills it. */
    rc |= expect_true("rx-id: the boundary marks the symbol clock", state->carrier_change_seen == 1U
                                                                        && state->carrier_change_symbol_clock == 5000U
                                                                        && dsd_state_carrier_settling(state, 144U));
    state->symbol_clock += 145U;
    rc |=
        expect_true("rx-id: settled once the lookback is the new carrier's", !dsd_state_carrier_settling(state, 144U));

    /* Carrier B sends only its NAC: none of A's system reads as B's. */
    dsd_rxid_note_access(state, DSD_RXID_FAMILY_P25, (uint8_t)DSD_ACCESS_CODE_NAC, 0x5A5U);
    rc |= expect_true("rx-id: a partial identity after the boundary is only its own",
                      state->rx_id.valid == DSD_RXID_ACCESS && state->rx_id.access == 0x5A5U);
    /* Every boundary kind runs the same reset. */
    dsd_engine_carrier_boundary(opts, state, DSD_CARRIER_BOUNDARY_SCAN_STEP, 0);
    rc |= expect_true("rx-id: a scan step forgets the record", state->rx_id.valid == 0U);
    free_test_runtime(opts, state);
    return rc;
}

/* The DMR RAS evidence (dmr_ras.c) lives as long as the carrier: a carrier boundary of every kind and the no-carrier
   pass's identity step reset it (dmr_ras_reset()), so one signature before either and one after never confirm, and a
   confirmation goes with its part (the step keeps the record's other values, stale). */
int
test_dmr_ras_carrier_lifetime(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    static const dsd_carrier_boundary_kind kinds[] = {DSD_CARRIER_BOUNDARY_TUNE, DSD_CARRIER_BOUNDARY_SCAN_STEP,
                                                      DSD_CARRIER_BOUNDARY_SOURCE};
    for (int point = 0; point < 4; point++) {
        for (int confirmed = 0; confirmed <= 1; confirmed++) {
            dsd_rxid_note_access(state, DSD_RXID_FAMILY_DMR, (uint8_t)DSD_ACCESS_CODE_COLOR_CODE, 1U);
            dmr_ras_note_signature(state);
            if (confirmed) {
                dmr_ras_note_signature(state);
                rc |= expect_true("ras: confirmed before the reset point",
                                  dmr_ras_confirmed(state) && (state->rx_id.valid & DSD_RXID_DMR_RAS) != 0U);
            }
            if (point < 3) {
                dsd_engine_carrier_boundary(opts, state, kinds[point], 0);
            } else {
                noCarrier(opts, state);
                rc |= expect_true("ras: the no-carrier step keeps the colour code",
                                  (state->rx_id.valid & DSD_RXID_ACCESS) != 0U);
            }
            rc |= expect_true("ras: the reset point drops the evidence",
                              !dmr_ras_confirmed(state) && (state->rx_id.valid & DSD_RXID_DMR_RAS) == 0U);
            dmr_ras_note_signature(state);
            rc |= expect_true("ras: one signature after the reset point does not confirm",
                              !dmr_ras_confirmed(state) && (state->rx_id.valid & DSD_RXID_DMR_RAS) == 0U);
            dmr_ras_reset(state);
        }
    }
    free_test_runtime(opts, state);
    return rc;
}

/* The DMR numbering evidence (BS RAS signatures, dmr_ras_note_numbering_signature()) is cleared wherever the general
   RAS evidence is, and also at a stream gap, which keeps the general evidence and the record: signatures heard before
   the gap never pair with a system code heard after it. */
int
test_dmr_ras_numbering_lifetime(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    static const dsd_carrier_boundary_kind kinds[] = {DSD_CARRIER_BOUNDARY_TUNE, DSD_CARRIER_BOUNDARY_SCAN_STEP,
                                                      DSD_CARRIER_BOUNDARY_SOURCE, DSD_CARRIER_BOUNDARY_STREAM_GAP};
    for (int point = 0; point < 5; point++) {
        dsd_rxid_note_access(state, DSD_RXID_FAMILY_DMR, (uint8_t)DSD_ACCESS_CODE_COLOR_CODE, 1U);
        /* The boundary before moved the stream timeline; a burst on the new one handed its CACH over (dmr_cach()), so
           the signatures below are read whole on it. */
        state->dmr_cach_epoch = state->symbol_clock_epoch;
        for (int i = 0; i < 2; i++) {
            dmr_ras_note_signature(state);
            dmr_ras_note_numbering_signature(state);
        }
        rc |= expect_true("ras numbering: two bs signatures counted", state->dmr_ras_numbering.signatures == 2U);
        if (point < 4) {
            dsd_engine_carrier_boundary(opts, state, kinds[point], 0);
        } else {
            noCarrier(opts, state);
        }
        rc |= expect_true("ras numbering: the reset point clears it", state->dmr_ras_numbering.signatures == 0U);
        if (point == 3) {
            rc |= expect_true("ras numbering: a stream gap keeps the general ras evidence",
                              dmr_ras_confirmed(state) && (state->rx_id.valid & DSD_RXID_DMR_RAS) != 0U);
        }
        dmr_ras_reset(state);
    }

    // A no-carrier pass whose identity step finds the tick guard taken (the P25 watchdog holds it) leaves the record
    // and the general RAS evidence to the next pass, but the numbering evidence goes all the same.
    dsd_rxid_note_access(state, DSD_RXID_FAMILY_DMR, (uint8_t)DSD_ACCESS_CODE_COLOR_CODE, 1U);
    state->dmr_cach_epoch = state->symbol_clock_epoch;
    for (int i = 0; i < 2; i++) {
        dmr_ras_note_signature(state);
        dmr_ras_note_numbering_signature(state);
    }
    p25_sm_tick_guard_enter();
    dsd_engine_no_carrier_identity_stale(state, 0);
    p25_sm_tick_guard_leave();
    rc |=
        expect_true("ras numbering: a pass that misses the guard clears it", state->dmr_ras_numbering.signatures == 0U);
    rc |= expect_true("ras numbering: that pass leaves the general ras evidence to the next",
                      dmr_ras_confirmed(state) && (state->rx_id.valid & DSD_RXID_DMR_RAS) != 0U);
    dmr_ras_reset(state);
    free_test_runtime(opts, state);
    return rc;
}

/* The Tier III control-channel evidence (a checked C_ALOHA or C_SYS_Parms on the tuned carrier,
   dmr_t3_cc_note_evidence()) ends with reception: the no-carrier pass leaves the carrier, the received identity's epoch
   and the tuning generation as they were, yet the carrier is offered as the control channel again only once a new
   checked message names it. */
int
test_dmr_t3_cc_evidence_ends_with_reception(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    const int input = opts->audio_in_type;
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->rtlsdr_center_freq = 451000000U;
    opts->trunk_is_tuned = 0;
    dmr_t3_cc_note_evidence(opts, state);
    opts->audio_in_type = input;
    int rc = expect_true("t3 cc: the checked message names the carrier", dmr_t3_cc_confirmed_hz(state) == 451000000L);
    const uint32_t carrier = state->carrier_seq;
    const uint32_t epoch = state->rx_id.epoch;
    noCarrier(opts, state);
    rc |= expect_true("t3 cc: the no-carrier pass stays on the carrier",
                      state->carrier_seq == carrier && state->rx_id.epoch == epoch);
    rc |= expect_true("t3 cc: the evidence ends with reception", dmr_t3_cc_confirmed_hz(state) == 0);
    opts->audio_in_type = AUDIO_IN_RTL;
    dmr_t3_cc_note_evidence(opts, state);
    opts->audio_in_type = input;
    rc |= expect_true("t3 cc: a new checked message names it again", dmr_t3_cc_confirmed_hz(state) == 451000000L);
    free_test_runtime(opts, state);
    return rc;
}

/*
 * NXDN's system type is the carrier's: an operator move (a tune, a source or input change, a scan step) may land on a
 * Type-D repeater, whose frames must not read as a composite control channel's, so the Type-C context and the foreign
 * control stamp go with trunking on as off. So does the Type-D address evidence a checked SCCH left (issue #903): the
 * next carrier may be a Type-C one, whose 16-bit IDs must not split. A stream gap stays on the carrier, and keeps them;
 * this site stays with trunking on (only the untrunked forget drops it).
 */
int
test_operator_boundary_forgets_the_nxdn_system_type(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    opts->trunk_enable = 1;
    dsd_nxdn_site_latch(state, (2U << 12) | 0x21U);
    dsd_nxdn_note_type_c(state);
    state->nxdn_site.foreign_control_m = 42.0;
    dsd_nxdn_note_type_d_layout(state);
    dsd_engine_carrier_boundary(opts, state, DSD_CARRIER_BOUNDARY_STREAM_GAP, 0);
    rc |= expect_true("nxdn-system-type: a stream gap keeps the Type-C context",
                      dsd_nxdn_type_c(state) && dsd_nxdn_foreign_control_last_m(state) > 0.0);
    rc |= expect_true("nxdn-system-type: a stream gap keeps the Type-D evidence", dsd_nxdn_type_d_layout_fresh(state));
    static const dsd_carrier_boundary_kind k_kinds[] = {
        DSD_CARRIER_BOUNDARY_TUNE,
        DSD_CARRIER_BOUNDARY_SOURCE,
        DSD_CARRIER_BOUNDARY_INPUT_SWITCH,
        DSD_CARRIER_BOUNDARY_SCAN_STEP,
    };
    for (size_t i = 0; i < sizeof(k_kinds) / sizeof(k_kinds[0]); i++) {
        dsd_nxdn_note_type_c(state);
        state->nxdn_site.foreign_control_m = 42.0;
        dsd_nxdn_note_type_d_layout(state);
        dsd_engine_carrier_boundary(opts, state, k_kinds[i], 0);
        rc |= expect_true("nxdn-system-type: an operator move forgets the Type-C context",
                          !dsd_nxdn_type_c(state) && dsd_nxdn_foreign_control_last_m(state) == 0.0);
        rc |= expect_true("nxdn-system-type: an operator move forgets the Type-D evidence",
                          !dsd_nxdn_type_d_layout_fresh(state));
        rc |= expect_true("nxdn-system-type: trunking keeps this site", dsd_nxdn_site_is(state, (2U << 12) | 0x21U));
    }
    free_test_runtime(opts, state);
    return rc;
}

int
test_carrier_boundary_forgets_the_access_codes(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    rc |= expect_true("access-codes: initState leaves all three unknown",
                      state->dmr_color_code == 16U && state->dpmr_color_code == -1
                          && state->nxdn_last_ran == (unsigned int)-1);
    rc |= expect_true("access-codes: initState proves no Phase 2 NAC", state->p2_proven_nac == -1);

    /* A DMR MS decode sets the colour code without the BS confidence lock. */
    state->dmr_color_code = 7U;
    state->dpmr_color_code = 12;
    state->nxdn_last_ran = 21U;
    state->p2_cc = 0x293ULL;
    state->p2_cc_verified = 1U;
    state->p2_proven_nac = 0x293;
    noCarrier(opts, state);
    /* The Phase 2 seed is the descrambling key and stays; its proof on this carrier goes, with the NAC it named. */
    rc |= expect_true("access-codes: noCarrier forgets the Phase 2 seed's proof", state->p2_cc_verified == 0U);
    rc |= expect_true("access-codes: noCarrier forgets the proven Phase 2 NAC", state->p2_proven_nac == -1);
    rc |= expect_true("access-codes: noCarrier keeps the Phase 2 seed", state->p2_cc == 0x293ULL);
    rc |= expect_true("access-codes: noCarrier forgets the DMR colour code", state->dmr_color_code == 16U);
    rc |= expect_true("access-codes: noCarrier forgets the dPMR colour code", state->dpmr_color_code == -1);
    rc |= expect_true("access-codes: noCarrier forgets the NXDN RAN", state->nxdn_last_ran == (unsigned int)-1);

    state->dmr_color_code = 9U;
    state->dpmr_color_code = 33;
    state->nxdn_last_ran = 0U; /* RAN 0 is a legal code, so "forgotten" is -1, not 0. */
    state->p2_cc_verified = 1U;
    state->p2_proven_nac = 0x293;
    dsd_engine_reset_no_carrier_state(opts, state);
    rc |= expect_true("access-codes: the shared reset forgets the Phase 2 seed's proof", state->p2_cc_verified == 0U);
    rc |= expect_true("access-codes: the shared reset forgets the proven Phase 2 NAC", state->p2_proven_nac == -1);
    rc |= expect_true("access-codes: the shared reset forgets the DMR colour code", state->dmr_color_code == 16U);
    rc |= expect_true("access-codes: the shared reset forgets the dPMR colour code", state->dpmr_color_code == -1);
    rc |= expect_true("access-codes: the shared reset forgets the NXDN RAN", state->nxdn_last_ran == (unsigned int)-1);

    opts->trunk_scan_enabled = 1;
    state->dmr_color_code = 5U;
    state->dmr_confidence_locked = 1;
    state->dmr_confidence_color_code = 5;
    state->dpmr_color_code = 12;
    state->nxdn_last_ran = 21U;
    state->p2_cc_verified = 1U;
    state->p2_proven_nac = 0x293;
    noCarrier(opts, state);
    /* Issue #637: trunk scan keeps the DMR confidence lock, the target's acquisition hint, but no published code
       outlives its transmission: the next one proves its own before an access filter admits it. */
    rc |= expect_true("access-codes: trunk scan forgets the Phase 2 seed's proof", state->p2_cc_verified == 0U);
    rc |= expect_true("access-codes: trunk scan forgets the proven Phase 2 NAC", state->p2_proven_nac == -1);
    rc |= expect_true("access-codes: trunk scan forgets the DMR colour code and keeps its lock",
                      state->dmr_color_code == 16U && state->dmr_confidence_locked == 1
                          && state->dmr_confidence_color_code == 5);
    rc |= expect_true("access-codes: trunk scan forgets the NXDN RAN", state->nxdn_last_ran == (unsigned int)-1);
    /* With --ran-allow 21 on a trunk-scan NXDN target, the next transmission after a carrier loss is Checking until its
       own SACCH proves the RAN, never admitted by the previous one's. */
    opts->receive.filters[DSD_RECEIVE_RAN].enabled = 1;
    opts->receive.filters[DSD_RECEIVE_RAN].allow.bits[0] = UINT64_C(1) << 21;
    state->nxdn_last_ran = 21U;
    rc |= expect_true("access-codes: the RAN admits its transmission",
                      dsd_receive_status(opts, state, DSD_SYNC_NXDN_POS, 0) == DSD_RECEIVE_ALLOWED);
    noCarrier(opts, state);
    rc |= expect_true("access-codes: after a carrier loss the next transmission is checking",
                      dsd_receive_status(opts, state, DSD_SYNC_NXDN_POS, 0) == DSD_RECEIVE_CHECKING);
    DSD_MEMSET(&opts->receive, 0, sizeof(opts->receive));
    rc |= expect_true("access-codes: trunk scan still forgets the dPMR colour code", state->dpmr_color_code == -1);
    opts->trunk_scan_enabled = 0;

    /* Issue #802: the no-carrier cleanup after generic trunk activity (a DMR sync on a trunking session with no
       validated P25 owner) drops the Phase 2 proofs with the return hints, and keeps a hand-set seed. */
    opts->trunk_enable = 1;
    state->trunk_recovery_protocol = DSD_TRUNK_RECOVERY_UNKNOWN;
    state->lastsynctype = DSD_SYNC_DMR_BS_VOICE_POS;
    state->p25_cc_is_tdma = 0;
    state->p2_hardset = 1;
    state->p2_cc = 0x123ULL;
    state->p2_cc_verified = 1U;
    state->p2_proven_nac = 0x293;
    dsd_engine_reset_no_carrier_state(opts, state);
    rc |= expect_true("access-codes: the generic-activity cleanup ran", state->p25_cc_is_tdma == 2);
    rc |= expect_true("access-codes: the generic-activity cleanup drops the Phase 2 proofs",
                      state->p2_cc_verified == 0U && state->p2_proven_nac == -1);
    rc |= expect_true("access-codes: the generic-activity cleanup keeps the hand-set seed", state->p2_cc == 0x123ULL);
    opts->trunk_enable = 0;
    state->p2_hardset = 0;

    /* The forget both paths share, which app-control also runs on an accepted retune the user asks for: the DMR
       colour code goes with the confidence lock it pairs with, the NXDN RAN with its stand-in mark, and the Phase 2
       seed's proof without the seed. */
    state->dmr_color_code = 5U;
    state->dmr_confidence_locked = 1;
    state->dmr_confidence_color_code = 5;
    state->dpmr_color_code = 12;
    state->nxdn_last_ran = 21U;
    state->nxdn_last_ran_stand_in = 1U;
    state->nac = 0x293;
    state->p2_cc = 0x293ULL;
    state->p2_cc_verified = 1U;
    state->p2_proven_nac = 0x293;
    state->p25_frame_nac = 0x293U;
    state->p25_frame_nac_valid = 1U;
    state->p25_p1_carrier_nac.valid = 1U;
    state->p25_p1_carrier_nac.candidate_valid = 1U;
    dsd_engine_forget_carrier_codes(state);
    rc |= expect_true("access-codes: the forget drops the NAC the Phase 1 NIDs established",
                      state->p25_p1_carrier_nac.valid == 0U && state->p25_p1_carrier_nac.candidate_valid == 0U);
    /* Issue #804: the NAC of the last Phase 1 frame is the carrier's too, so a network status on the next carrier is
       never paired with it. */
    rc |= expect_true("access-codes: the forget drops the Phase 1 frame NAC", state->p25_frame_nac_valid == 0U);
    rc |= expect_true("access-codes: the forget drops the Phase 1 NAC", state->nac == 0);
    rc |= expect_true("access-codes: the forget drops the DMR colour code with its lock",
                      state->dmr_color_code == 16U && state->dmr_confidence_locked == 0);
    rc |= expect_true("access-codes: the forget drops the NXDN RAN with its stand-in mark",
                      state->nxdn_last_ran == (unsigned int)-1 && state->nxdn_last_ran_stand_in == 0U);
    rc |= expect_true("access-codes: the forget drops the dPMR colour code", state->dpmr_color_code == -1);
    rc |= expect_true("access-codes: the forget drops the seed's proof and keeps the seed",
                      state->p2_cc_verified == 0U && state->p2_cc == 0x293ULL);
    rc |= expect_true("access-codes: the forget drops the proven Phase 2 NAC", state->p2_proven_nac == -1);
    dsd_engine_forget_carrier_codes(NULL);

    /* A trunk voice-channel tune with every receive filter off (issue #637) forgets the published codes, so the control
       channel's never stand for the voice channel's identity, but keeps the DMR confidence lock: a matching burst
       republishes the colour code at once, so call start is not delayed. */
    state->dmr_color_code = 4U;
    state->dmr_confidence_locked = 1;
    state->dmr_confidence_color_code = 4;
    state->dmr_mono_rx_slot = DSD_DMR_MONO_RX_TS2;
    state->nxdn_last_ran = 21U;
    state->nac = 0x293;
    state->p2_cc = 0x293ULL;
    state->p2_cc_verified = 1U;
    state->p2_proven_nac = 0x293;
    state->p25_frame_nac = 0x293U;
    state->p25_frame_nac_valid = 1U;
    state->p25_p1_carrier_nac.valid = 1U;
    state->p25_p1_carrier_nac.candidate_valid = 1U;
    dsd_engine_forget_carrier_code_values(state);
    rc |= expect_true("access-codes: the value forget drops the NAC the Phase 1 NIDs established",
                      state->p25_p1_carrier_nac.valid == 0U && state->p25_p1_carrier_nac.candidate_valid == 0U);
    rc |= expect_true("access-codes: the value forget drops the Phase 1 frame NAC", state->p25_frame_nac_valid == 0U);
    rc |= expect_true("access-codes: the value forget drops the colour code and keeps its lock",
                      state->dmr_color_code == 16U && state->dmr_confidence_locked == 1
                          && state->dmr_confidence_color_code == 4);
    rc |= expect_true("access-codes: the value forget drops the mono slot proof",
                      state->dmr_mono_rx_slot == DSD_DMR_MONO_RX_NONE);
    rc |= expect_true("access-codes: the value forget drops the RAN, the NAC and the seed's proof",
                      state->nxdn_last_ran == (unsigned int)-1 && state->nac == 0 && state->p2_cc_verified == 0U
                          && state->p2_cc == 0x293ULL && state->p2_proven_nac == -1);
    dsd_engine_forget_carrier_code_values(NULL);

    /* With trunking off a retune also forgets the voice frequencies the carrier's grants named, as the trunking-off
       no-carrier pass does, and the DMR grants'; with trunking on they are the followed system's and stay. */
    for (int trunked = 0; trunked < 2; trunked++) {
        opts->trunk_enable = trunked;
        state->p25_vc_freq[0] = state->p25_vc_freq[1] = 851012500L;
        state->trunk_vc_freq[0] = state->trunk_vc_freq[1] = 851012500L;
        /* An NXDN DFA site latched as this site, its channel access parameters, a row computed from them and one an
           import set. */
        dsd_nxdn_site_latch(state, (2U << 12) | 0x21U);
        dsd_nxdn_ca_apply(state, (2U << 12) | 0x21U, 1U, 1U, 2U);
        dsd_nxdn_dfa_learn(state, 10U, 100012500L);
        dsd_state_set_trunk_chan_freq(state, 5U, 155500000L);
        dsd_engine_forget_untrunked_carrier_state(opts, state);
        const long want = trunked ? 851012500L : 0L;
        rc |= expect_true(trunked ? "access-codes: trunking keeps the NXDN channel access parameters and their rows"
                                  : "access-codes: the untrunked forget drops the NXDN channel access parameters and "
                                    "the rows DFA computed from them",
                          dsd_nxdn_ca_valid(state) == trunked && state->nxdn_rcn == (trunked ? 1U : 0U)
                              && state->trunk_chan_map[10] == (trunked ? 100012500L : 0L));
        rc |= expect_true(trunked ? "access-codes: trunking keeps this NXDN site"
                                  : "access-codes: the untrunked forget drops this NXDN site",
                          state->nxdn_site.known == (trunked ? 1U : 0U));
        rc |= expect_true("access-codes: an imported channel map row stays", state->trunk_chan_map[5] == 155500000L);
        rc |= expect_true(trunked ? "access-codes: trunking keeps the P25 voice frequencies"
                                  : "access-codes: the untrunked forget drops the P25 voice frequencies",
                          state->p25_vc_freq[0] == want && state->p25_vc_freq[1] == want);
        rc |= expect_true(trunked ? "access-codes: trunking keeps the trunk voice frequencies"
                                  : "access-codes: the untrunked forget drops the trunk voice frequencies",
                          state->trunk_vc_freq[0] == want && state->trunk_vc_freq[1] == want);
    }
    opts->trunk_enable = 0;
    dsd_engine_forget_untrunked_carrier_state(NULL, state);

    free_test_runtime(opts, state);
    return rc;
}

/*
 * The received tone (issue #522) has to survive noCarrier(): in analog mode it runs on every
 * no-sync pass, about every 375 ms, and a reset there would keep any tone from ever locking.
 * Locks one through the real tap, then checks the publication and the detector behind it
 * come out of repeated no-carrier passes untouched.
 */
static void
feed_rx_tone(dsd_opts* opts, dsd_state* state, int blocks) {
    static double phase = 0.0;
    float block[960];
    for (int b = 0; b < blocks; b++) {
        for (int i = 0; i < 960; i++) {
            block[i] = (float)(3000.0 * cos(phase));
            phase += 2.0 * M_PI * 100.0 / 48000.0;
        }
        dsd_analog_rx_tap(opts, state, block, 960U);
    }
}

int
test_rx_tone_survives_no_carrier(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    opts->scanner_mode = 0;
    opts->trunk_enable = 0;
    opts->audio_in_type = AUDIO_IN_WAV;
    opts->wav_sample_rate = 48000;
    opts->analog_only = 1;
    opts->monitor_input_audio = 1;
    opts->rtl_pwr = 1.0;
    opts->rtl_squelch_level = 0.0;
    feed_rx_tone(opts, state, 30);
    rc |= expect_true("rx-tone-locked-before-no-carrier", state->analog_rx.tone_state == DSD_ANALOG_TONE_STATE_LOCKED
                                                              && state->analog_rx.ctcss_tenths_hz == 1000);
    const uint32_t generation = state->analog_rx.generation;
    const void* detector = dsd_state_ext_get_const(state, DSD_STATE_EXT_DSP_ANALOG_RX);
    for (int pass = 0; pass < 3; pass++) {
        noCarrier(opts, state);
        dsd_engine_reset_no_carrier_state(opts, state);
    }
    rc |= expect_true("rx-tone-survives-no-carrier", state->analog_rx.tone_state == DSD_ANALOG_TONE_STATE_LOCKED
                                                         && state->analog_rx.ctcss_tenths_hz == 1000
                                                         && state->analog_rx.generation == generation);
    rc |= expect_true("rx-tone-detector-survives-no-carrier",
                      detector != NULL && dsd_state_ext_get_const(state, DSD_STATE_EXT_DSP_ANALOG_RX) == detector);
    /* And the next block carries on from the same lock rather than starting over. */
    feed_rx_tone(opts, state, 1);
    rc |= expect_true("rx-tone-continues-after-no-carrier", state->analog_rx.tone_state == DSD_ANALOG_TONE_STATE_LOCKED
                                                                && state->analog_rx.generation == generation);
    free_test_runtime(opts, state);
    return rc;
}

#ifdef DSD_NEO_TEST_RTL_WRAP
/* Feed 20 ms blocks of silence until the tap's carrier hangover has run out. */
static void
feed_rx_silence_until_closed(dsd_opts* opts, dsd_state* state) {
    const float silence[960] = {0};
    for (int b = 0; state->analog_rx.carrier_open && b < 20; b++) {
        dsd_analog_rx_tap(opts, state, silence, 960U);
    }
}

/* A -Y session on the legacy untyped list, rigctl on PCM input, with an allow list the 100.0 Hz tone feed_rx_tone()
   sends is not on: row 0 (@p row0_hz) on air, and @p rows rows in all. */
static void
setup_tone_rejection_ended(dsd_opts* opts, dsd_state* state, long row0_hz, int rows) {
    opts->scanner_mode = 1;
    mark_scan_list_imported(opts);
    opts->trunk_enable = 0;
    opts->audio_in_type = AUDIO_IN_WAV;
    opts->wav_sample_rate = 48000;
    opts->use_rigctl = 1;
    opts->rigctl_sockfd = DSD_INVALID_SOCKET;
    opts->setmod_bw = 0;
    opts->analog_only = 1;
    opts->monitor_input_audio = 1;
    opts->analog_demod = DSD_ANALOG_DEMOD_FM;
    opts->rtl_pwr = 1.0;
    opts->rtl_squelch_level = 0.0;
    opts->trunk_hangtime = 30;
    opts->analog_tone_filter = DSD_TONE_FILTER_ALLOW;
    (void)dsd_tone_set_parse("67.0", &opts->analog_tone_set, NULL, 0);
    state->trunk_lcn_freq[0] = row0_hz;
    state->trunk_lcn_freq[1] = row0_hz + 1000000L;
    state->lcn_freq_count = rows;
    state->lcn_freq_roll = 1; /* row 0 is on air */
}

/* Rejected traffic that ended, as the tap leaves it: the policy rejected the tone once it locked, and the carrier's
   hangover ran out before the next pass. The hangtime anchor is fresh, as the row's landing or earlier traffic the
   policy passed leaves it; the check itself stamps none. */
static int
seed_tone_rejection_ended(dsd_opts* opts, dsd_state* state) {
    feed_rx_tone(opts, state, 30);
    int rc = expect_true("ended: rejected on air", state->analog_rx.gate == DSD_ANALOG_TONE_GATE_REJECTED);
    state->last_cc_sync_time = time(NULL);
    state->last_cc_sync_time_m = dsd_decode_now_mono_s();
    feed_rx_silence_until_closed(opts, state);
    rc |= expect_true("ended: carrier gone, rejection kept for the scanner",
                      state->analog_rx.carrier_open == 0 && state->analog_rx.gate == DSD_ANALOG_TONE_GATE_PENDING
                          && state->analog_rx.gate_rejected_ended == 1
                          && dsd_scan_analog_tone_rejection_ended(opts, state) == 1);
    return rc;
}

/* Rejected traffic that ended on the opening stay of a typed scan (issue #1195) moves nothing by itself: its carrier was
 * no scan activity, so the first row is entered -t after the start, not at the pass that finds the rejection ended. */
int
test_opening_stay_ignores_an_ended_rejection(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    setup_tone_rejection_ended(opts, state, 964012500L, 2);
    state->lcn_freq_roll = 0; /* no row entered yet */
    int rc = expect_true("opening ended: dmr rows", dsd_channel_mode_set(state, 0, DSD_SCAN_MODE_DMR) == 0
                                                        && dsd_channel_mode_set(state, 1, DSD_SCAN_MODE_DMR) == 0);
    g_rigctl_setfreq_ok = 1;
    rc |= seed_tone_rejection_ended(opts, state);
    g_rigctl_setfreq_calls = 0;
    noCarrier(opts, state);
    rc |= expect_true("opening ended: the fresh anchor holds",
                      state->scan_y_opening_stay == 1U && g_rigctl_setfreq_calls == 0);
    state->last_cc_sync_time = time(NULL) - 40;
    noCarrier(opts, state);
    rc |= expect_true("opening ended: entered after -t",
                      g_rigctl_setfreq_freq == 964012500 && opts->frame_dmr == 1 && state->scan_y_opening_stay == 0U);
    dsd_engine_channel_scan_leave(opts, state);
    free_test_runtime(opts, state);
    return rc;
}

/*
 * Rejected traffic that ends between two noCarrier passes (issue #527), about 375 ms apart, holds the row no more than
 * traffic still on air would: the next pass moves on though the hangtime has 30 s to run, and an operator hold keeps
 * the row until it is released. A carrier that opens before that pass is a new transmission,
 * checked afresh, which holds the row. With nowhere else to go the hangtime decides, as after any carrier.
 */
int
test_tone_rejection_that_ended_steps_the_legacy_scan(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    // Frequencies no other case uses: engine.c caches the last rigctl tune across cases.
    setup_tone_rejection_ended(opts, state, 961012500L, 2);
    g_rigctl_setfreq_ok = 1;
    rc |= seed_tone_rejection_ended(opts, state);
    g_rigctl_setfreq_calls = 0;
    noCarrier(opts, state);
    rc |= expect_true("ended: the next pass steps",
                      g_rigctl_setfreq_calls > 0 && g_rigctl_setfreq_freq == 962012500 && state->lcn_freq_roll == 2);
    rc |= expect_true("ended: the step forgets it", state->analog_rx.gate_rejected_ended == 0
                                                        && dsd_scan_analog_tone_rejection_ended(opts, state) == 0);
    free_test_runtime(opts, state);

    /* A new carrier before the pass: checked again, it holds the row. */
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    setup_tone_rejection_ended(opts, state, 963012500L, 2);
    rc |= seed_tone_rejection_ended(opts, state);
    feed_rx_tone(opts, state, 1);
    rc |= expect_true("ended: a new carrier is checked", state->analog_rx.gate == DSD_ANALOG_TONE_GATE_PENDING
                                                             && state->analog_rx.gate_rejected_ended == 0);
    g_rigctl_setfreq_calls = 0;
    noCarrier(opts, state);
    rc |= expect_true("ended: the new carrier holds", g_rigctl_setfreq_calls == 0 && state->lcn_freq_roll == 1);
    free_test_runtime(opts, state);

    /* The operator's hold keeps the row; the release lets the next pass move on. */
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    setup_tone_rejection_ended(opts, state, 965012500L, 2);
    rc |= seed_tone_rejection_ended(opts, state);
    state->lcn_scan_hold = 1;
    g_rigctl_setfreq_calls = 0;
    noCarrier(opts, state);
    rc |= expect_true("ended: the hold keeps the row", g_rigctl_setfreq_calls == 0 && state->lcn_freq_roll == 1);
    state->lcn_scan_hold = 0;
    noCarrier(opts, state);
    rc |= expect_true("ended: the release steps", g_rigctl_setfreq_calls > 0 && state->lcn_freq_roll == 2);
    free_test_runtime(opts, state);

    /* A single row has nowhere else to go: the hangtime runs as after any carrier. */
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    setup_tone_rejection_ended(opts, state, 967012500L, 1);
    rc |= seed_tone_rejection_ended(opts, state);
    g_rigctl_setfreq_calls = 0;
    noCarrier(opts, state);
    rc |= expect_true("ended: a single row waits out the hangtime",
                      g_rigctl_setfreq_calls == 0 && state->lcn_freq_roll == 1);
    g_rigctl_setfreq_ok = 0;
    free_test_runtime(opts, state);
    return rc;
}

/* Offer the tap @p count samples of the listed 67.0 Hz tone at 2500 Hz one at a time, as the symbol path does while a
   monitor block fills, without finishing the block. */
static void
feed_low_rate_tone_partial(dsd_opts* opts, dsd_state* state, int count) {
    for (int i = 0; i < count; i++) {
        state->analog_out_f[i] = (float)(3000.0 * cos(2.0 * M_PI * 67.0 * (double)i / 2500.0));
        state->analog_sample_counter = i + 1;
        dsd_analog_rx_tap_partial(opts, state, state->analog_out_f, (unsigned int)(i + 1));
    }
}

/*
 * A carrier the tone policy is still checking holds the legacy -Y row until its verdict (issue #527), whatever the
 * hangtime anchor says: the check is no carrier activity and stamps nothing, and the tap publishes the carrier and its
 * pending verdict as the samples arrive, here 128 ms into a 960-sample monitor block that lasts 384 ms at 2500 Hz. A
 * pass while it runs, -t having run out since the last carrier, keeps the traffic on air instead of leaving it; the
 * per-visit cap still ends such a visit.
 */
int
test_tone_check_holds_the_legacy_scan_while_the_verdict_is_pending(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    // Frequencies no other case uses: engine.c caches the last rigctl tune across cases.
    setup_tone_rejection_ended(opts, state, 969012500L, 2);
    opts->wav_sample_rate = 2500;
    opts->trunk_hangtime = 1;
    g_rigctl_setfreq_ok = 1;
    state->last_cc_sync_time = time(NULL) - 2;
    state->last_cc_sync_time_m = dsd_decode_now_mono_s() - 2.0;
    feed_low_rate_tone_partial(opts, state, 320);
    rc |= expect_true("low rate: carrier heard 128 ms in, still checked, no activity",
                      dsd_scan_analog_tone_gate(opts, state) == DSD_ANALOG_TONE_GATE_PENDING
                          && !dsd_scan_analog_carrier_open(opts, state));
    g_rigctl_setfreq_calls = 0;
    noCarrier(opts, state);
    rc |= expect_true("low rate: the tone check holds the row past -t",
                      g_rigctl_setfreq_calls == 0 && state->lcn_freq_roll == 1
                          && dsd_scan_analog_tone_gate(opts, state) == DSD_ANALOG_TONE_GATE_PENDING);
    dsd_engine_scan_y_timing_tick(opts, state, dsd_decode_now_mono_s(), (double)time(NULL));
    rc |= expect_true("low rate: Tone check, nothing counting down",
                      state->scan_timing.reason == (uint8_t)DSD_SCAN_STAY_TONE_PENDING
                          && state->scan_timing.deadline_m < 0.0);

    /* The per-visit cap outranks the check, as it does every other reason to stay: a visit 5 s old against 1 s. */
    opts->scan_max_visit_ms = 1000;
    dsd_scan_voice_gate_note_retune(state, dsd_decode_now_mono_s() - 5.0);
    state->scan_visit_roll_seen = state->lcn_freq_roll;
    noCarrier(opts, state);
    rc |= expect_true("low rate: the visit cap ends a tone check",
                      g_rigctl_setfreq_calls > 0 && g_rigctl_setfreq_freq == 970012500 && state->lcn_freq_roll == 2);
    g_rigctl_setfreq_ok = 0;
    free_test_runtime(opts, state);
    return rc;
}

/* Offer the tap the listed 100.0 Hz tone at 22050 Hz one sample at a time, as the symbol path fills its 960-sample
   monitor blocks (dsd_symbol.c symbol_process_unsynced_analog()): a partial read as each sample arrives and, as each
   block ends, the read of the rest and a fresh block, where the monitor stamps the -Y hangtime anchor for traffic the
   policy passes. Stops at the first sample after which the verdict is ALLOWED and returns its offset in the block being
   filled: 0 when that sample ended a block, whose end stamps the traffic, or when no verdict came within 1 s. */
static unsigned int
feed_tone_until_allowed_mid_block(dsd_opts* opts, dsd_state* state) {
    const unsigned int block = 960U;
    unsigned int filled = 0U;
    for (int n = 0; n < 22050; n++) {
        state->analog_out_f[filled++] = (float)(3000.0 * cos(2.0 * M_PI * 100.0 * (double)n / 22050.0));
        state->analog_sample_counter = (int)filled;
        dsd_analog_rx_tap_partial(opts, state, state->analog_out_f, filled);
        if (filled == block) {
            dsd_analog_rx_tap(opts, state, state->analog_out_f, block);
            if (state->analog_rx.gate == DSD_ANALOG_TONE_GATE_ALLOWED) {
                return 0U;
            }
            dsd_analog_rx_block_restart(state);
            state->analog_sample_counter = 0;
            filled = 0U;
        } else if (state->analog_rx.gate == DSD_ANALOG_TONE_GATE_ALLOWED) {
            return filled;
        }
    }
    return 0U;
}

/*
 * Traffic the tone policy has allowed holds the legacy -Y row while its carrier lasts (issue #527), whatever the
 * hangtime anchor says, as a check does. A check stamps no anchor, and the monitor stamps allowed traffic only as a
 * block ends, while the tap publishes its verdict at each 20 ms read: at 22050 Hz a 960-sample block spans two reads
 * and a remainder, so the verdict can turn ALLOWED part-way through a block with the anchor still where it was before
 * the check. A pass in that gap, -t having run out while the check held the row, keeps the traffic just allowed on air
 * instead of stepping off it. This case never ends that block; the stamp its end leaves is DSP_SYMBOL_REPLAY's.
 */
int
test_allowed_traffic_holds_the_legacy_scan_before_its_block_ends(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    // Frequencies no other case uses: engine.c caches the last rigctl tune across cases.
    setup_tone_rejection_ended(opts, state, 975012500L, 2);
    rc |= expect_true("mid-block: allow 100.0", dsd_tone_set_parse("100.0", &opts->analog_tone_set, NULL, 0) == 0);
    opts->wav_sample_rate = 22050;
    opts->trunk_hangtime = 2;
    g_rigctl_setfreq_ok = 1;
    /* The row landed 3 s ago, and the check stamped nothing since: -t has run out. */
    state->last_cc_sync_time = time(NULL) - 3;
    state->last_cc_sync_time_m = dsd_decode_now_mono_s() - 3.0;
    const unsigned int offset = feed_tone_until_allowed_mid_block(opts, state);
    rc |= expect_true("mid-block: allowed part-way through a block",
                      offset > 0U && offset < 960U
                          && dsd_scan_analog_tone_gate(opts, state) == DSD_ANALOG_TONE_GATE_ALLOWED
                          && dsd_scan_analog_carrier_open(opts, state));
    g_rigctl_setfreq_calls = 0;
    noCarrier(opts, state);
    rc |= expect_true("mid-block: the allowed traffic holds the row past -t",
                      g_rigctl_setfreq_calls == 0 && state->lcn_freq_roll == 1);
    dsd_engine_scan_y_timing_tick(opts, state, dsd_decode_now_mono_s(), (double)time(NULL));
    rc |= expect_true("mid-block: Carrier", state->scan_timing.reason == (uint8_t)DSD_SCAN_STAY_CARRIER);
    g_rigctl_setfreq_ok = 0;
    free_test_runtime(opts, state);
    return rc;
}

/* Feed @p blocks 20 ms blocks at 48 kHz of a tone at @p hz, or of silence (a closed squelch) for 0, through the tap.
   Nothing here stamps the -Y hangtime anchor: the monitor's stamp at each block's end is proven through the real
   monitor block by DSP_SYMBOL_REPLAY (only traffic the policy passes stamps), and the case below sets the anchor to
   what that stamp leaves. */
static void
feed_tap_blocks(dsd_opts* opts, dsd_state* state, int blocks, double hz) {
    static double phase = 0.0;
    float block[960];
    for (int b = 0; b < blocks; b++) {
        for (int i = 0; i < 960; i++) {
            block[i] = hz > 0.0 ? (float)(3000.0 * cos(phase)) : 0.0f;
            phase = fmod(phase + (2.0 * M_PI * hz / 48000.0), 2.0 * M_PI);
        }
        dsd_analog_rx_tap(opts, state, block, 960U);
    }
}

/* Hold the decode clock (wall and monotonic alike) at @p second. */
static void
decode_clock_at_s(time_t second) {
    dsd_decode_clock_use_test((uint64_t)second * 1000000000ULL);
}

/* Run a -Y pass with the decode clock at @p wall; whether it stepped off the row on air. */
static int
legacy_scan_pass_steps_at(dsd_opts* opts, dsd_state* state, time_t wall) {
    decode_clock_at_s(wall);
    g_rigctl_setfreq_calls = 0;
    noCarrier(opts, state);
    return g_rigctl_setfreq_calls > 0;
}

/*
 * The -Y step rule against the hangtime anchor the monitor leaves (issue #527), which this case sets itself, on the
 * decode clock it holds (the rule compares whole decode seconds). A carrier the tone policy is still checking is
 * no activity, so the monitor stamps no anchor for it (DSP_SYMBOL_REPLAY): it holds the legacy -Y row while it lasts,
 * under "Tone check" with nothing counting down, and short no-tone bursts under an allow list -- kerchunks, noise --
 * each end before a verdict and leave the anchor where the row's landing put it. With a burst in every second of -t,
 * the pass at -t after the landing still holds and the pass a second later moves on: however many came, they cannot
 * park the scanner on a muted row. Traffic the policy allows is stamped as any carrier is, and leaves the ordinary -t
 * tail from its last block: the pass at -t after it holds, counting down the last second, and the next one steps.
 */
int
test_tone_check_leaves_no_hangtime_tail(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    // Frequencies no other case uses: engine.c caches the last rigctl tune across cases.
    setup_tone_rejection_ended(opts, state, 971012500L, 2);
    rc |= expect_true("no tail: allow 100.0", dsd_tone_set_parse("100.0", &opts->analog_tone_set, NULL, 0) == 0);
    opts->trunk_hangtime = 2;
    g_rigctl_setfreq_ok = 1;
    decode_clock_at_ms(0U);
    const time_t landed = dsd_decode_time();
    state->last_cc_sync_time = landed;
    for (int burst = 0; burst <= 2; burst++) {
        const time_t now = landed + burst;
        decode_clock_at_s(now);
        feed_tap_blocks(opts, state, 15, 1000.0);
        rc |= expect_true("no tail: a burst is checked",
                          dsd_scan_analog_tone_gate(opts, state) == DSD_ANALOG_TONE_GATE_PENDING);
        rc |= expect_true("no tail: the check holds the row",
                          !legacy_scan_pass_steps_at(opts, state, now) && state->lcn_freq_roll == 1);
        dsd_engine_scan_y_timing_tick(opts, state, dsd_decode_now_mono_s(), (double)now);
        rc |= expect_true("no tail: Tone check, nothing counting down",
                          state->scan_timing.reason == (uint8_t)DSD_SCAN_STAY_TONE_PENDING
                              && state->scan_timing.deadline_m < 0.0);
        feed_tap_blocks(opts, state, 20, 0.0);
        rc |= expect_true("no tail: the burst ends unjudged",
                          state->analog_rx.carrier_open == 0 && state->analog_rx.gate_rejected_ended == 0);
        rc |= expect_true("no tail: -t since the landing still runs, the anchor where it was",
                          !legacy_scan_pass_steps_at(opts, state, now) && state->lcn_freq_roll == 1
                              && state->last_cc_sync_time == landed);
    }
    rc |= expect_true("no tail: the pass once -t since the landing has run out steps",
                      legacy_scan_pass_steps_at(opts, state, landed + 3) && g_rigctl_setfreq_freq == 972012500
                          && state->lcn_freq_roll == 2);
    dsd_decode_clock_use_system();
    free_test_runtime(opts, state);

    /* The listed tone: checked, then allowed and stamped by its last block; once it ends, the row waits out -t. */
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    setup_tone_rejection_ended(opts, state, 973012500L, 2);
    rc |= expect_true("tail: allow 100.0", dsd_tone_set_parse("100.0", &opts->analog_tone_set, NULL, 0) == 0);
    opts->trunk_hangtime = 2;
    g_rigctl_setfreq_ok = 1;
    decode_clock_at_ms(0U);
    const time_t heard = dsd_decode_time();
    /* The row landed 10 s ago: -t has run out, and the check stamps nothing. */
    state->last_cc_sync_time = heard - 10;
    feed_tap_blocks(opts, state, 30, 100.0);
    rc |= expect_true("tail: allowed", dsd_scan_analog_tone_gate(opts, state) == DSD_ANALOG_TONE_GATE_ALLOWED);
    /* Where the monitor's stamp leaves the anchor: the last block the policy passed. */
    state->last_cc_sync_time = heard;
    feed_tap_blocks(opts, state, 20, 0.0);
    rc |= expect_true("tail: ended", state->analog_rx.carrier_open == 0 && state->analog_rx.gate_rejected_ended == 0);
    rc |= expect_true("tail: the row waits out -t",
                      !legacy_scan_pass_steps_at(opts, state, heard + 2) && state->lcn_freq_roll == 1);
    const double now_m = dsd_decode_now_mono_s();
    dsd_engine_scan_y_timing_tick(opts, state, now_m, (double)(heard + 2));
    rc |= expect_true("tail: Hangtime, its last second counting down",
                      state->scan_timing.reason == (uint8_t)DSD_SCAN_STAY_HANGTIME
                          && fabs(state->scan_timing.deadline_m - (now_m + 1.0)) < 1e-6);
    rc |= expect_true("tail: the pass once -t has run out steps", legacy_scan_pass_steps_at(opts, state, heard + 3)
                                                                      && g_rigctl_setfreq_freq == 974012500
                                                                      && state->lcn_freq_roll == 2);
    dsd_decode_clock_use_system();
    g_rigctl_setfreq_ok = 0;
    free_test_runtime(opts, state);
    return rc;
}
#endif

#if defined(USE_RADIO) && defined(DSD_NEO_TEST_RTL_WRAP)
/* The legacy untyped -Y step never runs the acquisition reset the typed rows do, so it
   clears the received tone itself: a new channel must not inherit the old one's. */
int
test_rx_tone_resets_on_legacy_scan_step(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = 0;
    reset_rtl_profile_fakes();
    opts->scanner_mode = 1;
    mark_scan_list_imported(opts);
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->trunk_hangtime = 1;
    state->rtl_ctx = (RtlSdrContext*)state;
    state->trunk_lcn_freq[0] = 946012500;
    state->trunk_lcn_freq[1] = 947012500;
    state->lcn_freq_count = 2;
    state->lcn_freq_roll = 0;
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;

    /* A fresh hangtime: noCarrier() runs but does not step, and the tone stays. */
    seed_rx_tone_publication(state, 1318);
    const uint32_t generation = state->analog_rx.generation;
    state->last_cc_sync_time = time(NULL);
    g_rtl_tune_calls = 0;
    noCarrier(opts, state);
    rc |= expect_true("rx-tone-no-step-keeps-tone",
                      g_rtl_tune_calls == 0 && state->lcn_freq_roll == 0 && state->analog_rx.ctcss_tenths_hz == 1318);
    state->trunk_vc_freq[0] = 946012500L;
    noCarrier(opts, state);
    rc |= expect_true("legacy-no-step-keeps-trunk-vc-freq",
                      g_rtl_tune_calls == 0 && state->trunk_vc_freq[0] == 946012500L);

    /* The hangtime runs out: the step retunes and the tone is gone, with the voice frequencies the old channel's grants
       named (issue #575), which a pass that does not step keeps. Under the ten seconds after which every pass forgets
       them as stale. */
    state->trunk_vc_freq[0] = state->trunk_vc_freq[1] = 946012500L;
    state->last_cc_sync_time = time(NULL) - 2;
    noCarrier(opts, state);
    rc |= expect_true("rx-tone-step-retuned", g_rtl_tune_calls == 1 && state->lcn_freq_roll == 1);
    rc |= expect_true("rx-tone-step-clears-tone", rx_tone_publication_cleared(state, generation));
    rc |= expect_true("legacy-step-clears-trunk-vc-freq", state->trunk_vc_freq[0] == 0 && state->trunk_vc_freq[1] == 0);
    free_test_runtime(opts, state);
    return rc;
}
#endif

#if defined(USE_RADIO) && defined(DSD_NEO_TEST_RTL_WRAP)
/* A move outside the correlated tunes (an operator's frequency entry, a scan step) is a carrier boundary: the P25
   machine's landed control-channel tune no longer names the carrier, so a burst heard next is not attributed to it. A
   stream gap, which moves nothing, keeps it. A rigctl reconnect, which crosses no boundary and starts no correlated
   tune, forgets it too: the landing described the old connection. */
int
test_carrier_boundary_forgets_the_landed_cc_tune(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    int rc = 0;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    dsd_trunk_tuning_requests_reset();
    p25_sm_ctx_t* sm = p25_sm_get_ctx();
    p25_sm_init_ctx(sm, opts, state);
    p25_sm_bind_cc_tune_rate(sm, DSD_TRUNK_TUNE_RESULT_OK, 0U, 851250000L, DSD_P25_CC_PHASE_FDMA);
    dsd_engine_carrier_boundary(opts, state, DSD_CARRIER_BOUNDARY_STREAM_GAP, 0);
    rc |= expect_true("boundary: a stream gap keeps the landed tune", p25_sm_cc_rate_landed_hz(sm, opts) == 851250000L);
    dsd_engine_carrier_boundary(opts, state, DSD_CARRIER_BOUNDARY_OPERATOR_TUNE, 0);
    rc |= expect_true("boundary: an operator's tune forgets it", p25_sm_cc_rate_landed_hz(sm, opts) == 0);
    p25_sm_bind_cc_tune_rate(sm, DSD_TRUNK_TUNE_RESULT_OK, 0U, 851250000L, DSD_P25_CC_PHASE_FDMA);
    dsd_engine_carrier_boundary(opts, state, DSD_CARRIER_BOUNDARY_SCAN_STEP, 0);
    rc |= expect_true("boundary: a scan step forgets it", p25_sm_cc_rate_landed_hz(sm, opts) == 0);
    p25_sm_bind_cc_tune_rate(sm, DSD_TRUNK_TUNE_RESULT_OK, 0U, 851250000L, DSD_P25_CC_PHASE_FDMA);
    dsd_engine_rigctl_landing_forget(state);
    rc |= expect_true("boundary: a rigctl reconnect forgets it", p25_sm_cc_rate_landed_hz(sm, opts) == 0);
    p25_sm_init_ctx(sm, NULL, NULL);
    free_test_runtime(opts, state);
    return rc;
}

/* Issue #651: a no-carrier pass that finds the guard taken leaves the playout to the next pass, and with it the
   return to the control channel (which ends the calls): the next pass drains the queued frame under the user's
   switches (both off here) before it returns, so nothing plays, and the return leaves the switches as set (#657). */
int
test_p25_nocarrier_deferred_drain_keeps_the_switches(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    reset_rtl_profile_fakes();
    g_rtl_output_rate = 96000;
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->trunk_enable = 1;
    opts->trunk_is_tuned = 1;
    opts->mod_qpsk = 1;
    opts->slot1_on = 0;
    opts->slot2_on = 0;
    state->rtl_ctx = (RtlSdrContext*)state;
    state->p25_cc_freq = 769868750;
    state->trunk_cc_freq = 769868750;
    state->p25_cc_is_tdma = 0;
    state->p25_p2_active_slot = 0;
    state->lastsynctype = DSD_SYNC_P25P1_POS;
    state->last_cc_sync_time = time(NULL) - 11;
    state->last_vc_sync_time = time(NULL) - 11;
    state->p25_vc_freq[0] = 771056250;
    state->p25_vc_freq[1] = 771056250;
    stage_p25p2_frame(opts, state);

    int rc = 0;
    g_guard_busy_once = 1;
    noCarrier(opts, state);
    rc |= expect_true("p25-nocarrier-deferred-drain-keeps-frame", dsd_p25p2_playout_level(state, 0) == 1);
    rc |= expect_true("p25-nocarrier-deferred-drain-keeps-switches", opts->slot1_on == 0 && opts->slot2_on == 0);
    noCarrier(opts, state);
    rc |= expect_true("p25-nocarrier-deferred-drain-plays-nothing", g_p25p2_blocks == 0);
    rc |= expect_true("p25-nocarrier-return-keeps-switches", opts->slot1_on == 0 && opts->slot2_on == 0);
    rc |= expect_true("p25-nocarrier-deferred-drain-empties", dsd_p25p2_playout_level(state, 0) == 0);
    g_guard_busy_once = 0;
    dsd_udp_audio_hooks_set((dsd_udp_audio_hooks){0});
    free_test_runtime(opts, state);
    return rc;
}
#endif
