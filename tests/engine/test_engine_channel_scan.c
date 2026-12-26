// SPDX-License-Identifier: GPL-3.0-or-later
/* Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com> */

#include <assert.h>
#include <dsd-neo/core/audio.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/channel_label.h>
#include <dsd-neo/core/channel_mode.h>
#include <dsd-neo/core/csv_import.h>
#include <dsd-neo/core/csv_validate.h>
#include <dsd-neo/core/enc_lockout.h>
#include <dsd-neo/core/key_set.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/power.h>
#include <dsd-neo/core/receive_types.h>
#include <dsd-neo/core/received_identity.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/scan_profile.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/core/tetra_publication.h>
#include <dsd-neo/dsp/frame_sync.h>
#include <dsd-neo/dsp/symbol.h>
#include <dsd-neo/engine/analog_call.h>
#include <dsd-neo/engine/channel_scan.h>
#include <dsd-neo/engine/frame_processing.h>
#include <dsd-neo/engine/manual_tune.h>
#include <dsd-neo/engine/scan_entry.h>
#include <dsd-neo/engine/scan_voice_gate.h>
#include <dsd-neo/engine/signal_search.h>
#include <dsd-neo/engine/trunk_scan.h>
#include <dsd-neo/engine/trunk_tuning.h>
#include <dsd-neo/protocol/dmr/dmr.h>
#include <dsd-neo/protocol/tetra/tetra.h>
#include <dsd-neo/runtime/analog_channel.h>
#include <dsd-neo/runtime/channel_scan_hooks.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/decode_mode.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/receive_policy.h>
#include <dsd-neo/runtime/rtl_stream_metrics_hooks.h>
#include <dsd-neo/runtime/scan_mode.h>
#include <dsd-neo/runtime/scan_options.h>
#include <dsd-neo/runtime/scan_row_edit.h>
#include <dsd-neo/runtime/squelch.h>
#include <dsd-neo/runtime/trunk_tuning_hooks.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "channel_gate_fake.h"
#include "manual_tune_pending.h"
#include "scan_analog_internal.h"
#include "scan_entry_internal.h"
#include "scan_landing.h"
#include "scan_owner.h"
#include "scan_quiet.h"
#include "scan_step_untyped.h"
#include "test_env.h"

void dsd_key_set_test_alloc_fail_after(long count);

/* --- Issue #526: scanner sinks and DSP rate, from engine/trunk_tuning.c and core/audio, which this fixture does not
 * link. The stubs record which sink each row commit asked for. --- */
static int g_ensure_analog_calls;
static int g_ensure_digital_calls;
static int g_scan_dsp_rate_hz;

int
dsd_audio_ensure_analog_output(dsd_opts* opts) {
    (void)opts;
    g_ensure_analog_calls++;
    return 0;
}

int
dsd_audio_ensure_digital_output(dsd_opts* opts, const dsd_state* state) {
    (void)state;
    (void)opts;
    g_ensure_digital_calls++;
    return 0;
}

int
dsd_engine_scan_dsp_rate_hz(const dsd_opts* opts, const dsd_state* state) {
    (void)opts;
    (void)state;
    return g_scan_dsp_rate_hz;
}

/* --- Issue #890: the TETRA visit reset (protocol/tetra/tetra.c) and the TED timing the stream applied
 * (trunk_tuning.c), which this fixture does not link: each reset counted, with whether the scan held the TETRA state
 * then and what the frontends were shown (cleared, as the real one clears it); the TED timing is what a test sets. */
static int g_tetra_visit_resets;
static int g_tetra_visit_reset_held;
static int g_tetra_ted_applied;

void
tetra_scan_visit_reset(dsd_opts* opts, dsd_state* state) {
    (void)opts;
    g_tetra_visit_resets++;
    g_tetra_visit_reset_held = state->tetra_ext_scan_held;
    DSD_MEMSET(&state->tetra_sync, 0, sizeof(state->tetra_sync));
    dsd_tetra_publication_reset(&state->tetra_pub);
}

int
dsd_engine_scan_tetra_ted_sps(const dsd_opts* opts, const dsd_state* state) {
    (void)opts;
    (void)state;
    return g_tetra_ted_applied;
}

/* Whether the stream settled on another receive profile than TETRA's (trunk_tuning.c, issue #890): what a test sets. */
static int g_tetra_chain_other;

int
dsd_engine_scan_tetra_chain_settled_other(const dsd_opts* opts, const dsd_state* state) {
    (void)opts;
    (void)state;
    return g_tetra_chain_other;
}

/* The live receive-family requests the RTL front end has accepted (trunk_tuning.c). A case standing in for a command
 * that makes one (the width command, a config apply) moves it. */
static uint32_t g_family_requests;

uint32_t
dsd_engine_scan_family_requests(const dsd_opts* opts) {
    (void)opts;
    return g_family_requests;
}

/* The analog ones among them (trunk_tuning.c, issue #582): a case standing in for a command that asks for the monitor
 * moves both counts. */
static uint32_t g_familyless_supersedes;

uint32_t
dsd_engine_scan_familyless_retune_supersedes(const dsd_opts* opts) {
    (void)opts;
    return g_familyless_supersedes;
}

/* The scan leave's supersede of the family-less retunes outstanding (trunk_tuning.c, issue #582): counted, and it
 * moves the count above as the stream's does. */
static int g_familyless_supersede_calls;

void
dsd_engine_scan_supersede_familyless_retunes(const dsd_opts* opts) {
    (void)opts;
    g_familyless_supersede_calls++;
    g_familyless_supersedes++;
}

/* Whether the staged retune attaches a receive family (trunk_tuning.c), which is all a live request supersedes: an
 * analog row's always does, and a digital row's while the front end still runs the analog family an analog row left it
 * on, which a case says with g_frontend_analog. */
static int g_frontend_analog;

int
dsd_engine_scan_retune_attaches_family(const dsd_opts* opts, const dsd_state* state, int ted_sps) {
    (void)state;
    if (!opts || opts->audio_in_type != AUDIO_IN_RTL) {
        return 0;
    }
    return dsd_opts_is_analog_family(opts) || (ted_sps > 0 && g_frontend_analog);
}

/* The rigctl peer's restore once the scanner leaves its rows (trunk_tuning.c, issue #526): counted, with what the
 * settings in force then ask the peer for -- the session family, the analog demodulator, and whether a row's options
 * still read as the row being tuned. */
static int g_rigctl_restores;
static int g_rigctl_restore_analog_only = -1;
static int g_rigctl_restore_demod = -1;
static int g_rigctl_restore_row_options = -1;

void
dsd_engine_scan_rigctl_restore(const dsd_opts* opts, const dsd_state* state) {
    g_rigctl_restores++;
    g_rigctl_restore_analog_only = opts ? opts->analog_only : -1;
    g_rigctl_restore_demod = opts ? opts->analog_demod : -1;
    g_rigctl_restore_row_options = dsd_engine_scan_tuning_row_options(opts, state) != NULL;
}

static dsd_trunk_tune_result tune_result;
static uint64_t request;
static int tunes;
static int reset_count;
static int last_forget_modulation;
static int expected_nxdn;
static int change_rate_on_tune;
static uint32_t reported_rate = 48000;

static uint32_t
output_rate(void) {
    return reported_rate;
}

static int restored_frontend;
static int expected_frontend_rate = 4800;
static int expected_frontend_levels = 2;
static int expected_frontend_sps = 10;

static int
restore_frontend(int cqpsk, int cqpsk_explicit, int rate, int levels, int filter, int sps) {
    (void)cqpsk_explicit;
    assert(cqpsk == 0 && rate == expected_frontend_rate && levels == expected_frontend_levels
           && sps == expected_frontend_sps);
    assert(filter == DSD_RTL_STREAM_CHANNEL_PROFILE_6K25);
    restored_frontend++;
    return 0;
}

/* What the options said at the tune (issue #526): the row's family and width reach the front end through them, and on
 * the analog family the kind (issue #524). */
static int tuned_analog_only = -1;
static int tuned_nfm_width_hz = -1;
static int tuned_analog_kind = -1;
static int tuned_am_width_hz = -1;
/* The row's own width a rigctl leg would hand its peer (dsd_engine_scan_tuning_row_options()); 0 for none. */
static int tuned_row_width_hz = -1;

/* The stub scanner tunes here model no rigctl leg, so none moved the radio (dsd_engine_scan_tune_moved()), unless a
   case says one did ahead of an RTL leg it scripts a refusal for (issue #644). */
static int g_tune_moved;

int
dsd_engine_scan_tune_moved(void) {
    return g_tune_moved;
}

/* Whether slot 0's call was still open at the tune, and whether the scan ran as the tuner's owner then (issue #671:
   a resume tunes its row as the running scan does, after the manual session's calls have ended). */
static int tune_saw_open_call;
static int tune_saw_scanner_mode = -1;
/* The receiver's side of the squelch (issue #899), the shared stand-in for the stream's gate (channel_gate_fake.h):
   g_rx_squelch is the gate it runs, which every landing and write hands it. A tune's retune is marked a new channel
   (tune_carried), which starts closed where it lands on the analog family (tune_landed_closed says whether it did): at
   once for a tune that lands as it is asked for, when a case lands a pending one (land_pending_tune()), never for one
   that does not land. tune_saw_rx_squelch is what the receiver ran when the tune was issued. */
static dsd_squelch_setting g_rx_squelch;
static dsd_squelch_setting tune_saw_rx_squelch;
static int tune_carried;
static int tune_landed_closed;
/* The frequency the next tune must ask for: every list here sits on 150 MHz unless a case lays out rows on distinct
   frequencies to see which row a step picked (issue #666). */
static long expected_tune_hz = 150000000;
/* A case whose rows run other symbol rates than 4800 (a tetra-dmo row, issue #890) does not hold their timing here. */
static int tune_sps_any;

/* A gate a case watches for: every time the receiver comes to run it is counted. */
static dsd_squelch_setting g_rx_watch;
static int g_rx_watch_hits;

static void
rx_runs(const dsd_squelch_setting* gate) {
    g_rx_squelch = *gate;
    if (dsd_squelch_setting_equal(gate, &g_rx_watch)) {
        g_rx_watch_hits++;
    }
}

/* The receiver lands the last tune's retune: a new channel, closed on the analog family. */
static void
land_tune_channel(void) {
    channel_gate_fake_land(tune_carried, tuned_analog_only == 1);
    tune_landed_closed = channel_gate_fake_closed();
}

dsd_trunk_tune_result
dsd_engine_scan_tune_to_freq(dsd_opts* opts, dsd_state* state, long freq, int sps, int new_channel, uint64_t* out) {
    if (freq != expected_tune_hz) {
        DSD_FPRINTF(stderr, "tune to %ld Hz, want %ld Hz\n", freq, expected_tune_hz);
    }
    assert(freq == expected_tune_hz);
    assert(opts->frame_nxdn48 == expected_nxdn);
    dsd_call_snapshot open_call;
    tune_saw_open_call = dsd_call_state_get(state, 0U, &open_call) > 0 && open_call.phase == DSD_CALL_PHASE_ACTIVE;
    tune_saw_scanner_mode = opts->scanner_mode;
    tune_saw_rx_squelch = g_rx_squelch;
    tune_carried = new_channel;
    tune_landed_closed = -1;
    tuned_analog_only = opts->analog_only;
    tuned_nfm_width_hz = opts->analog_nfm_bandwidth_hz;
    tuned_analog_kind = opts->analog_demod;
    tuned_am_width_hz = opts->analog_am_bandwidth_hz;
    const dsd_scan_option_values* row = dsd_engine_scan_tuning_row_options(opts, state);
    tuned_row_width_hz = row && (row->present & DSD_SCAN_OPT_BANDWIDTH) ? row->channel_bw_hz : 0;
    assert(tune_sps_any || sps == (change_rate_on_tune ? (int)reported_rate / 4800 : (expected_nxdn ? 20 : 10)));
    if (change_rate_on_tune) {
        assert(tunes < 100);
        reported_rate = reported_rate == 48000 ? 96000 : 48000;
    }
    (void)state;
    tunes++;
    request = dsd_trunk_tuning_request_begin();
    *out = request;
    if (tune_result == DSD_TRUNK_TUNE_RESULT_PENDING) {
        dsd_trunk_tuning_request_mark_ready(request);
    } else {
        if (tune_result == DSD_TRUNK_TUNE_RESULT_OK) {
            land_tune_channel();
        }
        dsd_trunk_tuning_request_complete(request, tune_result);
    }
    return tune_result;
}

/* The controller lands the pending tune's retune, and then publishes its outcome. */
static void
land_pending_tune(uint64_t id) {
    land_tune_channel();
    dsd_trunk_tuning_request_publish(id, DSD_TRUNK_TUNE_RESULT_OK);
}

/* A hook table with the receiver's gate stand-in: @p rate for the output rate, the rest of the stream unset. */
static dsd_rtl_stream_metrics_hooks
rx_gate_hooks(unsigned int (*rate)(void)) {
    dsd_rtl_stream_metrics_hooks hooks;
    DSD_MEMSET(&hooks, 0, sizeof hooks);
    hooks.output_rate_hz = rate;
    channel_gate_fake_install(&hooks);
    return hooks;
}

/* The pause in place forgets the carrier's decoding (engine.c, received_identity.c, dmr_ras.c; issue #671): counted,
   with what was still in force when it ran -- slot 0's call open, the row's key and its voice hold -- so a pause that
   forgot before the calls ended, or after the configured keys and policy came back, shows up. */
static int g_forget_carrier_calls;
static int g_forget_carrier_saw_open_call;
static unsigned long long g_forget_carrier_saw_r;
static int g_forget_carrier_saw_hold_ms;
static int g_rxid_resets;
static int g_ras_resets;

void
dsd_engine_forget_carrier_decoding(dsd_opts* opts, dsd_state* state) {
    dsd_call_snapshot call;
    g_forget_carrier_calls++;
    g_forget_carrier_saw_open_call = dsd_call_state_get(state, 0U, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE;
    g_forget_carrier_saw_r = state->R;
    g_forget_carrier_saw_hold_ms = opts->scan_voice_hold_ms;
}

void
dsd_rxid_reset(dsd_state* state) {
    (void)state;
    g_rxid_resets++;
}

void
dmr_ras_reset(dsd_state* state) {
    (void)state;
    g_ras_resets++;
}

/* A resume forgets the legacy tune caches (trunk_tuning.c, B2): counted. */
static int g_legacy_cache_forgets;

void
dsd_engine_legacy_tune_caches_forget(void) {
    g_legacy_cache_forgets++;
}

/* The -Y landing's quiet-check publication (engine.c, issue #834), which ENGINE_NO_CARRIER_RESET drives. */
void
dsd_engine_scan_quiet_publish_row(const dsd_opts* opts, dsd_state* state) {
    (void)opts;
    (void)state;
}

/* The untyped step's entry (engine.c), which ENGINE_NO_CARRIER_RESET drives for real: here a scripted result, with the
   row asked for and whether slot 0's call was still open when the row was tuned. An OK commits the row's cursor, as the
   real one does. */
static int g_untyped_enter_result = DSD_UNTYPED_STEP_OK;
static int g_untyped_enter_calls;
static int g_untyped_enter_row = -1;
static int g_untyped_enter_saw_open_call;

int
dsd_engine_scan_untyped_enter_row(dsd_opts* opts, dsd_state* state, int row, double now) {
    (void)opts;
    (void)now;
    dsd_call_snapshot call;
    g_untyped_enter_calls++;
    g_untyped_enter_row = row;
    g_untyped_enter_saw_open_call = dsd_call_state_get(state, 0U, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE;
    if (g_untyped_enter_result == DSD_UNTYPED_STEP_OK) {
        state->lcn_freq_roll = row + 1;
    }
    return g_untyped_enter_result;
}

/* The untyped go-to (engine.c), which ENGINE_NO_CARRIER_RESET drives for real: here the row asked for, answered
   with a scripted result (issue #644). */
static int g_untyped_goto_calls;
static int g_untyped_goto_row = -1;

dsd_scan_goto_result
dsd_engine_scan_untyped_goto_row(dsd_opts* opts, dsd_state* state, int row) {
    (void)opts;
    (void)state;
    g_untyped_goto_calls++;
    g_untyped_goto_row = row;
    return DSD_SCAN_GOTO_PENDING;
}

/* The conventional NFM call's end (issue #637): when it ran, and whether slot 0's call was still open for it to close
   its recording against. */
static int analog_call_end_calls;
static int analog_call_end_saw_open_call;

void
dsd_engine_analog_call_end(dsd_opts* opts, dsd_state* state) {
    (void)opts;
    dsd_call_snapshot call;
    analog_call_end_calls++;
    analog_call_end_saw_open_call += dsd_call_state_get(state, 0U, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE;
}

void
dsd_engine_reset_no_carrier_state(dsd_opts* opts, dsd_state* state) {
    assert(opts->scanner_mode == 1);
    (void)state;
    reset_count++;
}

/* The carrier boundary every row commit runs before the reset (issue #575). */
static int untrunked_forget_count;

void
dsd_engine_carrier_boundary(dsd_opts* opts, dsd_state* state, dsd_carrier_boundary_kind kind, int guard_held) {
    assert(opts->scanner_mode == 1);
    assert(kind == DSD_CARRIER_BOUNDARY_SCAN_STEP);
    (void)state;
    (void)guard_held;
    untrunked_forget_count++;
}

void
dsd_frame_sync_reset_acquisition(const dsd_opts* opts, dsd_state* state, int forget) {
    (void)opts;
    last_forget_modulation = forget;
    state->synctype = DSD_SYNC_NONE;
    state->profile_proof_valid = 0;
    state->symbol_history_count = 0;
    state->sps_hunt_counter = 0;
    /* The real reset also forgets the received tone (issue #522; pinned by
       FRAME_SYNC_INTERNAL_HELPERS). Mirrored here so a row commit or a leave that stopped
       calling it, or that seeded the tone again afterwards, shows up in their assertions. */
    const uint32_t generation = state->analog_rx.generation + 1U;
    DSD_MEMSET(&state->analog_rx, 0, sizeof(state->analog_rx));
    state->analog_rx.generation = generation;
}

/* A tone the previous row left on the publication, as the analog tap would. */
static void
seed_received_tone(dsd_state* state) {
    state->analog_rx.carrier_open = 1;
    state->analog_rx.tone_state = DSD_ANALOG_TONE_STATE_LOCKED;
    state->analog_rx.tone_kind = DSD_ANALOG_TONE_KIND_CTCSS;
    state->analog_rx.ctcss_tenths_hz = 1000;
}

/* A DCS code the previous row left on the publication (issue #523): D023N. */
static void
seed_received_code(dsd_state* state) {
    state->analog_rx.carrier_open = 1;
    state->analog_rx.tone_state = DSD_ANALOG_TONE_STATE_LOCKED;
    state->analog_rx.tone_kind = DSD_ANALOG_TONE_KIND_DCS;
    state->analog_rx.dcs_code = 023;
    state->analog_rx.dcs_inverted = 0;
}

static int
received_tone_cleared(const dsd_state* state) {
    return state->analog_rx.tone_state != DSD_ANALOG_TONE_STATE_LOCKED && state->analog_rx.ctcss_tenths_hz == 0
           && state->analog_rx.dcs_code == 0 && state->analog_rx.dcs_inverted == 0
           && state->analog_rx.tone_kind == DSD_ANALOG_TONE_KIND_NONE && state->analog_rx.carrier_open == 0;
}

/* How many times the leave dropped the decoder's part-collected analog monitor block. */
static int analog_block_resets;

void
dsd_symbol_analog_block_reset(dsd_state* state) {
    (void)state;
    analog_block_resets++;
}

void
dsd_scan_voice_gate_note_retune(dsd_state* state, double now) {
    state->last_cc_sync_time_m = now;
    /* The production note_retune opens the per-visit window for the cap (issue #507) as well
     * as for the voice gate, so the rows below can see that the commit anchored a visit. */
    state->scan_visit_since_m = now;
}

static void
test_option_commit_boundary(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    opts->scanner_mode = 1;
    opts->audio_in_type = AUDIO_IN_WAV;
    opts->wav_sample_rate = 48000;
    opts->frame_dstar = 1;
    opts->aggressive_framesync = 1;
    opts->scan_voice_hold_ms = 2000;
    state->samplesPerSymbol = 10;
    state->R = 999;
    state->lcn_freq_count = 2;
    *dsd_state_trunk_lcn_slot(state, 0) = *dsd_state_trunk_lcn_slot(state, 1) = 150000000;
    assert(dsd_channel_mode_set(state, 0, DSD_SCAN_MODE_DMR) == 0);
    dsd_scan_row_profile* profile = (dsd_scan_row_profile*)calloc(1, sizeof(*profile));
    assert(profile);
    profile->values.present = DSD_SCAN_OPT_FORCE | DSD_SCAN_OPT_CRC | DSD_SCAN_OPT_HOLD;
    profile->values.force = 0x21;
    profile->values.hold_ms = 4000;
    assert(dsd_channel_profile_set(state, 0, profile) == 0);
    dsd_key_set keys = {0};
    keys.present = 1;
    keys.scalars.R = keys.scalars.RR = 0x123456789ULL;
    assert(dsd_state_trunk_lcn_keys_set(state, 0, &keys) == 0);
    expected_nxdn = 0;
    tune_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    assert(dsd_engine_channel_scan_step(opts, state) == 0);
    assert(state->R == 999 && state->M == 0 && opts->scan_voice_hold_ms == 2000);
    dsd_trunk_tuning_request_publish(request, DSD_TRUNK_TUNE_RESULT_FAILED);
    assert(!dsd_engine_channel_scan_pending(opts, state));
    assert(state->R == 999 && state->M == 0 && opts->aggressive_framesync == 1);
    state->lcn_freq_roll = 0;
    assert(dsd_engine_channel_scan_step(opts, state) == 0);
    dsd_trunk_tuning_request_publish(request, DSD_TRUNK_TUNE_RESULT_OK);
    assert(!dsd_engine_channel_scan_pending(opts, state));
    assert(state->R == 0x123456789ULL && state->RR == state->R && state->M == 0x21);
    assert(opts->scan_voice_hold_ms == 4000 && !opts->aggressive_framesync && opts->dmr_crc_relaxed_default);
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    assert(dsd_engine_channel_scan_step_manual(opts, state) == 1);
    assert(state->R == 999 && state->M == 0 && opts->scan_voice_hold_ms == 2000 && opts->aggressive_framesync == 1);
    dsd_engine_channel_scan_leave(opts, state);
    dsd_scan_keys_leave(state);
    dsd_state_trunk_lcn_free(state);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    tunes = reset_count = 0;
}

static int tetra_ext_cleanups;

static void
count_tetra_ext_cleanup(void* ptr) {
    tetra_ext_cleanups++;
    free(ptr);
}

/* What a TETRA session holds, there as planted: its decoder flag, its state extension, the burst the frame sync
 * captured for it and its publication. */
static int
tetra_session_whole(const dsd_opts* opts, const dsd_state* state, const void* ext) {
    return opts->frame_tetra == 1 && dsd_state_ext_get(state, DSD_STATE_EXT_PROTO_TETRA) == ext
           && tetra_ext_cleanups == 0 && state->tetra_sync.polarity == 1
           && state->tetra_pub.mode == DSD_TETRA_MODE_TMO_DOWNLINK;
}

/* A TETRA session's typed row that fails before it commits, its tune refused at once or failed in flight, goes back
 * to the TETRA session whole: the row is staged for its tune (dsd_scan_mode_prepare()) without leaving TETRA. The row
 * that commits leaves TETRA as its preset does, and the end of the scan brings the configured TETRA decoder back. */
static void
test_tetra_session_survives_a_failed_row(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    int* ext = (int*)calloc(1, sizeof(int));
    assert(opts && state && ext);
    opts->scanner_mode = 1;
    opts->audio_in_type = AUDIO_IN_WAV;
    opts->wav_sample_rate = 48000;
    opts->pulse_digi_out_channels = 1;
    opts->pulse_digi_rate_out = 8000;
    assert(dsd_apply_decode_mode_preset(DSDCFG_MODE_TETRA, DSD_DECODE_PRESET_PROFILE_CLI, opts, state) == 0);
    assert(dsd_state_ext_set(state, DSD_STATE_EXT_PROTO_TETRA, ext, count_tetra_ext_cleanup) == 0);
    tetra_ext_cleanups = 0;
    state->tetra_sync.polarity = 1;
    state->tetra_pub.mode = DSD_TETRA_MODE_TMO_DOWNLINK;
    state->lcn_freq_count = 1;
    *dsd_state_trunk_lcn_slot(state, 0) = 150000000;
    assert(dsd_channel_mode_set(state, 0, DSD_SCAN_MODE_DMR) == 0);
    expected_nxdn = 0;

    tune_result = DSD_TRUNK_TUNE_RESULT_FAILED;
    assert(dsd_engine_channel_scan_step(opts, state) == -1);
    assert(tetra_session_whole(opts, state, ext));

    state->lcn_freq_roll = 0;
    tune_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    assert(dsd_engine_channel_scan_step(opts, state) == 0);
    assert(tetra_session_whole(opts, state, ext));
    dsd_trunk_tuning_request_publish(request, DSD_TRUNK_TUNE_RESULT_FAILED);
    assert(!dsd_engine_channel_scan_pending(opts, state));
    assert(tetra_session_whole(opts, state, ext));

    state->lcn_freq_roll = 0;
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    assert(dsd_engine_channel_scan_step(opts, state) == 1);
    assert(opts->frame_tetra == 0 && opts->frame_dmr == 1);
    assert(dsd_state_ext_get(state, DSD_STATE_EXT_PROTO_TETRA) == NULL && tetra_ext_cleanups == 1);
    assert(state->tetra_sync.polarity == 0 && state->tetra_pub.mode == DSD_TETRA_MODE_NONE);
    dsd_engine_channel_scan_leave(opts, state);
    assert(opts->frame_tetra == 1 && opts->frame_dmr == 0);
    dsd_state_trunk_lcn_free(state);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    tunes = reset_count = 0;
    dsd_trunk_tuning_requests_reset();
}

/* Rows that carry options but declare no mode still belong to the typed scanner: the legacy
 * scanner applies keys but never row options. Edits to the row-scoped policy (mutes, voice
 * gate) beneath a staged tune take effect without restaging it, whereas a keyring change
 * during the tune window restages so the commit re-prepares against the current globals. */
static void
test_option_only_rows_and_policy_edits(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    opts->scanner_mode = 1;
    opts->audio_in_type = AUDIO_IN_WAV;
    opts->wav_sample_rate = 48000;
    opts->frame_dstar = 1;
    opts->dmr_mute_encL = opts->dmr_mute_encR = 1;
    opts->scan_voice_hold_ms = 2000;
    opts->scan_voice_qualify_ms = 1000;
    opts->scan_max_visit_ms = 15000;
    state->samplesPerSymbol = 10;
    state->lcn_freq_count = 1;
    *dsd_state_trunk_lcn_slot(state, 0) = 150000000;
    assert(!dsd_channel_modes_present(state));
    dsd_scan_row_profile* profile = (dsd_scan_row_profile*)calloc(1, sizeof(*profile));
    assert(profile);
    profile->values.present = DSD_SCAN_OPT_HOLD | DSD_SCAN_OPT_MUTE_DMR | DSD_SCAN_OPT_MAX_VISIT;
    profile->values.hold_ms = 4000;
    profile->values.mute_dmr = 0;
    profile->values.max_visit_ms = 45000;
    assert(dsd_channel_profile_set(state, 0, profile) == 0);
    assert(dsd_channel_modes_present(state) && dsd_channel_mode_get(state, 0) == DSD_SCAN_MODE_INHERIT);

    expected_nxdn = 0;
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    state->scan_visit_since_m = -1.0;
    assert(dsd_engine_channel_scan_step(opts, state) == 1);
    assert(opts->scan_voice_hold_ms == 4000 && opts->dmr_mute_encL == 0 && opts->dmr_mute_encR == 0);
    assert(opts->frame_dstar == 1);
    /* The commit is what parks the receiver, so the commit is what opens the per-visit window the
     * cap measures (issue #507) -- with the row's own cap in force, not the global. */
    assert(opts->scan_max_visit_ms == 45000 && state->scan_visit_since_m >= 0.0);

    /* A policy edit during an outstanding request: the commit proceeds without a retry. */
    state->lcn_freq_roll = 0;
    tune_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    assert(dsd_engine_channel_scan_step(opts, state) == 0);
    assert(dsd_scan_mode_suspend(opts, state));
    assert(opts->scan_voice_hold_ms == 2000 && opts->dmr_mute_encL == 1 && opts->scan_max_visit_ms == 15000);
    opts->scan_voice_qualify_ms = 1500;
    opts->scan_max_visit_ms = 20000;
    opts->unmute_encrypted_p25 = 1;
    assert(dsd_scan_mode_resume(opts, state) == 0);
    assert(opts->scan_voice_hold_ms == 4000 && opts->dmr_mute_encL == 0 && opts->scan_voice_qualify_ms == 1500);
    /* An edited global beneath a staged tune does not dislodge the row's cap. */
    assert(opts->scan_max_visit_ms == 45000);
    const int before_policy_edit = tunes;
    dsd_trunk_tuning_request_publish(request, DSD_TRUNK_TUNE_RESULT_OK);
    assert(dsd_engine_channel_scan_pending(opts, state) == 0);
    assert(tunes == before_policy_edit && opts->scan_voice_qualify_ms == 1500 && opts->unmute_encrypted_p25 == 1);
    /* And a row cap is policy, not acquisition: the cycle above restaged nothing. */
    assert(opts->scan_max_visit_ms == 45000);

    /* A keyring change during an outstanding request restages, and the eventual leave hands
     * back the globals as edited rather than the copy prepared before the edit. */
    dsd_key_set keys = {0};
    keys.present = 1;
    keys.scalars.R = keys.scalars.RR = 0x55;
    assert(dsd_state_trunk_lcn_keys_set(state, 0, &keys) == 0);
    state->lcn_freq_roll = 0;
    tune_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    assert(dsd_engine_channel_scan_step(opts, state) == 0);
    dsd_scan_keys_suspend(state);
    state->rkey_array[3] = 777;
    state->rkey_array_loaded[3] = 1;
    dsd_scan_keys_resume(state);
    dsd_enc_lockout_bump_key_epoch(state);
    const int before_key_edit = tunes;
    dsd_trunk_tuning_request_publish(request, DSD_TRUNK_TUNE_RESULT_OK);
    assert(dsd_engine_channel_scan_pending(opts, state) == 1);
    assert(tunes == before_key_edit && state->R == 0);
    /* The receiver moved, but its outgoing profile must remain gated if restaging
     * runs out of memory. Repeated sync service passes cannot bypass that gate. */
    dsd_key_set_test_alloc_fail_after(0);
    for (int i = 0; i < 3; i++) {
        assert(dsd_engine_channel_scan_pending(opts, state) == 1);
        state->synctype = DSD_SYNC_DMR_BS_VOICE_POS;
        assert(dsd_engine_channel_scan_service_sync(opts, state) == 0);
        assert(state->synctype == DSD_SYNC_NONE);
        assert(dsd_engine_channel_scan_waiting(state));
        assert(tunes == before_key_edit && state->R == 0);
    }
    dsd_key_set_test_alloc_fail_after(-1);
    /* A deferred or rejected retry can retire its tune-ledger gate, but the
     * receiver is still on an uncommitted row. Keep decoding closed and allow
     * ordinary scanning to recover instead of trapping it on the failed row. */
    tune_result = DSD_TRUNK_TUNE_RESULT_DEFERRED;
    assert(dsd_engine_channel_scan_pending(opts, state) == 0);
    assert(!dsd_engine_channel_scan_waiting(state));
    assert(dsd_trunk_tuning_frame_is_dispatchable(dsd_trunk_tuning_generation(), 1));
    assert(!dsd_engine_channel_scan_service_sync(opts, state));
    tune_result = DSD_TRUNK_TUNE_RESULT_FAILED;
    assert(dsd_engine_channel_scan_step(opts, state) == -1);
    assert(!dsd_engine_channel_scan_waiting(state));
    assert(!dsd_engine_channel_scan_service_sync(opts, state));
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    assert(dsd_engine_channel_scan_step(opts, state) == 1);
    assert(dsd_engine_channel_scan_service_sync(opts, state) == 1);
    assert(tunes == before_key_edit + 3 && state->R == 0x55 && state->scan_keys_active_set);
    assert(state->rkey_array[3] == 0 && !state->rkey_array_loaded[3]);
    dsd_engine_channel_scan_leave(opts, state);
    dsd_scan_keys_leave(state);
    assert(state->R == 0 && state->rkey_array[3] == 777 && state->rkey_array_loaded[3]);
    assert(opts->scan_voice_hold_ms == 2000 && opts->dmr_mute_encL == 1 && opts->scan_voice_qualify_ms == 1500);
    assert(opts->scan_max_visit_ms == 20000);
    dsd_state_trunk_lcn_free(state);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    tunes = reset_count = 0;
}

/* The per-visit cap is a row-scoped option like the voice-gate windows (issue #507): a row that
 * carries one wins while it is on air, a row that carries none inherits the global, a row `0`
 * switches the cap off for that row alone, and leaving the scan hands the configured global back
 * rather than saving whichever row happened to be parked. */
static void
test_row_max_visit_override_and_inherit(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    opts->scanner_mode = 1;
    opts->audio_in_type = AUDIO_IN_WAV;
    opts->wav_sample_rate = 48000;
    opts->frame_dstar = 1;
    opts->scan_max_visit_ms = 15000;
    state->samplesPerSymbol = 10;
    state->lcn_freq_count = 3;
    for (int row = 0; row < 3; row++) {
        *dsd_state_trunk_lcn_slot(state, row) = 150000000;
    }
    dsd_scan_row_profile* row_override = (dsd_scan_row_profile*)calloc(1, sizeof(*row_override));
    assert(row_override);
    row_override->values.present = DSD_SCAN_OPT_MAX_VISIT;
    row_override->values.max_visit_ms = 45000;
    assert(dsd_channel_profile_set(state, 0, row_override) == 0);
    dsd_scan_row_profile* row_off = (dsd_scan_row_profile*)calloc(1, sizeof(*row_off));
    assert(row_off);
    row_off->values.present = DSD_SCAN_OPT_MAX_VISIT;
    row_off->values.max_visit_ms = 0;
    assert(dsd_channel_profile_set(state, 2, row_off) == 0);

    expected_nxdn = 0;
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    state->scan_visit_since_m = -1.0;
    assert(dsd_engine_channel_scan_step(opts, state) == 1);
    assert(opts->scan_max_visit_ms == 45000 && state->lcn_freq_roll == 1);
    assert(state->scan_visit_since_m >= 0.0);
    /* Row 1 carries no override, so the global applies again. */
    assert(dsd_engine_channel_scan_step(opts, state) == 1);
    assert(opts->scan_max_visit_ms == 15000 && state->lcn_freq_roll == 2);
    /* Row 2 asks for 0: off for that row even though the global is set. */
    assert(dsd_engine_channel_scan_step(opts, state) == 1);
    assert(opts->scan_max_visit_ms == 0 && state->lcn_freq_roll == 3);
    dsd_engine_channel_scan_leave(opts, state);
    assert(opts->scan_max_visit_ms == 15000);
    dsd_state_trunk_lcn_free(state);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    tunes = reset_count = 0;
}

/* --- Issue #521: per-row squelch overrides --- */

static int g_squelch_pushes;
static double g_squelch_pushed = -1.0;
static int g_squelch_warnings;
static char g_squelch_warning_rows[8][96];

static void
record_squelch_push(double mean_power) {
    g_squelch_pushes++;
    g_squelch_pushed = mean_power;
}

static int g_analog_warnings;
static char g_analog_warning_rows[8][384];

static void
count_squelch_warnings(dsd_neo_log_level_t level, const char* text, void* ctx) {
    (void)ctx;
    if (level == LOG_LEVEL_WARN && text
        && (strstr(text, "analog channel's squelch") || strstr(text, "--nfm-bandwidth-hz")
            || strstr(text, "--am-bandwidth-hz") || strstr(text, "skipped at every visit"))) {
        if (g_analog_warnings < 8) {
            DSD_SNPRINTF(g_analog_warning_rows[g_analog_warnings], sizeof g_analog_warning_rows[0], "%s", text);
        }
        g_analog_warnings++;
        return;
    }
    if (level == LOG_LEVEL_WARN && text && strstr(text, "--squelch-db")) {
        if (g_squelch_warnings < 8) {
            DSD_SNPRINTF(g_squelch_warning_rows[g_squelch_warnings], sizeof g_squelch_warning_rows[0], "%s", text);
        }
        g_squelch_warnings++;
    }
}

static int
squelch_level_is(double level, double db) {
    const double expected = dsd_squelch_level_from_sql(db);
    return fabs(level - expected) <= 1e-9 * fmax(fabs(level), fabs(expected));
}

/* Rows in succession -- a threshold, the same threshold again, an explicit off and one that
 * inherits. The RTL demod hears each row's level through the runtime hook, once per change and
 * never the configured default in between; dsd_opts carries the same level for the gates that
 * read it. The DECODE_IQ_SCAN_NXDN48_SQUELCH_* replays put a row's level through the real demod
 * gate, and ENGINE_SCAN_SQUELCH_GATE the frame-sync gate through trunk-scan targets. A manual
 * step, an operator edit beneath a row and the scan teardown each leave the configured default
 * where the operator put it. */
static void
test_row_squelch_threshold_off_inherit(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    opts->scanner_mode = 1;
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->wav_sample_rate = 48000;
    opts->frame_dstar = 1;
    opts->rtl_squelch_level = dsd_squelch_level_from_sql(-80.0);
    state->samplesPerSymbol = 10;
    state->lcn_freq_count = 4;
    for (int row = 0; row < 4; row++) {
        *dsd_state_trunk_lcn_slot(state, row) = 150000000;
    }
    const int row_db[] = {-60, -60, 0};
    for (int row = 0; row < 3; row++) {
        dsd_scan_row_profile* profile = (dsd_scan_row_profile*)calloc(1, sizeof(*profile));
        assert(profile);
        profile->values.present = DSD_SCAN_OPT_SQUELCH;
        profile->values.squelch_db = row_db[row];
        assert(dsd_channel_profile_set(state, (size_t)row, profile) == 0);
    }
    const dsd_rtl_stream_metrics_hooks hooks = {.output_rate_hz = output_rate,
                                                .set_channel_squelch = record_squelch_push};
    dsd_rtl_stream_metrics_hooks_set(&hooks);
    g_squelch_pushes = 0;
    g_squelch_warnings = 0;
    expected_nxdn = 0;
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;

    assert(dsd_engine_channel_scan_step(opts, state) == 1);
    assert(state->lcn_freq_roll == 1 && squelch_level_is(opts->rtl_squelch_level, -60.0));
    assert(g_squelch_pushes == 1 && squelch_level_is(g_squelch_pushed, -60.0));

    /* The same threshold on the next row: nothing for the demod to hear. */
    assert(dsd_engine_channel_scan_step(opts, state) == 1);
    assert(state->lcn_freq_roll == 2 && squelch_level_is(opts->rtl_squelch_level, -60.0));
    assert(g_squelch_pushes == 1);

    assert(dsd_engine_channel_scan_step(opts, state) == 1);
    assert(state->lcn_freq_roll == 3 && dsd_squelch_is_off(opts->rtl_squelch_level));
    assert(g_squelch_pushes == 2 && dsd_squelch_is_off(g_squelch_pushed));

    assert(dsd_engine_channel_scan_step(opts, state) == 1);
    assert(state->lcn_freq_roll == 4 && squelch_level_is(opts->rtl_squelch_level, -80.0));
    assert(g_squelch_pushes == 3 && squelch_level_is(g_squelch_pushed, -80.0));

    /* A manual step wraps to the threshold row. */
    assert(dsd_engine_channel_scan_step_manual(opts, state) == 1);
    assert(state->lcn_freq_roll == 1 && squelch_level_is(opts->rtl_squelch_level, -60.0));
    assert(g_squelch_pushes == 4 && squelch_level_is(g_squelch_pushed, -60.0));

    /* The operator edits the default beneath the row: the row keeps its threshold, and the
     * demod is re-told the row's level after the edit, not left on the new default. */
    const int before_edit = g_squelch_pushes;
    assert(dsd_scan_mode_suspend(opts, state));
    assert(squelch_level_is(opts->rtl_squelch_level, -80.0));
    opts->rtl_squelch_level = dsd_squelch_level_from_sql(-75.0);
    assert(dsd_scan_mode_resume(opts, state) == 0);
    assert(squelch_level_is(opts->rtl_squelch_level, -60.0));
    assert(g_squelch_pushes == before_edit + 1 && squelch_level_is(g_squelch_pushed, -60.0));
    assert(squelch_level_is(dsd_scan_mode_configured_view(state)->rtl_squelch_level, -75.0));

    /* Teardown hands back the edited default, pushed once. */
    dsd_engine_channel_scan_leave(opts, state);
    assert(squelch_level_is(opts->rtl_squelch_level, -75.0));
    assert(g_squelch_pushes == before_edit + 2 && squelch_level_is(g_squelch_pushed, -75.0));
    /* An RTL input gates acquisition itself, so nothing needed saying. */
    assert(g_squelch_warnings == 0);

    dsd_rtl_stream_metrics_hooks_set(NULL);
    dsd_state_trunk_lcn_free(state);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    tunes = reset_count = 0;
}

/* Issue #899: the analog default through the real -Y coordinator, its preparation and its retune included, under the
 * round-7 rule ("closed start, no IDs"). Rows in succession on an NFM session of a radio input with
 * --squelch-analog-default noise+10 and no squelch of its own: an nfm row with none (the default), an am row with its
 * own --squelch off, a dmr row (off, the session's own), an nfm row with none again, then a dmr row and an nfm row
 * whose tunes are pending until the radio lands. Each row's retune is a new channel; the receiver keeps the row on
 * air's gate until the retune lands, starts an analog row closed there, runs a digital row's landing on the digital
 * gate (the session's own: never the analog default, round 7), and opens an analog row only on the gate the decoder
 * writes once it commits the row: the row's own, resolved then. A tune that fails moves nothing. */
static int
squelch_is(const dsd_squelch_setting* got, int mode, int margin) {
    if (mode != DSD_SQUELCH_MODE_LEVEL) {
        return got->mode == mode && got->margin_db == margin;
    }
    return dsd_squelch_setting_is_off(got);
}

/* The scope's entry points settle the receiver through the engine (issue #899), as the engine's run installs it
   (dsd_engine_run_install_hooks()). */
static void
gate_install_resume_settle(void) {
    dsd_receiver_gate_settle_hook_set(dsd_engine_receiver_gate_settle_now);
}

static void
gate_clear_hooks(void) {
    dsd_receiver_gate_settle_hook_set(NULL);
    channel_gate_fake_before_write(NULL);
}

/* The stream opens on the session's family, closed on the analog one, under the session's own squelch the decoder
   resolves for the start whatever is outstanding (round 10: never a row's own, which the options may hold), and the
   decoder writes the gate it resolves to at its next settle with nothing outstanding
   (svc_rtl_open_on_the_channel_squelch_locked()). */
static void
gate_open(dsd_opts* opts, dsd_state* state) {
    dsd_squelch_setting gate;
    dsd_squelch_setting digital;
    dsd_squelch_setting session;
    (void)dsd_engine_receiver_gate_resolve_start(opts, state, &gate, &digital, &session);
    channel_gate_fake_open(opts->analog_only == 1, &session, rx_runs);
    dsd_engine_receiver_gate_due();
    dsd_engine_receiver_gate_settle(opts, state, 0);
}

/* Round 8: the digital family's gate is the session's, never an outgoing analog row's own. With session squelch Off, an
   nfm row with its own -1 dB rotates to a dmr row with none: the dmr landing runs Off from its first block, before the
   decoder's write at the row commit, and the commit keeps Off. */
static void
test_digital_landing_after_analog_row_runs_the_session_gate(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    opts->scanner_mode = 1;
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->wav_sample_rate = 48000;
    opts->analog_only = 1;
    opts->analog_demod = DSD_ANALOG_DEMOD_FM;
    state->samplesPerSymbol = 10;
    state->lcn_freq_count = 2;
    const dsd_scan_mode modes[] = {DSD_SCAN_MODE_NFM, DSD_SCAN_MODE_DMR};
    for (int row = 0; row < 2; row++) {
        *dsd_state_trunk_lcn_slot(state, row) = 150000000;
        assert(dsd_channel_mode_set(state, (size_t)row, modes[row]) == 0);
    }
    dsd_scan_row_profile* profile = (dsd_scan_row_profile*)calloc(1, sizeof(*profile));
    assert(profile);
    profile->values.present = DSD_SCAN_OPT_SQUELCH;
    profile->values.squelch_db = -1;
    assert(dsd_channel_profile_set(state, 0, profile) == 0);
    const dsd_rtl_stream_metrics_hooks hooks = rx_gate_hooks(output_rate);
    dsd_rtl_stream_metrics_hooks_set(&hooks);
    gate_install_resume_settle();
    gate_open(opts, state);
    assert(dsd_squelch_setting_is_off(&g_rx_squelch) && !channel_gate_fake_closed());
    expected_nxdn = 0;
    const dsd_squelch_setting row_own = dsd_squelch_setting_of_level(dsd_squelch_level_from_sql(-1.0));
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    assert(dsd_engine_channel_scan_step(opts, state) == 1);
    assert(!channel_gate_fake_closed() && dsd_squelch_setting_equal(&g_rx_squelch, &row_own));
    tune_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    assert(dsd_engine_channel_scan_step(opts, state) == 0);
    land_pending_tune(request);
    if (tune_landed_closed != 0 || !dsd_squelch_setting_is_off(&g_rx_squelch)) {
        DSD_FPRINTF(stderr,
                    "dmr landing after the nfm row's own -1 dB: closed %d, runs mode %d level %g; want Off before the "
                    "commit\n",
                    tune_landed_closed, g_rx_squelch.mode, g_rx_squelch.level);
        assert(0);
    }
    assert(!dsd_engine_channel_scan_pending(opts, state));
    assert(dsd_squelch_setting_is_off(&g_rx_squelch) && !channel_gate_fake_closed());
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    dsd_engine_channel_scan_leave(opts, state);

    gate_clear_hooks();
    dsd_rtl_stream_metrics_hooks_set(NULL);
    dsd_state_trunk_lcn_free(state);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    tunes = reset_count = 0;
}

/* Round 9: the same between two digital rows. A digital row's own squelch is its gate, and still belongs to that row:
   with session squelch Off, a dmr row with its own -40 dB rotates to a dmr row with none, and the second row's landing
   runs Off from its first block (its first frames pass), before the decoder's write at the row commit, which keeps Off.
   Before round 9 the landing ran the outgoing row's -40 dB until that commit. */
static void
test_digital_landing_after_digital_row_runs_the_session_gate(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    opts->scanner_mode = 1;
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->wav_sample_rate = 48000;
    state->samplesPerSymbol = 10;
    state->lcn_freq_count = 2;
    for (int row = 0; row < 2; row++) {
        *dsd_state_trunk_lcn_slot(state, row) = 150000000;
        assert(dsd_channel_mode_set(state, (size_t)row, DSD_SCAN_MODE_DMR) == 0);
    }
    dsd_scan_row_profile* profile = (dsd_scan_row_profile*)calloc(1, sizeof(*profile));
    assert(profile);
    profile->values.present = DSD_SCAN_OPT_SQUELCH;
    profile->values.squelch_db = -40;
    assert(dsd_channel_profile_set(state, 0, profile) == 0);
    const dsd_rtl_stream_metrics_hooks hooks = rx_gate_hooks(output_rate);
    dsd_rtl_stream_metrics_hooks_set(&hooks);
    gate_install_resume_settle();
    gate_open(opts, state);
    assert(dsd_squelch_setting_is_off(&g_rx_squelch) && !channel_gate_fake_closed());
    expected_nxdn = 0;
    const dsd_squelch_setting row_own = dsd_squelch_setting_of_level(dsd_squelch_level_from_sql(-40.0));
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    assert(dsd_engine_channel_scan_step(opts, state) == 1);
    assert(!channel_gate_fake_closed() && dsd_squelch_setting_equal(&g_rx_squelch, &row_own));
    tune_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    assert(dsd_engine_channel_scan_step(opts, state) == 0);
    land_pending_tune(request);
    if (tune_landed_closed != 0 || !dsd_squelch_setting_is_off(&g_rx_squelch)) {
        DSD_FPRINTF(stderr,
                    "dmr landing after the dmr row's own -40 dB: closed %d, runs mode %d level %g; want Off before the "
                    "commit\n",
                    tune_landed_closed, g_rx_squelch.mode, g_rx_squelch.level);
        assert(0);
    }
    assert(!dsd_engine_channel_scan_pending(opts, state));
    assert(dsd_squelch_setting_is_off(&g_rx_squelch) && !channel_gate_fake_closed());
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    dsd_engine_channel_scan_leave(opts, state);

    gate_clear_hooks();
    dsd_rtl_stream_metrics_hooks_set(NULL);
    dsd_state_trunk_lcn_free(state);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    tunes = reset_count = 0;
}

/* The same through a stream restart while the second row's tune is pending (targeted review of round 9): the reopen
   cannot resolve the gate (the tune is outstanding), and the options it opens from hold the first row's -40 dB. The
   receiver's session fallback is the session's own squelch the decoder resolves for the start (the scan scope's
   configured Off), so the second row, restaged on the new stream, lands on Off before its commit. Before, the open
   seeded the fallback from the options, and the landing ran -40 dB until the commit. */
static void
test_digital_landing_after_digital_row_reopen_runs_the_session_gate(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    opts->scanner_mode = 1;
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->wav_sample_rate = 48000;
    state->samplesPerSymbol = 10;
    state->lcn_freq_count = 2;
    for (int row = 0; row < 2; row++) {
        *dsd_state_trunk_lcn_slot(state, row) = 150000000;
        assert(dsd_channel_mode_set(state, (size_t)row, DSD_SCAN_MODE_DMR) == 0);
    }
    dsd_scan_row_profile* profile = (dsd_scan_row_profile*)calloc(1, sizeof(*profile));
    assert(profile);
    profile->values.present = DSD_SCAN_OPT_SQUELCH;
    profile->values.squelch_db = -40;
    assert(dsd_channel_profile_set(state, 0, profile) == 0);
    const dsd_rtl_stream_metrics_hooks hooks = rx_gate_hooks(output_rate);
    dsd_rtl_stream_metrics_hooks_set(&hooks);
    gate_install_resume_settle();
    gate_open(opts, state);
    expected_nxdn = 0;
    const dsd_squelch_setting row_own = dsd_squelch_setting_of_level(dsd_squelch_level_from_sql(-40.0));
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    assert(dsd_engine_channel_scan_step(opts, state) == 1);
    assert(!channel_gate_fake_closed() && dsd_squelch_setting_equal(&g_rx_squelch, &row_own));
    tune_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    assert(dsd_engine_channel_scan_step(opts, state) == 0);

    static int fake_rtl_context;
    state->rtl_ctx = (struct RtlSdrContext*)&fake_rtl_context;
    state->carrier_source_key = 0x899U;
    opts->rtlsdr_center_freq = 150000000U;
    dsd_engine_channel_scan_stream_stopping(opts, state);
    gate_open(opts, state);
    const dsd_squelch_setting opened = channel_gate_fake_gate();
    tune_carried = 0;
    dsd_engine_channel_scan_stream_reopened(opts, state, 1);
    for (int i = 0; i < 4 && !tune_carried; i++) {
        (void)dsd_engine_channel_scan_pending(opts, state);
    }
    assert(tune_carried);
    land_pending_tune(request);
    /* What the receiver runs, the open's own setting included (the apply callback hears only changes after it). */
    const dsd_squelch_setting landed = channel_gate_fake_gate();
    if (!dsd_squelch_setting_is_off(&opened) || tune_landed_closed != 0 || !dsd_squelch_setting_is_off(&landed)) {
        DSD_FPRINTF(stderr,
                    "dmr row restaged after a restart: opened mode %d level %g, landed closed %d, runs mode %d level "
                    "%g; want Off before the commit\n",
                    opened.mode, opened.level, tune_landed_closed, landed.mode, landed.level);
        assert(0);
    }
    assert(!dsd_engine_channel_scan_pending(opts, state));
    const dsd_squelch_setting committed = channel_gate_fake_gate();
    assert(dsd_squelch_setting_is_off(&committed) && !channel_gate_fake_closed());
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    state->rtl_ctx = NULL;
    dsd_engine_channel_scan_leave(opts, state);

    gate_clear_hooks();
    dsd_rtl_stream_metrics_hooks_set(NULL);
    dsd_state_trunk_lcn_free(state);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    tunes = reset_count = 0;
}

static void
test_row_squelch_analog_default_rides_the_retune(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    opts->scanner_mode = 1;
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->wav_sample_rate = 48000;
    opts->analog_only = 1;
    opts->analog_demod = DSD_ANALOG_DEMOD_FM;
    assert(dsd_squelch_analog_default_parse(opts, "noise+10", NULL, 0U) == 0);
    state->samplesPerSymbol = 10;
    state->lcn_freq_count = 6;
    const dsd_scan_mode modes[] = {DSD_SCAN_MODE_NFM, DSD_SCAN_MODE_AM,  DSD_SCAN_MODE_DMR,
                                   DSD_SCAN_MODE_NFM, DSD_SCAN_MODE_DMR, DSD_SCAN_MODE_NFM};
    for (int row = 0; row < 6; row++) {
        *dsd_state_trunk_lcn_slot(state, row) = 150000000;
        assert(dsd_channel_mode_set(state, (size_t)row, modes[row]) == 0);
    }
    dsd_scan_row_profile* profile = (dsd_scan_row_profile*)calloc(1, sizeof(*profile));
    assert(profile);
    profile->values.present = DSD_SCAN_OPT_SQUELCH;
    profile->values.squelch_db = 0;
    assert(dsd_channel_profile_set(state, 1, profile) == 0);
    const dsd_rtl_stream_metrics_hooks hooks = rx_gate_hooks(output_rate);
    dsd_rtl_stream_metrics_hooks_set(&hooks);
    gate_install_resume_settle();
    /* The session as the engine's setup leaves it: the default in force on the monitor, the stream opened closed and
       opened by the decoder on it. */
    assert(dsd_squelch_analog_default_sync(opts, state) == 1);
    gate_open(opts, state);
    assert(squelch_is(&g_rx_squelch, DSD_SQUELCH_MODE_NOISE, 10) && !channel_gate_fake_closed());
    expected_nxdn = 0;
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;

    static const struct {
        int mode;
        int margin;
        int held_mode; /* what the receiver held as the tune was issued: the row before's gate */
        int held_margin;
        int landed_closed; /* the landing started the channel closed: an analog row's */
    } want[] = {
        {DSD_SQUELCH_MODE_NOISE, 10, DSD_SQUELCH_MODE_NOISE, 10, 1}, /* the nfm row runs what the session ran */
        {DSD_SQUELCH_MODE_LEVEL, 0, DSD_SQUELCH_MODE_NOISE, 10, 1},  /* the am row's own off */
        {DSD_SQUELCH_MODE_LEVEL, 0, DSD_SQUELCH_MODE_LEVEL, 0, 0},   /* the dmr row: off again */
        {DSD_SQUELCH_MODE_NOISE, 10, DSD_SQUELCH_MODE_LEVEL, 0, 1},  /* the default, at the commit */
    };

    for (int row = 0; row < 4; row++) {
        assert(dsd_engine_channel_scan_step(opts, state) == 1);
        const dsd_squelch_setting on_air = dsd_squelch_setting_of_opts(opts);
        if (!tune_carried || !squelch_is(&tune_saw_rx_squelch, want[row].held_mode, want[row].held_margin)
            || tune_landed_closed != want[row].landed_closed || channel_gate_fake_closed()
            || !squelch_is(&on_air, want[row].mode, want[row].margin)
            || !squelch_is(&g_rx_squelch, want[row].mode, want[row].margin)) {
            DSD_FPRINTF(stderr,
                        "row %d: the retune (new channel %d) over a receiver holding mode %d margin %d landed closed "
                        "%d; it runs closed %d, holding mode %d margin %d; the row runs mode %d margin %d; want "
                        "mode %d margin %d from mode %d margin %d, landed closed %d\n",
                        row, tune_carried, tune_saw_rx_squelch.mode, tune_saw_rx_squelch.margin_db, tune_landed_closed,
                        channel_gate_fake_closed(), g_rx_squelch.mode, g_rx_squelch.margin_db, on_air.mode,
                        on_air.margin_db, want[row].mode, want[row].margin, want[row].held_mode, want[row].held_margin,
                        want[row].landed_closed);
            assert(0);
        }
    }
    /* Pending tunes: the receiver keeps the row on air's gate until the retune lands; a dmr row's landing runs the
       digital gate (the session's off, not the nfm row's noise default: round 7) until its commit writes its own, an
       nfm row's runs closed until then. */
    tune_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    assert(dsd_engine_channel_scan_step(opts, state) == 0);
    assert(tune_carried && squelch_is(&g_rx_squelch, DSD_SQUELCH_MODE_NOISE, 10));
    /* The row on air until the commit is still the nfm one; a settle meanwhile writes nothing. */
    const dsd_squelch_setting before_commit = dsd_squelch_setting_of_opts(opts);
    assert(squelch_is(&before_commit, DSD_SQUELCH_MODE_NOISE, 10));
    const int writes_pending = channel_gate_fake_writes();
    dsd_engine_receiver_gate_settle(opts, state, 1);
    assert(channel_gate_fake_writes() == writes_pending);
    land_pending_tune(request);
    assert(tune_landed_closed == 0 && dsd_squelch_setting_is_off(&g_rx_squelch));
    assert(!dsd_engine_channel_scan_pending(opts, state));
    assert(state->lcn_freq_roll == 5 && dsd_squelch_setting_is_off(&g_rx_squelch));
    assert(dsd_engine_channel_scan_step(opts, state) == 0);
    assert(dsd_squelch_setting_is_off(&g_rx_squelch) && !channel_gate_fake_closed());
    land_pending_tune(request);
    assert(tune_landed_closed == 1 && channel_gate_fake_closed());
    assert(!dsd_engine_channel_scan_pending(opts, state));
    assert(state->lcn_freq_roll == 6 && !channel_gate_fake_closed());
    assert(squelch_is(&g_rx_squelch, DSD_SQUELCH_MODE_NOISE, 10));
    /* A tune that fails moves nothing: the am row's retune never landed, and the receiver stays on the nfm row under its
       noise. */
    tune_result = DSD_TRUNK_TUNE_RESULT_FAILED;
    state->lcn_freq_roll = 1;
    (void)dsd_engine_channel_scan_step(opts, state);
    assert(tune_carried && !channel_gate_fake_closed() && squelch_is(&g_rx_squelch, DSD_SQUELCH_MODE_NOISE, 10));
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    dsd_engine_channel_scan_leave(opts, state);
    dsd_engine_receiver_gate_settle(opts, state, 0);
    assert(squelch_is(&g_rx_squelch, DSD_SQUELCH_MODE_NOISE, 10) && !channel_gate_fake_closed());

    gate_clear_hooks();
    dsd_rtl_stream_metrics_hooks_set(NULL);
    dsd_state_trunk_lcn_free(state);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    tunes = reset_count = 0;
}

/* Issue #899 (review rounds 3 to 7): each -Y retune is a new channel, so the receiver runs the row on air's gate until
 * it lands; an analog row then runs closed until the decoder commits the row and writes its gate, resolved at that
 * moment. The decoder writes nothing while the row's tune is outstanding. When that tune fails, the decoder writes the
 * row on air's gate again. For a deferral and a pending go-to that fails late, the receiver stays on the nfm row's
 * noise; a retry dropped because its row changed under it leaves the scan with nothing outstanding, and the decoder
 * writes the gate of the row on air over the landing's closed start (never muted for good). With a dmr row on air and a
 * go-to of an nfm row pending, a second go-to refused before either backend moved reinstates the pending one, whose
 * landing runs closed until the row commits on noise. A stream that opens while a tune is pending starts closed (on the
 * analog family) and stays closed until the row restaged on it commits (review round 7: whatever frequency it opened
 * on), then runs the row's gate. */
static const long k_gate_hz[] = {151000000, 152000000, 153000000, 154000000};

static dsd_scan_goto_result
gate_goto(dsd_opts* opts, dsd_state* state, int row) {
    expected_tune_hz = k_gate_hz[row];
    return dsd_engine_channel_scan_goto_row(opts, state, row);
}

static void
gate_is(const char* what, const char* which, const dsd_squelch_setting* got, int mode, int margin) {
    const int ok = mode == DSD_SQUELCH_MODE_LEVEL ? dsd_squelch_setting_is_off(got)
                                                  : got->mode == mode && got->margin_db == margin;
    if (!ok) {
        DSD_FPRINTF(stderr, "%s: %s mode %d margin %d level %g, want mode %d margin %d\n", what, which, got->mode,
                    got->margin_db, got->level, mode, margin);
        assert(0);
    }
}

/* The receiver runs @p mode / @p margin, opened: not closed. */
static void
gate_expect(const char* what, int mode, int margin) {
    if (channel_gate_fake_closed()) {
        DSD_FPRINTF(stderr, "%s: the receiver runs closed\n", what);
        assert(0);
    }
    gate_is(what, "the receiver holds", &g_rx_squelch, mode, margin);
}

/* The receiver runs a closed start: landed or opened, not written yet. */
static void
gate_expect_closed(const char* what) {
    if (!channel_gate_fake_closed()) {
        DSD_FPRINTF(stderr, "%s: the receiver runs mode %d margin %d level %g, want a closed start\n", what,
                    g_rx_squelch.mode, g_rx_squelch.margin_db, g_rx_squelch.level);
        assert(0);
    }
}

/* A typed list on a session of a radio input with --squelch-analog-default noise+10 (nfm rows 0 and 2, dmr rows 1 and
   3), NFM or, with @p digital_session, DMR, the receiver's side of the squelch wired to the stand-in, the scope's entry
   points settling through the engine, and the nfm row 0 on air. */
static void
gate_list_start_on(dsd_opts* opts, dsd_state* state, int digital_session) {
    opts->scanner_mode = 1;
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->wav_sample_rate = 48000;
    opts->analog_only = digital_session ? 0 : 1;
    opts->frame_dmr = digital_session ? 1 : 0;
    opts->analog_demod = DSD_ANALOG_DEMOD_FM;
    DSD_SNPRINTF(opts->chan_in_file, sizeof opts->chan_in_file, "%s", "channels.csv");
    assert(dsd_squelch_analog_default_parse(opts, "noise+10", NULL, 0U) == 0);
    state->samplesPerSymbol = 10;
    state->lcn_freq_count = 4;
    for (int row = 0; row < 4; row++) {
        *dsd_state_trunk_lcn_slot(state, row) = k_gate_hz[row];
        assert(dsd_channel_mode_set(state, (size_t)row, (row % 2) ? DSD_SCAN_MODE_DMR : DSD_SCAN_MODE_NFM) == 0);
    }
    dsd_state_lcn_nav_reset(state);
    static dsd_rtl_stream_metrics_hooks hooks;
    hooks = rx_gate_hooks(output_rate);
    dsd_rtl_stream_metrics_hooks_set(&hooks);
    gate_install_resume_settle();
    (void)dsd_squelch_analog_default_sync(opts, state);
    gate_open(opts, state);
    expected_nxdn = 0;
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    expected_tune_hz = k_gate_hz[0];
    assert(dsd_engine_channel_scan_step(opts, state) == 1);
    gate_expect("the nfm row on air", DSD_SQUELCH_MODE_NOISE, 10);
}

static void
gate_list_start(dsd_opts* opts, dsd_state* state) {
    gate_list_start_on(opts, state, 0);
}

static void
gate_list_free(dsd_opts* opts, dsd_state* state) {
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    gate_clear_hooks();
    dsd_rtl_stream_metrics_hooks_set(NULL);
    dsd_engine_channel_scan_leave(opts, state);
    dsd_scan_keys_leave(state);
    dsd_state_trunk_lcn_free(state);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    tunes = reset_count = 0;
    expected_tune_hz = 150000000;
}

/* Review round 7 (P1): a stream reopened while a -Y tune to another row is pending. The receiver opens closed on the
   analog family; the decoder writes nothing while the row's tune is outstanding, so the outgoing nfm row's gate (its
   own -40 dB) never runs on the frequency the stream reopened on; the reopen restages the incoming nfm row (noise +10,
   the default), whose landing runs closed too, and the row's commit opens it on noise +10. */
static void
gate_reopen_over_a_pending_row(dsd_opts* opts, dsd_state* state) {
    dsd_scan_row_edit_value value;
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    DSD_MEMSET(&value, 0, sizeof value);
    value.squelch_db = -40;
    assert(dsd_engine_channel_scan_edit_row(opts, state, state->scan_row_session, 0, DSD_SCAN_ROW_FIELD_SQUELCH,
                                            DSD_SCAN_ROW_EDIT_SET, &value, NULL)
           != DSD_SCAN_ROW_EDIT_REFUSED);
    assert(gate_goto(opts, state, 0) == DSD_SCAN_GOTO_HOLDING);
    const dsd_squelch_setting minus40 = dsd_squelch_setting_of_level(dsd_squelch_level_from_sql(-40.0));
    assert(!channel_gate_fake_closed() && dsd_squelch_setting_equal(&g_rx_squelch, &minus40));
    tune_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    assert(gate_goto(opts, state, 2) == DSD_SCAN_GOTO_PENDING);
    /* The pending tune cached the row's frequency as the centre: the stream reopens there. */
    opts->rtlsdr_center_freq = (uint32_t)k_gate_hz[2];
    dsd_engine_channel_scan_stream_stopping(opts, state);
    g_rx_watch = minus40;
    g_rx_watch_hits = 0;
    gate_open(opts, state);
    dsd_engine_receiver_gate_settle(opts, state, 1);
    gate_expect_closed("the stream reopened over a pending row");
    tune_carried = 0;
    dsd_engine_channel_scan_stream_reopened(opts, state, 1);
    for (int i = 0; i < 4 && !tune_carried; i++) {
        (void)dsd_engine_channel_scan_pending(opts, state);
    }
    assert(tune_carried);
    gate_expect_closed("the incoming row restaged on the new stream");
    land_pending_tune(request);
    gate_expect_closed("the incoming row restaged and landed");
    assert(dsd_engine_channel_scan_pending(opts, state) == 0);
    assert(dsd_engine_channel_scan_row_confirmed(state, 2));
    gate_expect("the incoming row committed after the reopen", DSD_SQUELCH_MODE_NOISE, 10);
    assert(g_rx_watch_hits == 0);
    DSD_MEMSET(&g_rx_watch, 0, sizeof g_rx_watch);
    g_rx_watch.level = -1.0;
    DSD_MEMSET(&value, 0, sizeof value);
    assert(dsd_engine_channel_scan_edit_row(opts, state, state->scan_row_session, 0, DSD_SCAN_ROW_FIELD_SQUELCH,
                                            DSD_SCAN_ROW_EDIT_RESET, &value, NULL)
           != DSD_SCAN_ROW_EDIT_REFUSED);
}

static void
test_row_gate_follows_the_tune_that_can_land(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    gate_list_start(opts, state);

    /* A pending step to the dmr row, failing late. */
    tune_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    expected_tune_hz = k_gate_hz[1];
    assert(dsd_engine_channel_scan_step(opts, state) == 0);
    gate_expect("the dmr row's pending tune", DSD_SQUELCH_MODE_NOISE, 10);
    dsd_trunk_tuning_request_publish(request, DSD_TRUNK_TUNE_RESULT_FAILED);
    assert(dsd_engine_channel_scan_pending(opts, state) == 0);
    dsd_engine_receiver_gate_settle(opts, state, 0);
    gate_expect("the dmr row's tune failed late", DSD_SQUELCH_MODE_NOISE, 10);

    /* Deferred at once. */
    tune_result = DSD_TRUNK_TUNE_RESULT_DEFERRED;
    state->lcn_freq_roll = 1;
    assert(dsd_engine_channel_scan_step(opts, state) == -1);
    gate_expect("the dmr row's tune deferred", DSD_SQUELCH_MODE_NOISE, 10);

    /* A pending go-to of the dmr row, failing late. */
    tune_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    assert(gate_goto(opts, state, 1) == DSD_SCAN_GOTO_PENDING);
    gate_expect("the go-to's pending tune", DSD_SQUELCH_MODE_NOISE, 10);
    dsd_trunk_tuning_request_publish(request, DSD_TRUNK_TUNE_RESULT_FAILED);
    assert(dsd_engine_channel_scan_pending(opts, state) == 0);
    dsd_engine_receiver_gate_settle(opts, state, 0);
    gate_expect("the go-to's tune failed late", DSD_SQUELCH_MODE_NOISE, 10);
    (void)dsd_engine_scan_entry_take_failure(state, NULL);

    /* A step to the nfm row 2 that lands but restages (an edit of the row while its tune was pending), whose row is
       written over in place before the retry: the retry is dropped. The receiver ran the landing closed while the row
       was outstanding, and it has moved with no row owning it yet (a commit is still owed, round 9): it stays closed,
       never running the nfm row 0's gate on the frequency the tune put it on, until the next row commits (the go-to of
       the dmr row 3 below). */
    tune_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    state->lcn_freq_roll = 2;
    expected_tune_hz = k_gate_hz[2];
    assert(dsd_engine_channel_scan_step(opts, state) == 0);
    dsd_scan_row_edit_value value;
    DSD_MEMSET(&value, 0, sizeof value);
    value.squelch_db = -45;
    assert(dsd_engine_channel_scan_edit_row(opts, state, state->scan_row_session, 2, DSD_SCAN_ROW_FIELD_SQUELCH,
                                            DSD_SCAN_ROW_EDIT_SET, &value, NULL)
           == DSD_SCAN_ROW_EDIT_STORED);
    land_pending_tune(request);
    gate_expect_closed("the nfm row landed, a restage owed");
    assert(dsd_engine_channel_scan_pending(opts, state) == 1); /* landed, owed a restage */
    dsd_engine_receiver_gate_settle(opts, state, 1);
    gate_expect_closed("the nfm row landed, its restage outstanding");
    *dsd_state_trunk_lcn_slot(state, 2) = 153500000;
    assert(dsd_engine_channel_scan_pending(opts, state) == 0);
    dsd_engine_receiver_gate_settle(opts, state, 0);
    gate_expect_closed("the dropped retry, a commit still owed");
    dsd_engine_receiver_gate_settle(opts, state, 1);
    gate_expect_closed("the dropped retry, a commit still owed, after a change");
    *dsd_state_trunk_lcn_slot(state, 2) = k_gate_hz[2];
    DSD_MEMSET(&value, 0, sizeof value);
    assert(dsd_engine_channel_scan_edit_row(opts, state, state->scan_row_session, 2, DSD_SCAN_ROW_FIELD_SQUELCH,
                                            DSD_SCAN_ROW_EDIT_RESET, &value, NULL)
           != DSD_SCAN_ROW_EDIT_REFUSED);

    /* The dmr row 3 on air, a go-to of the nfm row 2 pending, then a go-to of the dmr row 1 refused before anything
       moved. */
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    assert(gate_goto(opts, state, 3) == DSD_SCAN_GOTO_HOLDING);
    gate_expect("the dmr row on air", DSD_SQUELCH_MODE_LEVEL, 0);
    tune_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    assert(gate_goto(opts, state, 2) == DSD_SCAN_GOTO_PENDING);
    const uint64_t nfm_request = request;
    gate_expect("the nfm go-to's pending tune", DSD_SQUELCH_MODE_LEVEL, 0);
    tune_result = DSD_TRUNK_TUNE_RESULT_FAILED;
    assert(gate_goto(opts, state, 1) == DSD_SCAN_GOTO_REFUSED);
    gate_expect("the nfm go-to reinstated", DSD_SQUELCH_MODE_LEVEL, 0);
    tune_result = DSD_TRUNK_TUNE_RESULT_DEFERRED;
    assert(gate_goto(opts, state, 1) == DSD_SCAN_GOTO_DEFERRED);
    gate_expect("the nfm go-to reinstated after a deferral", DSD_SQUELCH_MODE_LEVEL, 0);
    tune_carried = 1;
    tuned_analog_only = 1;
    land_pending_tune(nfm_request);
    gate_expect_closed("the nfm row's retune landed");
    dsd_engine_receiver_gate_settle(opts, state, 1);
    gate_expect_closed("the nfm row's retune landed, a settle before its commit");
    assert(dsd_engine_channel_scan_pending(opts, state) == 0);
    assert(dsd_engine_channel_scan_row_confirmed(state, 2));
    gate_expect("the nfm row committed", DSD_SQUELCH_MODE_NOISE, 10);
    const dsd_squelch_setting on_air = dsd_squelch_setting_of_opts(opts);
    assert(squelch_is(&on_air, DSD_SQUELCH_MODE_NOISE, 10));

    /* The go-to's refusal with nothing else staged: the nfm row on air keeps its noise. */
    tune_result = DSD_TRUNK_TUNE_RESULT_FAILED;
    assert(gate_goto(opts, state, 1) == DSD_SCAN_GOTO_REFUSED);
    gate_expect("a go-to refused over the nfm row", DSD_SQUELCH_MODE_NOISE, 10);

    /* A stream restart while a go-to of the dmr row 3 is pending: the new stream opens closed on the NFM session's
       family and stays closed while the go-to is outstanding; the reopen restages the row there, whose landing runs
       the digital gate (the session's off) until its commit writes the dmr row's off. */
    tune_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    assert(gate_goto(opts, state, 3) == DSD_SCAN_GOTO_PENDING);
    /* The same source reopens on the row's frequency, which the pending tune cached as the centre. */
    static int fake_rtl_context;
    state->rtl_ctx = (struct RtlSdrContext*)&fake_rtl_context;
    state->carrier_source_key = 0x899U;
    opts->rtlsdr_center_freq = (uint32_t)k_gate_hz[3];
    dsd_engine_channel_scan_stream_stopping(opts, state);
    gate_open(opts, state);
    gate_expect_closed("the stream reopened over a pending dmr go-to");
    tune_carried = 0;
    dsd_engine_channel_scan_stream_reopened(opts, state, 1);
    for (int i = 0; i < 4 && !tune_carried; i++) {
        (void)dsd_engine_channel_scan_pending(opts, state);
    }
    assert(tune_carried);
    gate_expect_closed("the dmr row restaged on the new stream");
    land_pending_tune(request);
    assert(tune_landed_closed == 0);
    assert(dsd_engine_channel_scan_pending(opts, state) == 0);
    assert(dsd_engine_channel_scan_row_confirmed(state, 3));
    gate_expect("the dmr row landed after a restart", DSD_SQUELCH_MODE_LEVEL, 0);

    /* The same with the incoming row an nfm row and the outgoing one an nfm row with its own -40 dB. */
    gate_reopen_over_a_pending_row(opts, state);
    state->rtl_ctx = NULL;

    gate_list_free(opts, state);
}

/*
 * Issue #899 (review round 9): a typed go-to that lands with a stale profile owes its row's commit, and its restaged row
 * removed (the list replaced without it) drops the retry but not that commit: the receiver has moved and no row owns it.
 * With the dmr row 1 on air (Off), a go-to of the nfm row 2 pending, an edit of that row before it lands, its landing
 * closed, and the list then replaced by rows 0 and 1 alone, no settle writes the outgoing dmr row's Off (which would
 * open the new frequency): the receiver stays closed until the next row commits, the step to the nfm row 0 (noise
 * +10). Before round 9 the first settle after the removal opened it on Off.
 */
static void
test_row_gate_closed_while_a_commit_is_owed(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    gate_list_start(opts, state);
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    assert(gate_goto(opts, state, 1) == DSD_SCAN_GOTO_HOLDING);
    gate_expect("the dmr row on air", DSD_SQUELCH_MODE_LEVEL, 0);

    tune_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    assert(gate_goto(opts, state, 2) == DSD_SCAN_GOTO_PENDING);
    dsd_scan_row_edit_value value;
    DSD_MEMSET(&value, 0, sizeof value);
    value.squelch_db = -45;
    assert(dsd_engine_channel_scan_edit_row(opts, state, state->scan_row_session, 2, DSD_SCAN_ROW_FIELD_SQUELCH,
                                            DSD_SCAN_ROW_EDIT_SET, &value, NULL)
           == DSD_SCAN_ROW_EDIT_STORED);
    tune_carried = 1;
    tuned_analog_only = 1;
    land_pending_tune(request);
    gate_expect_closed("the nfm go-to landed stale");
    assert(dsd_engine_channel_scan_pending(opts, state) == 1); /* landed, restaged */
    dsd_engine_receiver_gate_settle(opts, state, 1);
    gate_expect_closed("the nfm go-to's restage outstanding");

    dsd_state_trunk_lcn_replace_begin(state);
    state->lcn_freq_count = 2;
    assert(dsd_engine_channel_scan_pending(opts, state) == 0);
    assert(!dsd_engine_channel_scan_waiting(state));
    (void)dsd_engine_scan_entry_take_failure(state, NULL);
    dsd_engine_receiver_gate_settle(opts, state, 0);
    gate_expect_closed("the restaged row removed, its commit owed");
    dsd_engine_receiver_gate_settle(opts, state, 1);
    gate_expect_closed("the restaged row removed, a settle after a change");

    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    state->lcn_freq_roll = 0;
    expected_tune_hz = k_gate_hz[0];
    assert(dsd_engine_channel_scan_step(opts, state) == 1);
    gate_expect("the next row committed", DSD_SQUELCH_MODE_NOISE, 10);

    gate_list_free(opts, state);
}

/*
 * Issue #899 (targeted review of round 9): a stream reopen recognized as the pending row's landing owes that row's
 * commit. With the nfm row 0 on air under its own -40 dB and a go-to of the nfm row 2 pending, the stream restarts on
 * row 2's frequency and the row is restaged there; its restaged tune fails. The receiver has moved with no row
 * committed on it, so no settle writes the outgoing row's -40 dB on this frequency: it stays closed, frames held, until
 * the next row commits (the step to the dmr row 3, Off). Before, the first settle after the failure ran -40 dB there.
 */
static void
test_row_gate_reopen_restage_fails(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    gate_list_start(opts, state);
    dsd_scan_row_edit_value value;
    DSD_MEMSET(&value, 0, sizeof value);
    value.squelch_db = -40;
    assert(dsd_engine_channel_scan_edit_row(opts, state, state->scan_row_session, 0, DSD_SCAN_ROW_FIELD_SQUELCH,
                                            DSD_SCAN_ROW_EDIT_SET, &value, NULL)
           != DSD_SCAN_ROW_EDIT_REFUSED);
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    assert(gate_goto(opts, state, 0) == DSD_SCAN_GOTO_HOLDING);
    const dsd_squelch_setting minus40 = dsd_squelch_setting_of_level(dsd_squelch_level_from_sql(-40.0));
    assert(!channel_gate_fake_closed() && dsd_squelch_setting_equal(&g_rx_squelch, &minus40));
    tune_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    assert(gate_goto(opts, state, 2) == DSD_SCAN_GOTO_PENDING);

    static int fake_rtl_context;
    state->rtl_ctx = (struct RtlSdrContext*)&fake_rtl_context;
    state->carrier_source_key = 0x899U;
    opts->rtlsdr_center_freq = (uint32_t)k_gate_hz[2];
    dsd_engine_channel_scan_stream_stopping(opts, state);
    gate_open(opts, state);
    gate_expect_closed("the stream reopened over a pending go-to");
    g_rx_watch = minus40;
    g_rx_watch_hits = 0;
    tune_result = DSD_TRUNK_TUNE_RESULT_FAILED;
    tune_carried = 0;
    dsd_engine_channel_scan_stream_reopened(opts, state, 1);
    for (int i = 0; i < 4 && !tune_carried; i++) {
        (void)dsd_engine_channel_scan_pending(opts, state);
    }
    assert(tune_carried);
    assert(!dsd_engine_channel_scan_waiting(state));
    (void)dsd_engine_scan_entry_take_failure(state, NULL);
    dsd_engine_receiver_gate_settle(opts, state, 0);
    gate_expect_closed("the restaged tune failed, the reopen's commit owed");
    dsd_engine_receiver_gate_settle(opts, state, 1);
    gate_expect_closed("the restaged tune failed, a settle after a change");
    if (g_rx_watch_hits != 0) {
        DSD_FPRINTF(stderr, "the outgoing row's -40 dB ran on the reopened frequency %d time(s)\n", g_rx_watch_hits);
        assert(0);
    }
    assert(dsd_engine_channel_scan_service_sync(opts, state) == 0);

    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    state->lcn_freq_roll = 3;
    expected_tune_hz = k_gate_hz[3];
    assert(dsd_engine_channel_scan_step(opts, state) == 1);
    gate_expect("the next row committed", DSD_SQUELCH_MODE_LEVEL, 0);
    DSD_MEMSET(&g_rx_watch, 0, sizeof g_rx_watch);
    g_rx_watch.level = -1.0;
    DSD_MEMSET(&value, 0, sizeof value);
    assert(dsd_engine_channel_scan_edit_row(opts, state, state->scan_row_session, 0, DSD_SCAN_ROW_FIELD_SQUELCH,
                                            DSD_SCAN_ROW_EDIT_RESET, &value, NULL)
           != DSD_SCAN_ROW_EDIT_REFUSED);
    state->rtl_ctx = NULL;
    gate_list_free(opts, state);
}

/*
 * Issue #899 (targeted review of round 9): an ordinary scan Hold over a go-to that lands stale (its row edited while
 * its tune was pending) and whose restaged tune then fails. The receiver stays closed (fail-closed), but the hold keeps
 * no row: none is committed on air, so the scan recovers by its next timed step as an unheld one does, and that row's
 * commit opens the gate; the hold then keeps that row. Before, the hold kept the scan where it stood, with nothing
 * outstanding and no commit to come: muted for good.
 */
static void
test_row_gate_held_scan_restage_fails(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    gate_list_start(opts, state);
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    assert(gate_goto(opts, state, 1) == DSD_SCAN_GOTO_HOLDING);
    gate_expect("the dmr row on air", DSD_SQUELCH_MODE_LEVEL, 0);
    /* An ordinary hold, the operator's, which a go-to carries over. */
    state->lcn_scan_entry_hold = 0U;
    assert(state->lcn_scan_hold && dsd_engine_channel_scan_hold_keeps_row(state));

    tune_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    assert(gate_goto(opts, state, 2) == DSD_SCAN_GOTO_PENDING);
    assert(state->lcn_scan_hold);
    dsd_scan_row_edit_value value;
    DSD_MEMSET(&value, 0, sizeof value);
    value.squelch_db = -45;
    assert(dsd_engine_channel_scan_edit_row(opts, state, state->scan_row_session, 2, DSD_SCAN_ROW_FIELD_SQUELCH,
                                            DSD_SCAN_ROW_EDIT_SET, &value, NULL)
           == DSD_SCAN_ROW_EDIT_STORED);
    tune_carried = 1;
    tuned_analog_only = 1;
    land_pending_tune(request);
    gate_expect_closed("the nfm go-to landed stale");
    tune_result = DSD_TRUNK_TUNE_RESULT_FAILED;
    int passes = 0;
    while (passes < 4 && dsd_engine_channel_scan_pending(opts, state)) {
        passes++;
    }
    assert(!dsd_engine_channel_scan_waiting(state));
    (void)dsd_engine_scan_entry_take_failure(state, NULL);
    dsd_engine_receiver_gate_settle(opts, state, 1);
    gate_expect_closed("the held go-to's restaged tune failed");
    if (dsd_engine_channel_scan_hold_keeps_row(state)) {
        DSD_FPRINTF(stderr, "the hold keeps a scan with no row committed and nothing in flight: muted for good\n");
        assert(0);
    }

    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    state->lcn_freq_roll = 3;
    expected_tune_hz = k_gate_hz[3];
    assert(dsd_engine_channel_scan_step(opts, state) == 1);
    gate_expect("the timed step's row committed", DSD_SQUELCH_MODE_LEVEL, 0);
    assert(state->lcn_scan_hold && dsd_engine_channel_scan_hold_keeps_row(state));
    DSD_MEMSET(&value, 0, sizeof value);
    assert(dsd_engine_channel_scan_edit_row(opts, state, state->scan_row_session, 2, DSD_SCAN_ROW_FIELD_SQUELCH,
                                            DSD_SCAN_ROW_EDIT_RESET, &value, NULL)
           != DSD_SCAN_ROW_EDIT_REFUSED);
    state->lcn_scan_hold = 0U;
    gate_list_free(opts, state);
}

/*
 * Issue #899 (review rounds 4 to 7): a command that neither changes the squelch nor ends the analog default (a
 * talkgroup-list export) suspends and resumes the scan scope while a -Y retune is outstanding. With the dmr row 1 on
 * air (off) and a go-to of the nfm row 0 pending, the resume leaves the dmr row's off until the retune lands; the
 * landing starts the nfm row closed, and a resume before the row's commit leaves it closed (the row's tune is still
 * outstanding). The commit opens it on noise +10.
 *
 * Then a live Off edit with a go-to of the nfm row 2 pending ends the default, and a second go-to refused before
 * anything moved reinstates the first, whose landing runs closed until the row's commit opens it on the gate resolved
 * then: Off. Before round 4 the reinstated row got back the noise +10 cached when its tune was issued.
 */
static void
test_row_gate_pending_across_commands(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    gate_list_start(opts, state);
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    assert(gate_goto(opts, state, 1) == DSD_SCAN_GOTO_HOLDING);
    gate_expect("the dmr row on air", DSD_SQUELCH_MODE_LEVEL, 0);

    /* An unrelated command over a pending go-to of the nfm row. */
    tune_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    assert(gate_goto(opts, state, 0) == DSD_SCAN_GOTO_PENDING);
    assert(dsd_scan_mode_suspend(opts, state) == 1);
    (void)dsd_scan_mode_resume(opts, state);
    gate_expect("an unrelated command over the nfm go-to", DSD_SQUELCH_MODE_LEVEL, 0);
    land_pending_tune(request);
    gate_expect_closed("the nfm go-to landed");
    /* Landed, not polled yet: another command's resume leaves it closed. */
    assert(dsd_scan_mode_suspend(opts, state) == 1);
    (void)dsd_scan_mode_resume(opts, state);
    gate_expect_closed("an unrelated command over the nfm landing");
    assert(dsd_engine_channel_scan_pending(opts, state) == 0);
    assert(dsd_engine_channel_scan_row_confirmed(state, 0));
    gate_expect("the nfm row committed", DSD_SQUELCH_MODE_NOISE, 10);

    /* A live Off edit over a pending go-to of the nfm row 2 from the dmr row 1, then a second go-to refused. */
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    assert(gate_goto(opts, state, 1) == DSD_SCAN_GOTO_HOLDING);
    tune_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    assert(gate_goto(opts, state, 2) == DSD_SCAN_GOTO_PENDING);
    const uint64_t nfm_request = request;
    const dsd_squelch_setting off = dsd_squelch_setting_of_level(0.0);
    assert(dsd_scan_mode_set_configured_squelch_setting(opts, state, &off) == 1);
    assert(opts->squelch_default_state == DSD_SQUELCH_DEFAULT_ENDED);
    /* The command's settle at the drain (ui_settle_squelch()). */
    dsd_engine_receiver_gate_settle(opts, state, 1);
    gate_expect("the dmr row on air after the edit", DSD_SQUELCH_MODE_LEVEL, 0);
    tune_result = DSD_TRUNK_TUNE_RESULT_FAILED;
    assert(gate_goto(opts, state, 3) == DSD_SCAN_GOTO_REFUSED);
    tune_carried = 1;
    tuned_analog_only = 1;
    land_pending_tune(nfm_request);
    gate_expect_closed("the nfm go-to landed after the edit");
    assert(dsd_engine_channel_scan_pending(opts, state) == 0);
    assert(dsd_engine_channel_scan_row_confirmed(state, 2));
    gate_expect("the nfm row committed after the edit", DSD_SQUELCH_MODE_LEVEL, 0);

    gate_list_free(opts, state);
}

/*
 * Issue #899 (review rounds 5 to 7): the decoder writes nothing while a row's tune is outstanding, so no write made for
 * the row on air can land on the row a retune puts the receiver on, and an analog row's landing runs closed until the
 * row commits on the gate resolved then.
 *
 * With the dmr row 1 on air and a go-to of the nfm row 0 (its own -40 dB) pending, a configured -20 dB edit writes
 * nothing (the dmr row keeps its off); the nfm landing runs closed (never -20 dB) until the row commits on its own
 * -40 dB.
 *
 * With the nfm row 0's retune landed and its commit not yet made, an edit of the outgoing dmr row 1's squelch (-45 dB)
 * never reaches the receiver, which stays closed until the row commits on the configured -20 dB it inherits.
 *
 * Edits between a landing and its commit, as svc_rtl_set_sql_setting() makes them, leave the landed row closed, and the
 * commit opens it on the gate resolved then: the nfm row 2 with its own -40 dB keeps it over a configured -25 dB edit,
 * and the nfm row 0 (which inherits), landed from the dmr row 3 given its own off, takes a configured -30 dB.
 */
static void
test_row_gate_writes_wait_for_the_tune(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    gate_list_start(opts, state);
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    assert(gate_goto(opts, state, 1) == DSD_SCAN_GOTO_HOLDING);
    gate_expect("the dmr row on air", DSD_SQUELCH_MODE_LEVEL, 0);

    /* An edit while the nfm go-to is outstanding. */
    dsd_scan_row_edit_value value;
    DSD_MEMSET(&value, 0, sizeof value);
    value.squelch_db = -40;
    assert(dsd_engine_channel_scan_edit_row(opts, state, state->scan_row_session, 0, DSD_SCAN_ROW_FIELD_SQUELCH,
                                            DSD_SCAN_ROW_EDIT_SET, &value, NULL)
           == DSD_SCAN_ROW_EDIT_STORED);
    const dsd_squelch_setting minus40 = dsd_squelch_setting_of_level(dsd_squelch_level_from_sql(-40.0));
    const dsd_squelch_setting minus20 = dsd_squelch_setting_of_level(dsd_squelch_level_from_sql(-20.0));
    tune_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    assert(gate_goto(opts, state, 0) == DSD_SCAN_GOTO_PENDING);
    const int writes_before_edit = channel_gate_fake_writes();
    (void)dsd_scan_mode_set_configured_squelch_setting(opts, state, &minus20);
    (void)dsd_squelch_analog_default_sync(opts, state);
    dsd_engine_receiver_gate_settle(opts, state, 1);
    assert(channel_gate_fake_writes() == writes_before_edit);
    gate_expect("an edit over the outstanding nfm go-to", DSD_SQUELCH_MODE_LEVEL, 0);
    land_pending_tune(request);
    gate_expect_closed("the nfm landing");
    dsd_engine_receiver_gate_settle(opts, state, 0);
    gate_expect_closed("the next drain over the nfm landing");
    assert(dsd_engine_channel_scan_pending(opts, state) == 0);
    assert(dsd_engine_channel_scan_row_confirmed(state, 0));
    assert(!channel_gate_fake_closed() && dsd_squelch_setting_equal(&g_rx_squelch, &minus40));
    DSD_MEMSET(&value, 0, sizeof value);
    assert(dsd_engine_channel_scan_edit_row(opts, state, state->scan_row_session, 0, DSD_SCAN_ROW_FIELD_SQUELCH,
                                            DSD_SCAN_ROW_EDIT_RESET, &value, NULL)
           != DSD_SCAN_ROW_EDIT_REFUSED);

    /* The outgoing dmr row edited between the nfm landing and its commit. */
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    assert(gate_goto(opts, state, 1) == DSD_SCAN_GOTO_HOLDING);
    tune_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    assert(gate_goto(opts, state, 0) == DSD_SCAN_GOTO_PENDING);
    land_pending_tune(request);
    gate_expect_closed("the nfm row 0 landed");
    DSD_MEMSET(&value, 0, sizeof value);
    value.squelch_db = -45;
    g_rx_watch = dsd_squelch_setting_of_level(dsd_squelch_level_from_sql(-45.0));
    g_rx_watch_hits = 0;
    const int edited = dsd_engine_channel_scan_edit_row(
        opts, state, state->scan_row_session, 1, DSD_SCAN_ROW_FIELD_SQUELCH, DSD_SCAN_ROW_EDIT_SET, &value, NULL);
    assert(edited == DSD_SCAN_ROW_EDIT_APPLIED || edited == DSD_SCAN_ROW_EDIT_STORED);
    if (g_rx_watch_hits != 0 || !channel_gate_fake_closed()) {
        DSD_FPRINTF(stderr,
                    "the outgoing dmr row edited over the nfm landing: the receiver ran -45 dB %d times and runs "
                    "closed %d, want closed throughout\n",
                    g_rx_watch_hits, channel_gate_fake_closed());
        assert(0);
    }
    /* The edit restages the staged row (its tune was prepared before it); the restage lands and the row commits. */
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    for (int i = 0; i < 4 && dsd_engine_channel_scan_pending(opts, state) != 0; i++) {}
    assert(dsd_engine_channel_scan_row_confirmed(state, 0));
    assert(g_rx_watch_hits == 0 && !channel_gate_fake_closed() && dsd_squelch_setting_equal(&g_rx_squelch, &minus20));
    DSD_MEMSET(&g_rx_watch, 0, sizeof g_rx_watch);
    g_rx_watch.level = -1.0;
    DSD_MEMSET(&value, 0, sizeof value);
    assert(dsd_engine_channel_scan_edit_row(opts, state, state->scan_row_session, 1, DSD_SCAN_ROW_FIELD_SQUELCH,
                                            DSD_SCAN_ROW_EDIT_RESET, &value, NULL)
           != DSD_SCAN_ROW_EDIT_REFUSED);

    /* A configured edit between a landing and its commit, the landed row with its own -40 dB. */
    DSD_MEMSET(&value, 0, sizeof value);
    value.squelch_db = -40;
    assert(dsd_engine_channel_scan_edit_row(opts, state, state->scan_row_session, 2, DSD_SCAN_ROW_FIELD_SQUELCH,
                                            DSD_SCAN_ROW_EDIT_SET, &value, NULL)
           != DSD_SCAN_ROW_EDIT_REFUSED);
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    assert(gate_goto(opts, state, 3) == DSD_SCAN_GOTO_HOLDING);
    tune_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    assert(gate_goto(opts, state, 2) == DSD_SCAN_GOTO_PENDING);
    land_pending_tune(request);
    const dsd_squelch_setting minus25 = dsd_squelch_setting_of_level(dsd_squelch_level_from_sql(-25.0));
    (void)dsd_scan_mode_set_configured_squelch_setting(opts, state, &minus25);
    (void)dsd_squelch_analog_default_sync(opts, state);
    dsd_engine_receiver_gate_settle(opts, state, 1);
    gate_expect_closed("a configured edit over the landed nfm row 2");
    assert(dsd_engine_channel_scan_pending(opts, state) == 0);
    assert(dsd_engine_channel_scan_row_confirmed(state, 2));
    assert(!channel_gate_fake_closed() && dsd_squelch_setting_equal(&g_rx_squelch, &minus40));

    /* The reverse: the outgoing dmr row 3 with its own off, the landed nfm row 0 inheriting the edited level. */
    DSD_MEMSET(&value, 0, sizeof value);
    value.squelch_db = 0;
    assert(dsd_engine_channel_scan_edit_row(opts, state, state->scan_row_session, 3, DSD_SCAN_ROW_FIELD_SQUELCH,
                                            DSD_SCAN_ROW_EDIT_SET, &value, NULL)
           != DSD_SCAN_ROW_EDIT_REFUSED);
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    assert(gate_goto(opts, state, 3) == DSD_SCAN_GOTO_HOLDING);
    tune_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    assert(gate_goto(opts, state, 0) == DSD_SCAN_GOTO_PENDING);
    land_pending_tune(request);
    const dsd_squelch_setting minus30 = dsd_squelch_setting_of_level(dsd_squelch_level_from_sql(-30.0));
    (void)dsd_scan_mode_set_configured_squelch_setting(opts, state, &minus30);
    (void)dsd_squelch_analog_default_sync(opts, state);
    dsd_engine_receiver_gate_settle(opts, state, 1);
    gate_expect_closed("a configured edit over the landed nfm row 0");
    assert(dsd_engine_channel_scan_pending(opts, state) == 0);
    assert(dsd_engine_channel_scan_row_confirmed(state, 0));
    assert(!channel_gate_fake_closed() && dsd_squelch_setting_equal(&g_rx_squelch, &minus30));

    gate_list_free(opts, state);
}

/* The live family requests a leave or a mode switch makes, as the stream takes them: each one stays unsettled until a
   case applies it (channel_gate_fake_requests_pending()). */
static int g_family_request_family = -1;
static int g_family_requests_taken;

static int
take_family_request(int family, int kind, int width_hz) {
    (void)kind;
    (void)width_hz;
    g_family_requests_taken++;
    g_family_request_family = family;
    channel_gate_fake_requests_pending(1);
    return 0;
}

static int
take_digital_landing(int cqpsk_explicit) {
    (void)cqpsk_explicit;
    return take_family_request(DSD_RX_FAMILY_DIGITAL, DSD_ANALOG_DEMOD_FM, 0);
}

/*
 * Issue #899 (review rounds 6 and 7, P2): leaving a committed nfm -Y row (the analog default, noise +10) on a DMR
 * session whose own squelch is Off. The session's Off never runs on the analog row: the decoder writes nothing while
 * the leave's family request is unsettled, so the receiver keeps the row's noise while the analog family still runs.
 * The digital landing runs the digital gate the decoder gave with the row's (the session's Off, not the noise default,
 * round 7), and the decoder writes the session's gate once the request has settled.
 */
static void
test_row_leave_to_a_digital_session_writes_nothing_on_the_row(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    gate_list_start_on(opts, state, 1);
    static dsd_rtl_stream_metrics_hooks hooks;
    hooks = rx_gate_hooks(output_rate);
    hooks.apply_analog_profile = take_family_request;
    hooks.request_digital_family_landing = take_digital_landing;
    dsd_rtl_stream_metrics_hooks_set(&hooks);
    g_family_requests_taken = 0;
    const dsd_squelch_setting off = dsd_squelch_setting_of_level(0.0);
    g_rx_watch = off;
    g_rx_watch_hits = 0;
    const int writes_before = channel_gate_fake_writes();
    dsd_engine_channel_scan_leave(opts, state);
    dsd_engine_receiver_gate_settle(opts, state, 1);
    if (g_rx_watch_hits != 0 || channel_gate_fake_writes() != writes_before
        || !squelch_is(&g_rx_squelch, DSD_SQUELCH_MODE_NOISE, 10)) {
        DSD_FPRINTF(stderr,
                    "the leave to the DMR session: the receiver ran Off %d times, took %d writes, under mode %d "
                    "margin %d; want the row's noise +10 untouched\n",
                    g_rx_watch_hits, channel_gate_fake_writes() - writes_before, g_rx_squelch.mode,
                    g_rx_squelch.margin_db);
        assert(0);
    }
    assert(g_family_requests_taken > 0 && g_family_request_family == DSD_RX_FAMILY_DIGITAL);
    /* The family request lands the digital family: the digital gate, then the decoder's write once it settled. */
    channel_gate_fake_land(0, 0);
    gate_expect("the digital landing", DSD_SQUELCH_MODE_LEVEL, 0);
    channel_gate_fake_requests_pending(0);
    dsd_engine_receiver_gate_settle(opts, state, 0);
    assert(channel_gate_fake_writes() > writes_before);
    gate_expect("the DMR session after its family landed", DSD_SQUELCH_MODE_LEVEL, 0);
    DSD_MEMSET(&g_rx_watch, 0, sizeof g_rx_watch);
    g_rx_watch.level = -1.0;
    gate_list_free(opts, state);
}

/*
 * Issue #899 (review rounds 6 and 7): nine live family switches made while the demod thread takes none (samples
 * stalled) replace one another. The decoder keeps no record of them: while any is unsettled it writes nothing, and once
 * the receiver has settled them (here, refused where it took the last one) a later edit reaches the channel it kept.
 */
static void
test_receiver_gate_stalled_family_requests(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    gate_list_start(opts, state);
    static dsd_rtl_stream_metrics_hooks hooks;
    hooks = rx_gate_hooks(output_rate);
    hooks.apply_analog_profile = take_family_request;
    dsd_rtl_stream_metrics_hooks_set(&hooks);
    for (int i = 0; i < 9; i++) {
        (void)dsd_rtl_stream_metrics_hook_apply_analog_profile(DSD_RX_FAMILY_ANALOG, DSD_ANALOG_DEMOD_FM,
                                                               (i % 2) ? 16000 : 12500);
        dsd_engine_receiver_gate_due();
    }
    const int writes_before = channel_gate_fake_writes();
    const dsd_squelch_setting minus30 = dsd_squelch_setting_of_level(dsd_squelch_level_from_sql(-30.0));
    (void)dsd_scan_mode_set_configured_squelch_setting(opts, state, &minus30);
    (void)dsd_squelch_analog_default_sync(opts, state);
    dsd_engine_receiver_gate_settle(opts, state, 1);
    assert(channel_gate_fake_writes() == writes_before);
    gate_expect("an edit while nine requests are unsettled", DSD_SQUELCH_MODE_NOISE, 10);
    channel_gate_fake_requests_pending(0);
    dsd_engine_receiver_gate_settle(opts, state, 0);
    if (!dsd_squelch_setting_equal(&g_rx_squelch, &minus30)) {
        DSD_FPRINTF(stderr, "an edit after nine stalled requests: the receiver holds mode %d level %g, want -30 dB\n",
                    g_rx_squelch.mode, g_rx_squelch.level);
        assert(0);
    }
    gate_list_free(opts, state);
}

/* Issue #899 (review rounds 5 to 7): a settle with nothing changed and nothing due on a digital session reads,
   resolves and writes nothing; on an analog session it reads only whether a closed start waits (one lock-free load) and
   writes nothing. A change re-resolves and writes. A closed start nobody waited for (a tune that landed late) is written
   at the next settle with nothing outstanding, so no channel stays muted. */
static void
test_receiver_gate_idle_settle_is_free(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    gate_list_start(opts, state);
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    assert(gate_goto(opts, state, 1) == DSD_SCAN_GOTO_HOLDING);
    dsd_engine_receiver_gate_settle(opts, state, 0);
    int writes = channel_gate_fake_writes();
    int reads = channel_gate_fake_reads();
    for (int i = 0; i < 100; i++) {
        dsd_engine_receiver_gate_settle(opts, state, 0);
    }
    assert(channel_gate_fake_writes() == writes && channel_gate_fake_reads() == reads);
    /* A change re-resolves and writes. */
    dsd_engine_receiver_gate_settle(opts, state, 1);
    assert(channel_gate_fake_writes() == writes + 1);
    /* The nfm row on air: idle settles look for a closed start and write nothing. */
    assert(gate_goto(opts, state, 0) == DSD_SCAN_GOTO_HOLDING);
    writes = channel_gate_fake_writes();
    reads = channel_gate_fake_reads();
    for (int i = 0; i < 100; i++) {
        dsd_engine_receiver_gate_settle(opts, state, 0);
    }
    assert(channel_gate_fake_writes() == writes && channel_gate_fake_reads() == reads + 100);
    /* A late landing's closed start, nothing outstanding: written at the next settle. */
    channel_gate_fake_land(1, 1);
    gate_expect_closed("a late landing");
    dsd_engine_receiver_gate_settle(opts, state, 0);
    gate_expect("a late landing, written", DSD_SQUELCH_MODE_NOISE, 10);
    gate_list_free(opts, state);
}

/* On a PCM input the row threshold still lands in dsd_opts, where the analog input monitor (-8)
 * and its carrier stamp read it against rtl_pwr, but there is no demodulator to gate digital
 * acquisition: the scan says so once per affected row when it starts (and again for a newly
 * imported map), never per visit. */
static void
test_row_squelch_warns_once_per_row_on_pcm_input(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    opts->scanner_mode = 1;
    opts->audio_in_type = AUDIO_IN_WAV;
    opts->wav_sample_rate = 48000;
    opts->frame_dstar = 1;
    opts->rtl_squelch_level = dsd_squelch_level_from_sql(-80.0);
    state->samplesPerSymbol = 10;
    state->lcn_freq_count = 3;
    for (int row = 0; row < 3; row++) {
        *dsd_state_trunk_lcn_slot(state, row) = 150000000;
    }
    for (int row = 0; row < 3; row += 2) {
        dsd_scan_row_profile* profile = (dsd_scan_row_profile*)calloc(1, sizeof(*profile));
        assert(profile);
        profile->values.present = DSD_SCAN_OPT_SQUELCH;
        profile->values.squelch_db = -60;
        assert(dsd_channel_profile_set(state, (size_t)row, profile) == 0);
    }
    const dsd_rtl_stream_metrics_hooks hooks = {.set_channel_squelch = record_squelch_push};
    dsd_rtl_stream_metrics_hooks_set(&hooks);
    g_squelch_pushes = 0;
    g_squelch_warnings = 0;
    expected_nxdn = 0;
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    for (int visit = 0; visit < 6; visit++) {
        assert(dsd_engine_channel_scan_step(opts, state) == 1);
        /* The row's level is in force even though nothing is pushed. */
        const int row = (state->lcn_freq_roll + 2) % 3;
        assert(squelch_level_is(opts->rtl_squelch_level, row == 1 ? -80.0 : -60.0));
    }
    assert(g_squelch_warnings == 2 && g_squelch_pushes == 0);
    assert(strstr(g_squelch_warning_rows[0], "Scan channel 1 ") != NULL);
    assert(strstr(g_squelch_warning_rows[1], "Scan channel 3 ") != NULL);
    /* A new list is a new scan as far as the warning goes. */
    dsd_state_trunk_lcn_replace_begin(state);
    assert(dsd_engine_channel_scan_step(opts, state) == 1);
    assert(g_squelch_warnings == 4);
    dsd_engine_channel_scan_leave(opts, state);
    assert(squelch_level_is(opts->rtl_squelch_level, -80.0) && g_squelch_pushes == 0);

    dsd_rtl_stream_metrics_hooks_set(NULL);
    dsd_state_trunk_lcn_free(state);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    tunes = reset_count = 0;
}

/* ---- #518 analog receive core: the leave path restores the configured receive family ---- */

static int frontend_sequence;
static int analog_restore_calls;
static int analog_restore_family;
static int analog_restore_kind;
static int analog_restore_width_hz;
static int analog_restore_order;
static int digital_restore_calls;
static int digital_restore_order;
static int digital_restore_sps;
/* The front end's answer to an analog profile request: 0 queues it, -1 refuses it at once (a retune moved its rate). */
static int analog_restore_result;
/* What the front end reports: whether it runs the analog family, and the output rate the digital family lands on. */
static int fake_analog_family;
static unsigned int fake_digital_rate;
static int rate_for_family_calls;
static int rate_for_family_family;
static int rate_for_family_cqpsk;
static int rate_for_family_symbol_rate;
static int rate_for_family_explicit;

static int
record_analog_restore(int family, int kind, int width_hz) {
    analog_restore_calls++;
    analog_restore_family = family;
    analog_restore_kind = kind;
    analog_restore_width_hz = width_hz;
    analog_restore_order = ++frontend_sequence;
    return analog_restore_result;
}

static int
record_digital_restore(int cqpsk, int cqpsk_explicit, int rate, int levels, int filter, int sps) {
    (void)cqpsk_explicit;
    (void)cqpsk;
    (void)rate;
    (void)levels;
    (void)filter;
    digital_restore_calls++;
    digital_restore_order = ++frontend_sequence;
    digital_restore_sps = sps;
    return 0;
}

static int
report_analog_family(void) {
    return fake_analog_family;
}

/* Outstanding work that lands a receive family on a front end on the digital family (issue #583): a row's retune that
 * carries the digital family, still in flight when the scan is left. */
static int fake_family_landing_outstanding;
/* The digital family requests that land the digital family's landing (rtl_stream_request_digital_family_landing()). */
static int landing_request_calls;
static int landing_request_explicit;
static int landing_request_order;

static int
report_family_landing_after_pending(void) {
    return (fake_analog_family || fake_family_landing_outstanding) ? 1 : 0;
}

static int
record_digital_landing(int cqpsk_explicit) {
    landing_request_calls++;
    landing_request_explicit = cqpsk_explicit;
    landing_request_order = ++frontend_sequence;
    return 0;
}

/* The analog kind whose monitor profile the front end has published (dsd_analog_demod); -1 publishes none. */
static int fake_published_kind = -1;

static int
report_analog_profile(int* out_kind, int* out_width_hz, int* out_lpf_on) {
    if (fake_published_kind < 0) {
        return 0;
    }
    if (out_kind) {
        *out_kind = fake_published_kind;
    }
    if (out_width_hz) {
        *out_width_hz = 0;
    }
    if (out_lpf_on) {
        *out_lpf_on = 1;
    }
    return 1;
}

static unsigned int
report_output_rate_for_family(int family, int cqpsk_enable, int symbol_rate_hz, int cqpsk_explicit) {
    rate_for_family_calls++;
    rate_for_family_family = family;
    rate_for_family_cqpsk = cqpsk_enable;
    rate_for_family_symbol_rate = symbol_rate_hz;
    rate_for_family_explicit = cqpsk_explicit;
    return family == DSD_RX_FAMILY_DIGITAL ? fake_digital_rate : 48000U;
}

static void
reset_frontend_records(void) {
    frontend_sequence = 0;
    analog_restore_calls = analog_restore_family = analog_restore_kind = analog_restore_width_hz = 0;
    analog_restore_order = digital_restore_calls = digital_restore_order = digital_restore_sps = 0;
    analog_restore_result = 0;
    rate_for_family_calls = rate_for_family_family = rate_for_family_cqpsk = rate_for_family_symbol_rate = 0;
    rate_for_family_explicit = -1;
    landing_request_calls = landing_request_order = 0;
    landing_request_explicit = -1;
}

/*
 * Leaving a typed row under -fA puts the front end back on the configured analog
 * profile -- family, demodulator and channel width -- rather than a hard-coded
 * WIDE digital profile that leaves the RTL stream on the row's digital family.
 * A digital session gets the digital family first, then its symbol profile.
 * The leave says what became of the analog request (issue #578): queued (1),
 * refused at once (-1), or none asked for (0), so the decoder can reconcile it.
 */
static void
test_leave_restores_configured_receive_family(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    opts->scanner_mode = 1;
    opts->audio_in_type = AUDIO_IN_RTL;
    state->samplesPerSymbol = 10;
    assert(dsd_apply_decode_mode_preset(DSDCFG_MODE_ANALOG, DSD_DECODE_PRESET_PROFILE_CLI, opts, state) == 0);
    opts->analog_nfm_bandwidth_hz = 12500;
    const dsd_rtl_stream_metrics_hooks hooks = {.apply_demod_profile = record_digital_restore,
                                                .apply_analog_profile = record_analog_restore};
    dsd_rtl_stream_metrics_hooks_set(&hooks);

    reset_frontend_records();
    assert(dsd_scan_mode_enter(opts, state, DSD_SCAN_MODE_DMR) == 0);
    assert(opts->analog_only == 0 && opts->frame_dmr == 1);
    assert(dsd_engine_channel_scan_leave(opts, state) == 1);
    assert(opts->analog_only == 1 && dsd_opts_is_analog_family(opts));
    assert(analog_restore_calls == 1);
    assert(analog_restore_family == DSD_RX_FAMILY_ANALOG);
    assert(analog_restore_kind == DSD_ANALOG_DEMOD_FM);
    assert(analog_restore_width_hz == 12500);
    assert(digital_restore_calls == 0);
    /* A second leave with nothing active asks the front end for nothing. */
    assert(dsd_engine_channel_scan_leave(opts, state) == 0);
    assert(analog_restore_calls == 1);

    /* The front end refuses the configured width at once: the leave still restores the configured options, and says
     * so. */
    reset_frontend_records();
    analog_restore_result = -1;
    assert(dsd_scan_mode_enter(opts, state, DSD_SCAN_MODE_NXDN48) == 0);
    assert(dsd_engine_channel_scan_leave(opts, state) == -1);
    assert(opts->analog_only == 1 && dsd_opts_is_analog_family(opts));
    assert(analog_restore_calls == 1 && analog_restore_width_hz == 12500);
    analog_restore_result = 0;

    /* The configured demodulator kind survives a typed row: the row's digital preset puts the kind back to FM, and
     * leaving the row restores the configured kind together with that kind's width. */
    opts->analog_demod = DSD_ANALOG_DEMOD_AM;
    opts->analog_am_bandwidth_hz = 9000;
    reset_frontend_records();
    assert(dsd_scan_mode_enter(opts, state, DSD_SCAN_MODE_DMR) == 0);
    assert(opts->analog_only == 0 && opts->analog_demod == DSD_ANALOG_DEMOD_FM);
    dsd_engine_channel_scan_leave(opts, state);
    assert(opts->analog_demod == DSD_ANALOG_DEMOD_AM);
    assert(analog_restore_calls == 1 && analog_restore_kind == DSD_ANALOG_DEMOD_AM);
    assert(analog_restore_width_hz == 9000);
    opts->analog_demod = DSD_ANALOG_DEMOD_FM;
    opts->analog_am_bandwidth_hz = 0;
    opts->analog_nfm_bandwidth_hz = 12500;

    /* The unset default travels as 0, never as a resolved 16 kHz. */
    opts->analog_nfm_bandwidth_hz = 0;
    reset_frontend_records();
    assert(dsd_scan_mode_enter(opts, state, DSD_SCAN_MODE_P25) == 0);
    dsd_engine_channel_scan_leave(opts, state);
    assert(analog_restore_calls == 1 && analog_restore_width_hz == 0);

    /* A digital session: digital family first, then the symbol profile it runs on. No monitor is asked for. */
    assert(dsd_apply_decode_mode_preset(DSDCFG_MODE_DMR, DSD_DECODE_PRESET_PROFILE_CLI, opts, state) == 0);
    reset_frontend_records();
    assert(dsd_scan_mode_enter(opts, state, DSD_SCAN_MODE_NXDN48) == 0);
    assert(dsd_engine_channel_scan_leave(opts, state) == 0);
    assert(analog_restore_calls == 1 && analog_restore_family == DSD_RX_FAMILY_DIGITAL);
    assert(digital_restore_calls == 1 && analog_restore_order < digital_restore_order);

    /* Off RTL nothing is asked of the front end. */
    opts->audio_in_type = AUDIO_IN_WAV;
    reset_frontend_records();
    assert(dsd_scan_mode_enter(opts, state, DSD_SCAN_MODE_P25) == 0);
    assert(dsd_engine_channel_scan_leave(opts, state) == 0);
    assert(analog_restore_calls == 0 && digital_restore_calls == 0);
    assert(dsd_apply_decode_mode_preset(DSDCFG_MODE_ANALOG, DSD_DECODE_PRESET_PROFILE_CLI, opts, state) == 0);
    assert(dsd_scan_mode_enter(opts, state, DSD_SCAN_MODE_P25) == 0);
    assert(dsd_engine_channel_scan_leave(opts, state) == 0);
    assert(analog_restore_calls == 0);
    assert(dsd_engine_channel_scan_leave(NULL, state) == 0);
    assert(dsd_engine_channel_scan_leave(opts, NULL) == 0);

    dsd_rtl_stream_metrics_hooks_set(NULL);
    dsd_state_trunk_lcn_free(state);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
}

/*
 * A -fA session scanning a typed DMR row, whose configured mode the operator changes to P25 Phase 2 while the row
 * runs. The command times the saved configuration for the rate it reads then, the analog monitor's resampled 48 kHz
 * (8 samples per 6000 sym/s symbol), and leaves the front end alone until the row's constraint is gone. Leaving the
 * scan is what switches the front end to the digital family, which runs at the 24 kHz DSP rate: the leave times the
 * decoder, and the symbol profile it publishes, for the rate that family lands on (4 samples per symbol), as a mode
 * change outside a row does. A front end already on the digital family keeps the timing the configuration saved.
 */
static void
test_leave_retimes_the_digital_landing(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    opts->scanner_mode = 1;
    opts->audio_in_type = AUDIO_IN_RTL;
    state->samplesPerSymbol = 10;
    assert(dsd_apply_decode_mode_preset(DSDCFG_MODE_ANALOG, DSD_DECODE_PRESET_PROFILE_CLI, opts, state) == 0);
    const dsd_rtl_stream_metrics_hooks hooks = {.apply_demod_profile = record_digital_restore,
                                                .apply_analog_profile = record_analog_restore,
                                                .analog_family_active = report_analog_family,
                                                .output_rate_for_family = report_output_rate_for_family};
    dsd_rtl_stream_metrics_hooks_set(&hooks);

    assert(dsd_scan_mode_enter(opts, state, DSD_SCAN_MODE_DMR) == 0);
    assert(dsd_scan_mode_options(opts, state, NULL) == 0);
    assert(dsd_scan_mode_suspend(opts, state) == 1);
    /* What DSD_APP_CMD_DECODE_MODE_SET does while the row's constraint is suspended: the preset, the timing at the
     * 48 kHz the stream outputs now, and the mode's SPS hunt profile (svc_publish_symbol_profile()). */
    assert(dsd_apply_decode_mode_preset(DSDCFG_MODE_P25P2, DSD_DECODE_PRESET_PROFILE_CLI, opts, state) == 0);
    state->samplesPerSymbol = 8;
    state->symbolCenter = dsd_opts_symbol_center(8);
    state->sps_hunt_idx = DSD_FRAME_SYNC_SPS_PROFILE_6000_4;
    state->symbol_timing_symbol_rate_hz = 1234; /* saved with the configuration: the leave's retime records 6000 */
    (void)dsd_scan_mode_resume(opts, state);
    assert(opts->frame_dmr == 1);

    reset_frontend_records();
    fake_analog_family = 1;
    fake_digital_rate = 24000U;
    dsd_engine_channel_scan_leave(opts, state);
    assert(opts->analog_only == 0 && opts->frame_p25p2 == 1);
    assert(analog_restore_calls == 1 && analog_restore_family == DSD_RX_FAMILY_DIGITAL);
    assert(digital_restore_calls == 1 && analog_restore_order < digital_restore_order);
    assert(rate_for_family_calls == 1 && rate_for_family_family == DSD_RX_FAMILY_DIGITAL);
    assert(rate_for_family_symbol_rate == 6000);
    assert(rate_for_family_cqpsk == (state->rf_mod == 1));
    /* The leave is a live request, which lands where an open of the mode would: DSD_NEO_CQPSK decides it (#583). */
    assert(rate_for_family_explicit == 0);
    assert(state->samplesPerSymbol == 4);
    assert(state->symbolCenter == dsd_opts_symbol_center(4));
    assert(digital_restore_sps == 4);
    assert(state->symbol_timing_symbol_rate_hz == 6000);

    /* A digital session's front end is already on the digital family: nothing to predict, the saved timing stands. It
     * is digital from the row's entry on, so the row is not timed for a landing either (issue #583: the leave decides
     * by the row's recorded decision too, test_leave_keeps_the_rows_recorded_landing()). */
    fake_analog_family = 0;
    assert(dsd_apply_decode_mode_preset(DSDCFG_MODE_DMR, DSD_DECODE_PRESET_PROFILE_CLI, opts, state) == 0);
    state->samplesPerSymbol = 5;
    state->symbolCenter = dsd_opts_symbol_center(5);
    state->symbol_timing_symbol_rate_hz = 1234;
    assert(dsd_scan_mode_enter(opts, state, DSD_SCAN_MODE_NXDN48) == 0);
    assert(dsd_scan_mode_options(opts, state, NULL) == 0);
    assert(dsd_scan_mode_timed_digital_family(state) == 0);
    assert(state->symbol_timing_symbol_rate_hz == 2400);
    reset_frontend_records();
    dsd_engine_channel_scan_leave(opts, state);
    assert(opts->frame_dmr == 1);
    assert(rate_for_family_calls == 0);
    assert(state->samplesPerSymbol == 5 && digital_restore_sps == 5);
    assert(state->symbol_timing_symbol_rate_hz == 1234); /* the saved record stands with its timing */

    fake_digital_rate = 0U;
    dsd_rtl_stream_metrics_hooks_set(NULL);
    dsd_state_trunk_lcn_free(state);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
}

/*
 * Issue #583: the leave times the configured decoder for the digital family's landing whenever a digital retune queued
 * now would land there: while the front end runs the analog family, and also on a front end already digital while
 * outstanding work lands a family (a row's retune that carries the digital family, still in flight). The digital family
 * it then asks for is the one that lands that prediction whichever family the front end runs where it lands
 * (rtl_stream_request_digital_family_landing()), with no CQPSK choice of a target's own: the configured decoder lands
 * where an open of the mode would. A retune that landed before the leave's request leaves it landing the same
 * prediction; one still outstanding is superseded by it. With nothing outstanding on a digital front end the saved
 * timing stands and the plain request is made, as a digital-only session always has.
 */
static void
test_leave_lands_where_it_times_the_configured_decoder(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    opts->scanner_mode = 1;
    opts->audio_in_type = AUDIO_IN_RTL;
    assert(dsd_apply_decode_mode_preset(DSDCFG_MODE_DMR, DSD_DECODE_PRESET_PROFILE_CLI, opts, state) == 0);
    const dsd_rtl_stream_metrics_hooks hooks = {.apply_demod_profile = record_digital_restore,
                                                .apply_analog_profile = record_analog_restore,
                                                .request_digital_family_landing = record_digital_landing,
                                                .analog_family_active = report_analog_family,
                                                .family_landing_after_pending = report_family_landing_after_pending,
                                                .output_rate_for_family = report_output_rate_for_family};
    dsd_rtl_stream_metrics_hooks_set(&hooks);

    static const struct {
        int analog_family;
        int outstanding;
        int sps; /* the configured decoder's timing once the leave has run */
    } legs[] = {
        {0, 1, 5},  /* a digital front end with a digital-family retune in flight: timed for its 24 kHz landing */
        {1, 0, 5},  /* the analog family runs: the switch lands at 24 kHz */
        {0, 0, 10}, /* nothing outstanding: the timing the configuration saved stands */
    };

    for (size_t i = 0; i < sizeof legs / sizeof legs[0]; i++) {
        state->samplesPerSymbol = 10;
        state->symbolCenter = dsd_opts_symbol_center(10);
        state->symbol_timing_symbol_rate_hz = 1234;
        assert(dsd_scan_mode_enter(opts, state, DSD_SCAN_MODE_NXDN48) == 0);
        assert(dsd_scan_mode_options(opts, state, NULL) == 0);
        /* The row's retune was prepared and spent whatever landing decision its entry recorded, so the stream's answer
           at the leave decides here (test_leave_keeps_the_rows_recorded_landing() covers a decision a resume
           recorded again). */
        (void)dsd_scan_mode_take_timed_digital_family(state);
        reset_frontend_records();
        fake_analog_family = legs[i].analog_family;
        fake_family_landing_outstanding = legs[i].outstanding;
        fake_digital_rate = 24000U;
        dsd_engine_channel_scan_leave(opts, state);
        assert(opts->analog_only == 0 && opts->frame_dmr == 1);
        assert(state->samplesPerSymbol == legs[i].sps && digital_restore_sps == legs[i].sps);
        /* A retime records DMR's rate; the saved timing stands with its saved record (the row recorded 2400). */
        assert(state->symbol_timing_symbol_rate_hz == (legs[i].sps == 5 ? 4800 : 1234));
        assert(digital_restore_calls == 1);
        if (legs[i].sps == 5) {
            assert(rate_for_family_calls == 1 && rate_for_family_family == DSD_RX_FAMILY_DIGITAL);
            assert(rate_for_family_symbol_rate == 4800 && rate_for_family_explicit == 0);
            assert(landing_request_calls == 1 && landing_request_explicit == 0);
            assert(landing_request_order < digital_restore_order);
            assert(analog_restore_calls == 0);
        } else {
            assert(rate_for_family_calls == 0 && landing_request_calls == 0);
            assert(analog_restore_calls == 1 && analog_restore_family == DSD_RX_FAMILY_DIGITAL);
            assert(analog_restore_order < digital_restore_order);
        }
    }

    fake_analog_family = 0;
    fake_family_landing_outstanding = 0;
    fake_digital_rate = 0U;
    dsd_rtl_stream_metrics_hooks_set(NULL);
    dsd_state_trunk_lcn_free(state);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
}

/*
 * Issue #583: the leave decides the landing once, by the rule a row's timing and a republish follow: the configured
 * mode is digital and the row on air was timed for the digital family's landing, or the stream says the analog family
 * runs or outstanding work lands a family. A scoped command's resume under the row timed it for that landing while the
 * row's retune, carrying the digital family, was outstanding; that work then failed before the scan stopped, so the
 * stream's answer fell to 0 while the row's recorded decision stayed 1. The leave reads that decision before it removes
 * the scope, so it still times the configured decoder for the landing and asks for the landing, rather than publish a
 * profile timed for the landing over a front end the plain request leaves where it runs. With neither the row's
 * decision nor the stream's answer the saved timing stands and the plain request is made.
 */
static void
test_leave_keeps_the_rows_recorded_landing(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    opts->scanner_mode = 1;
    opts->audio_in_type = AUDIO_IN_RTL;
    assert(dsd_apply_decode_mode_preset(DSDCFG_MODE_DMR, DSD_DECODE_PRESET_PROFILE_CLI, opts, state) == 0);
    const dsd_rtl_stream_metrics_hooks hooks = {.apply_demod_profile = record_digital_restore,
                                                .apply_analog_profile = record_analog_restore,
                                                .request_digital_family_landing = record_digital_landing,
                                                .analog_family_active = report_analog_family,
                                                .family_landing_after_pending = report_family_landing_after_pending,
                                                .output_rate_for_family = report_output_rate_for_family};
    dsd_rtl_stream_metrics_hooks_set(&hooks);
    fake_digital_rate = 24000U;

    static const struct {
        int recorded; /* the row's resume timed it for the landing before the outstanding work failed */
        int sps;      /* the configured decoder's timing once the leave has run */
    } legs[] = {
        {1, 5},  /* timed for its 24 kHz landing, as the row was */
        {0, 10}, /* no decision and nothing outstanding: the timing the configuration saved stands */
    };

    for (size_t i = 0; i < sizeof legs / sizeof legs[0]; i++) {
        state->samplesPerSymbol = 10;
        state->symbolCenter = dsd_opts_symbol_center(10);
        fake_analog_family = 0;
        fake_family_landing_outstanding = legs[i].recorded;
        assert(dsd_scan_mode_enter(opts, state, DSD_SCAN_MODE_NXDN48) == 0);
        assert(dsd_scan_mode_options(opts, state, NULL) == 0);
        /* The row's retune is prepared and spends the entry's decision (dsd_engine_prepare_scan_profile()). */
        (void)dsd_scan_mode_take_timed_digital_family(state);
        /* A scoped command's resume re-times the row while that retune is still outstanding. */
        assert(dsd_scan_mode_suspend(opts, state));
        (void)dsd_scan_mode_resume(opts, state);
        assert(dsd_scan_mode_timed_digital_family(state) == legs[i].recorded);
        /* The outstanding work fails: the stream's answer falls to 0 before the scan stops. */
        fake_family_landing_outstanding = 0;
        reset_frontend_records();
        dsd_engine_channel_scan_leave(opts, state);
        assert(opts->analog_only == 0 && opts->frame_dmr == 1);
        assert(state->samplesPerSymbol == legs[i].sps && digital_restore_sps == legs[i].sps);
        assert(digital_restore_calls == 1);
        assert(dsd_scan_mode_timed_digital_family(state) == 0);
        if (legs[i].recorded) {
            assert(rate_for_family_calls == 1 && rate_for_family_family == DSD_RX_FAMILY_DIGITAL);
            assert(rate_for_family_symbol_rate == 4800 && rate_for_family_explicit == 0);
            assert(landing_request_calls == 1 && landing_request_explicit == 0);
            assert(landing_request_order < digital_restore_order);
            assert(analog_restore_calls == 0);
        } else {
            assert(rate_for_family_calls == 0 && landing_request_calls == 0);
            assert(analog_restore_calls == 1 && analog_restore_family == DSD_RX_FAMILY_DIGITAL);
            assert(analog_restore_order < digital_restore_order);
        }
    }

    fake_family_landing_outstanding = 0;
    fake_digital_rate = 0U;
    dsd_rtl_stream_metrics_hooks_set(NULL);
    dsd_state_trunk_lcn_free(state);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
}

/*
 * The decoder's part-collected analog monitor block holds samples of the front end's output family. A leave that
 * switches the front end between the analog and digital families drops it, so the first block the other family
 * completes does not start with them, and so does one that switches the analog monitor between FM and AM (issue #524);
 * a leave that keeps the family and kind keeps it, and off RTL there is no front end family to switch. A leave that
 * switches the family also forgets the received tone (issue #522), which described the old family's reception.
 */
static void
test_leave_family_switch_drops_partial_analog_block(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    opts->scanner_mode = 1;
    opts->audio_in_type = AUDIO_IN_RTL;
    state->samplesPerSymbol = 10;
    assert(dsd_apply_decode_mode_preset(DSDCFG_MODE_ANALOG, DSD_DECODE_PRESET_PROFILE_CLI, opts, state) == 0);
    const dsd_rtl_stream_metrics_hooks hooks = {.apply_demod_profile = record_digital_restore,
                                                .apply_analog_profile = record_analog_restore,
                                                .analog_profile = report_analog_profile,
                                                .analog_family_active = report_analog_family,
                                                .output_rate_for_family = report_output_rate_for_family};
    dsd_rtl_stream_metrics_hooks_set(&hooks);

    /* -fA with a typed DMR row, which runs on the analog family's monitor output: the leave keeps the family. */
    reset_frontend_records();
    analog_block_resets = 0;
    fake_analog_family = 1;
    assert(dsd_scan_mode_enter(opts, state, DSD_SCAN_MODE_DMR) == 0);
    dsd_engine_channel_scan_leave(opts, state);
    assert(analog_restore_calls == 1 && analog_restore_family == DSD_RX_FAMILY_ANALOG);
    assert(analog_block_resets == 0);

    /* Analog configured while the front end runs the digital family (Analog picked under a digital session's row). */
    reset_frontend_records();
    analog_block_resets = 0;
    fake_analog_family = 0;
    assert(dsd_scan_mode_enter(opts, state, DSD_SCAN_MODE_DMR) == 0);
    seed_received_tone(state);
    uint32_t generation = state->analog_rx.generation;
    dsd_engine_channel_scan_leave(opts, state);
    assert(analog_restore_calls == 1 && analog_restore_family == DSD_RX_FAMILY_ANALOG);
    assert(analog_block_resets == 1);
    assert(received_tone_cleared(state) && state->analog_rx.generation != generation);

    /* A digital mode configured while the front end still runs the analog family. */
    assert(dsd_apply_decode_mode_preset(DSDCFG_MODE_DMR, DSD_DECODE_PRESET_PROFILE_CLI, opts, state) == 0);
    reset_frontend_records();
    analog_block_resets = 0;
    fake_analog_family = 1;
    fake_digital_rate = 24000U;
    assert(dsd_scan_mode_enter(opts, state, DSD_SCAN_MODE_NXDN48) == 0);
    seed_received_tone(state);
    generation = state->analog_rx.generation;
    dsd_engine_channel_scan_leave(opts, state);
    assert(analog_restore_calls == 1 && analog_restore_family == DSD_RX_FAMILY_DIGITAL);
    assert(analog_block_resets == 1);
    assert(received_tone_cleared(state) && state->analog_rx.generation != generation);

    /* Digital configured on a digital front end. */
    reset_frontend_records();
    analog_block_resets = 0;
    fake_analog_family = 0;
    assert(dsd_scan_mode_enter(opts, state, DSD_SCAN_MODE_NXDN48) == 0);
    dsd_engine_channel_scan_leave(opts, state);
    assert(analog_restore_calls == 1 && analog_restore_family == DSD_RX_FAMILY_DIGITAL);
    assert(analog_block_resets == 0);

    /* -fM (issue #524) left from an nfm row, whose FM monitor the front end runs: the family stays analog but the kind
       changes, so the block of FM audio is dropped rather than played as AM. */
    assert(dsd_apply_decode_mode_preset(DSDCFG_MODE_AM, DSD_DECODE_PRESET_PROFILE_CLI, opts, state) == 0);
    reset_frontend_records();
    analog_block_resets = 0;
    fake_analog_family = 1;
    fake_published_kind = DSD_ANALOG_DEMOD_FM;
    assert(dsd_scan_mode_enter(opts, state, DSD_SCAN_MODE_NFM) == 0);
    assert(opts->analog_demod == DSD_ANALOG_DEMOD_FM);
    dsd_engine_channel_scan_leave(opts, state);
    assert(opts->analog_demod == DSD_ANALOG_DEMOD_AM);
    assert(analog_restore_calls == 1 && analog_restore_family == DSD_RX_FAMILY_ANALOG);
    assert(analog_restore_kind == DSD_ANALOG_DEMOD_AM);
    assert(analog_block_resets == 1);

    /* ...and from a blank row, whose AM monitor it already runs: nothing to drop. */
    reset_frontend_records();
    analog_block_resets = 0;
    fake_published_kind = DSD_ANALOG_DEMOD_AM;
    assert(dsd_scan_mode_enter(opts, state, DSD_SCAN_MODE_INHERIT) == 0);
    dsd_engine_channel_scan_leave(opts, state);
    assert(analog_restore_calls == 1 && analog_restore_kind == DSD_ANALOG_DEMOD_AM);
    assert(analog_block_resets == 0);

    /* -fA left from an nfm row: the same kind, so the block stays. */
    assert(dsd_apply_decode_mode_preset(DSDCFG_MODE_ANALOG, DSD_DECODE_PRESET_PROFILE_CLI, opts, state) == 0);
    reset_frontend_records();
    analog_block_resets = 0;
    fake_published_kind = DSD_ANALOG_DEMOD_FM;
    assert(dsd_scan_mode_enter(opts, state, DSD_SCAN_MODE_NFM) == 0);
    dsd_engine_channel_scan_leave(opts, state);
    assert(analog_restore_calls == 1 && analog_restore_kind == DSD_ANALOG_DEMOD_FM);
    assert(analog_block_resets == 0);
    fake_published_kind = -1;

    /* Off RTL. */
    opts->audio_in_type = AUDIO_IN_WAV;
    reset_frontend_records();
    analog_block_resets = 0;
    fake_analog_family = 1;
    assert(dsd_scan_mode_enter(opts, state, DSD_SCAN_MODE_P25) == 0);
    dsd_engine_channel_scan_leave(opts, state);
    assert(analog_restore_calls == 0 && analog_block_resets == 0);

    fake_analog_family = 0;
    fake_digital_rate = 0U;
    dsd_rtl_stream_metrics_hooks_set(NULL);
    dsd_state_trunk_lcn_free(state);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
}

/* ---- Received tone or code (issues #522, #523) ------------------------------------------- */

/* A row the scanner commits to starts with no received tone, whether its tune resolved later
   (a pending request the sync service commits) or at once (a step whose tune completed): the
   new row cannot inherit the outgoing row's. */
static void
test_rx_tone_row_commit_and_step_clear(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    opts->audio_in_type = AUDIO_IN_WAV;
    opts->wav_sample_rate = 48000;
    opts->frame_dstar = 1;
    opts->scanner_mode = 1;
    state->samplesPerSymbol = 10;
    state->lcn_freq_count = 2;
    for (int row = 0; row < 2; row++) {
        *dsd_state_trunk_lcn_slot(state, row) = 150000000;
    }
    expected_nxdn = 0;
    reset_count = untrunked_forget_count = 0;

    /* The outgoing row's tone is still on the publication while the tune is pending ... */
    tune_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    assert(dsd_engine_channel_scan_step(opts, state) == 0);
    assert(state->lcn_freq_roll == 0 && dsd_engine_channel_scan_pending(opts, state) == 1);
    seed_received_tone(state);
    uint32_t generation = state->analog_rx.generation;
    dsd_trunk_tuning_request_publish(request, DSD_TRUNK_TUNE_RESULT_OK);
    state->synctype = DSD_SYNC_P25P1_POS;
    assert(!dsd_engine_channel_scan_service_sync(opts, state));
    assert(state->lcn_freq_roll == 1 && reset_count == 1);
    /* The commit forgets the untrunked carrier state with the rest of the outgoing row's (issue #575). */
    assert(untrunked_forget_count == reset_count);
    /* ... and the row commit takes it away. */
    assert(received_tone_cleared(state) && state->analog_rx.generation != generation);

    /* A step whose tune completes at once commits the next row the same way. */
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    seed_received_tone(state);
    generation = state->analog_rx.generation;
    assert(dsd_engine_channel_scan_step(opts, state) == 1);
    assert(state->lcn_freq_roll == 2);
    assert(received_tone_cleared(state) && state->analog_rx.generation != generation);

    /* A received DCS code (issue #523) is no more the next row's than a tone is: the retune
       to the next row clears it, pending or completed. */
    tune_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    assert(dsd_engine_channel_scan_step(opts, state) == 0);
    seed_received_code(state);
    generation = state->analog_rx.generation;
    dsd_trunk_tuning_request_publish(request, DSD_TRUNK_TUNE_RESULT_OK);
    state->synctype = DSD_SYNC_P25P1_POS;
    assert(!dsd_engine_channel_scan_service_sync(opts, state));
    assert(received_tone_cleared(state) && state->analog_rx.generation != generation);
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    seed_received_code(state);
    generation = state->analog_rx.generation;
    assert(dsd_engine_channel_scan_step(opts, state) == 1);
    assert(received_tone_cleared(state) && state->analog_rx.generation != generation);

    dsd_state_trunk_lcn_free(state);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    tunes = reset_count = 0;
}

/* --- Issue #526: nfm rows --- */

static dsd_scan_row_profile*
nfm_row_profile(dsd_state* state, int row, uint32_t present, int width_hz, int squelch_db) {
    dsd_scan_row_profile* profile = (dsd_scan_row_profile*)calloc(1, sizeof(*profile));
    assert(profile);
    profile->values.present = present;
    profile->values.channel_bw_hz = width_hz;
    profile->values.squelch_db = squelch_db;
    assert(dsd_channel_profile_set(state, (size_t)row, profile) == 0);
    return profile;
}

/* A map mixing nfm and digital rows: every row tunes with its own family and width in force, the
 * nfm row commits the analog monitor at its width (the configured one without its own), the next
 * digital row puts the digital decoder and the configured width back, each commit opens the sink
 * its row plays through, and leave restores the configured session. A manual step and a failed
 * row move through nfm rows the way they move through digital ones. */
static void
test_nfm_rows_switch_family_width_and_sink(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    opts->scanner_mode = 1;
    opts->audio_in_type = AUDIO_IN_WAV;
    opts->wav_sample_rate = 48000;
    assert(dsd_apply_decode_mode_preset(DSDCFG_MODE_DMR, DSD_DECODE_PRESET_PROFILE_CLI, opts, state) == 0);
    opts->analog_nfm_bandwidth_hz = 20000;
    opts->rtl_squelch_level = dsd_squelch_level_from_sql(-60.0);
    state->samplesPerSymbol = 10;
    state->lcn_freq_count = 4;
    for (int row = 0; row < 4; row++) {
        *dsd_state_trunk_lcn_slot(state, row) = 150000000;
    }
    assert(dsd_channel_mode_set(state, 0, DSD_SCAN_MODE_DMR) == 0);
    assert(dsd_channel_mode_set(state, 1, DSD_SCAN_MODE_NFM) == 0);
    assert(dsd_channel_mode_set(state, 2, DSD_SCAN_MODE_NFM) == 0);
    assert(dsd_channel_mode_set(state, 3, DSD_SCAN_MODE_DMR) == 0);
    (void)nfm_row_profile(state, 1, DSD_SCAN_OPT_BANDWIDTH, 12500, 0);
    expected_nxdn = 0;
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    g_ensure_analog_calls = g_ensure_digital_calls = 0;

    assert(dsd_engine_channel_scan_step(opts, state) == 1);
    assert(state->lcn_freq_roll == 1 && opts->frame_dmr && !opts->analog_only && tuned_analog_only == 0);
    assert(g_ensure_digital_calls == 1 && g_ensure_analog_calls == 0);

    assert(dsd_engine_channel_scan_step(opts, state) == 1);
    assert(tuned_analog_only == 1 && tuned_nfm_width_hz == 12500);
    assert(state->lcn_freq_roll == 2 && opts->analog_only == 1 && opts->monitor_input_audio == 1 && !opts->frame_dmr);
    assert(opts->analog_nfm_bandwidth_hz == 12500 && dsd_scan_mode_active(state) == DSD_SCAN_MODE_NFM);
    assert(dsd_scan_mode_configured_view(state)->analog_nfm_bandwidth_hz == 20000);
    assert(g_ensure_analog_calls == 1);

    assert(dsd_engine_channel_scan_step(opts, state) == 1);
    assert(tuned_analog_only == 1 && tuned_nfm_width_hz == 20000 && opts->analog_nfm_bandwidth_hz == 20000);
    assert(g_ensure_analog_calls == 2);

    assert(dsd_engine_channel_scan_step(opts, state) == 1);
    assert(tuned_analog_only == 0 && tuned_nfm_width_hz == 20000);
    assert(state->lcn_freq_roll == 4 && opts->frame_dmr && !opts->analog_only && !opts->monitor_input_audio);
    assert(g_ensure_digital_calls == 2);

    /* A manual step wraps onto the nfm row with its width. */
    assert(dsd_engine_channel_scan_step_manual(opts, state) == 1);
    assert(state->lcn_freq_roll == 1 && !opts->analog_only);
    assert(dsd_engine_channel_scan_step_manual(opts, state) == 1);
    assert(state->lcn_freq_roll == 2 && opts->analog_only && opts->analog_nfm_bandwidth_hz == 12500);
    /* A row that cannot be tuned is skipped with the nfm row left in force. */
    tune_result = DSD_TRUNK_TUNE_RESULT_FAILED;
    assert(dsd_engine_channel_scan_step(opts, state) == -1);
    assert(state->lcn_freq_roll == 3 && opts->analog_only && opts->analog_nfm_bandwidth_hz == 12500);
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;

    dsd_engine_channel_scan_leave(opts, state);
    assert(!opts->analog_only && opts->frame_dmr && opts->analog_nfm_bandwidth_hz == 20000);
    dsd_state_trunk_lcn_free(state);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    tunes = reset_count = 0;
}

/* The configured NFM width is what an nfm row without its own width tunes with, on a digital session too. The width
 * command edits it without suspending the scope, so an edit made while such a row's tune is outstanding restages the
 * tune, as any configured acquisition change does, rather than committing the row on a front end tuned for the old
 * width. A width edit under a digital row's outstanding tune is no acquisition change there, and commits. */
static void
test_nfm_row_restages_after_a_configured_width_edit(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    opts->scanner_mode = 1;
    opts->audio_in_type = AUDIO_IN_WAV;
    opts->wav_sample_rate = 48000;
    assert(dsd_apply_decode_mode_preset(DSDCFG_MODE_DMR, DSD_DECODE_PRESET_PROFILE_CLI, opts, state) == 0);
    opts->analog_nfm_bandwidth_hz = 20000;
    state->samplesPerSymbol = 10;
    state->lcn_freq_count = 2;
    for (int row = 0; row < 2; row++) {
        *dsd_state_trunk_lcn_slot(state, row) = 150000000;
    }
    assert(dsd_channel_mode_set(state, 0, DSD_SCAN_MODE_DMR) == 0);
    assert(dsd_channel_mode_set(state, 1, DSD_SCAN_MODE_NFM) == 0);
    expected_nxdn = 0;

    /* The DMR row's tune is outstanding when the width changes: it commits as staged. */
    tune_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    assert(dsd_engine_channel_scan_step(opts, state) == 0);
    assert(dsd_scan_mode_set_configured_nfm_bandwidth(opts, state, 16000) == 1);
    int before = tunes;
    dsd_trunk_tuning_request_publish(request, DSD_TRUNK_TUNE_RESULT_OK);
    assert(dsd_engine_channel_scan_pending(opts, state) == 0);
    assert(tunes == before && state->lcn_freq_roll == 1 && opts->frame_dmr && !opts->analog_only);
    assert(opts->analog_nfm_bandwidth_hz == 16000);

    /* The nfm row's tune carried 16 kHz; an edit to 11.25 kHz before it lands restages it at the new width. */
    assert(dsd_engine_channel_scan_step(opts, state) == 0);
    assert(tuned_analog_only == 1 && tuned_nfm_width_hz == 16000);
    assert(dsd_scan_mode_set_configured_nfm_bandwidth(opts, state, 11250) == 1);
    before = tunes;
    dsd_trunk_tuning_request_publish(request, DSD_TRUNK_TUNE_RESULT_OK);
    assert(dsd_engine_channel_scan_pending(opts, state) == 1);
    assert(tunes == before && state->lcn_freq_roll == 1);
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    assert(dsd_engine_channel_scan_pending(opts, state) == 0);
    assert(tunes == before + 1 && tuned_analog_only == 1 && tuned_nfm_width_hz == 11250);
    assert(state->lcn_freq_roll == 2 && opts->analog_only && opts->analog_nfm_bandwidth_hz == 11250);

    dsd_engine_channel_scan_leave(opts, state);
    assert(!opts->analog_only && opts->frame_dmr && opts->analog_nfm_bandwidth_hz == 11250);
    dsd_state_trunk_lcn_free(state);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    tunes = reset_count = 0;
}

/* Issue #524: a staged tune carries the configured width of the analog kind its row runs, and only that one: an nfm
 * row's NFM width, on an AM session too, and a blank row's width of the configured kind, AM there. An edit to the other
 * kind's width while that tune is outstanding changes nothing it carries, so the row commits as staged, with no second
 * tune to the same channel; an edit to the width it carries restages it at the new width. */
static void
test_row_restages_only_for_the_width_its_kind_runs(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    opts->scanner_mode = 1;
    opts->audio_in_type = AUDIO_IN_WAV;
    opts->wav_sample_rate = 48000;
    assert(dsd_apply_decode_mode_preset(DSDCFG_MODE_ANALOG, DSD_DECODE_PRESET_PROFILE_CLI, opts, state) == 0);
    opts->analog_demod = DSD_ANALOG_DEMOD_AM;
    opts->analog_am_bandwidth_hz = 10000;
    opts->analog_nfm_bandwidth_hz = 20000;
    state->samplesPerSymbol = 10;
    state->lcn_freq_count = 2;
    for (int row = 0; row < 2; row++) {
        *dsd_state_trunk_lcn_slot(state, row) = 150000000;
    }
    assert(dsd_channel_mode_set(state, 0, DSD_SCAN_MODE_NFM) == 0);
    assert(dsd_channel_mode_set(state, 1, DSD_SCAN_MODE_INHERIT) == 0);
    expected_nxdn = 0;
    tune_result = DSD_TRUNK_TUNE_RESULT_PENDING;

    /* The nfm row's tune carries the NFM width: an AM width edit leaves it as staged. */
    assert(dsd_engine_channel_scan_step(opts, state) == 0);
    assert(tuned_analog_only == 1 && tuned_analog_kind == DSD_ANALOG_DEMOD_FM && tuned_nfm_width_hz == 20000);
    assert(dsd_scan_mode_set_configured_analog_width(opts, state, DSD_ANALOG_DEMOD_AM, 8000) == 1);
    int before = tunes;
    dsd_trunk_tuning_request_publish(request, DSD_TRUNK_TUNE_RESULT_OK);
    assert(dsd_engine_channel_scan_pending(opts, state) == 0);
    assert(tunes == before && state->lcn_freq_roll == 1 && opts->analog_demod == DSD_ANALOG_DEMOD_FM);

    /* The blank row's tune carries the AM width: an NFM width edit leaves it as staged too. */
    assert(dsd_engine_channel_scan_step(opts, state) == 0);
    assert(tuned_analog_only == 1 && tuned_analog_kind == DSD_ANALOG_DEMOD_AM && tuned_am_width_hz == 8000);
    assert(dsd_scan_mode_set_configured_analog_width(opts, state, DSD_ANALOG_DEMOD_FM, 16000) == 1);
    before = tunes;
    dsd_trunk_tuning_request_publish(request, DSD_TRUNK_TUNE_RESULT_OK);
    assert(dsd_engine_channel_scan_pending(opts, state) == 0);
    assert(tunes == before && state->lcn_freq_roll == 2 && opts->analog_demod == DSD_ANALOG_DEMOD_AM);
    assert(opts->analog_am_bandwidth_hz == 8000);

    /* An AM width edit while the blank row's tune is outstanding restages it at the new width. */
    state->lcn_freq_roll = 1;
    assert(dsd_engine_channel_scan_step(opts, state) == 0);
    assert(tuned_analog_kind == DSD_ANALOG_DEMOD_AM && tuned_am_width_hz == 8000);
    assert(dsd_scan_mode_set_configured_analog_width(opts, state, DSD_ANALOG_DEMOD_AM, 6000) == 1);
    before = tunes;
    dsd_trunk_tuning_request_publish(request, DSD_TRUNK_TUNE_RESULT_OK);
    assert(dsd_engine_channel_scan_pending(opts, state) == 1);
    assert(tunes == before && state->lcn_freq_roll == 1);
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    assert(dsd_engine_channel_scan_pending(opts, state) == 0);
    assert(tunes == before + 1 && tuned_analog_kind == DSD_ANALOG_DEMOD_AM && tuned_am_width_hz == 6000);
    assert(state->lcn_freq_roll == 2 && opts->analog_demod == DSD_ANALOG_DEMOD_AM
           && opts->analog_am_bandwidth_hz == 6000);

    dsd_engine_channel_scan_leave(opts, state);
    assert(opts->analog_demod == DSD_ANALOG_DEMOD_AM && opts->analog_am_bandwidth_hz == 6000);
    assert(opts->analog_nfm_bandwidth_hz == 16000);
    dsd_state_trunk_lcn_free(state);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    tunes = reset_count = 0;
}

/* A command acting for the row still on air while the next row's tune is outstanding asks the RTL front end for a
 * receive family live: the width command or a config apply republishing an nfm row's monitor, or a config apply
 * republishing a DMR row's symbol profile on the digital family. The front end takes it as the newer word on the family
 * and lands the staged retune with neither the family nor the symbol profile it carries, so the incoming row would
 * commit on the outgoing row's family: DMR decoded from the analog monitor, or an nfm row played from the digital
 * discriminator. The commit restages the row instead, and its retry lands the row's own family. A request made before
 * the row's tune was queued is older than its retune, which lands over it, and the row commits as staged. */
static void
test_row_restages_after_a_live_family_request(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    opts->scanner_mode = 1;
    opts->audio_in_type = AUDIO_IN_RTL;
    assert(dsd_apply_decode_mode_preset(DSDCFG_MODE_DMR, DSD_DECODE_PRESET_PROFILE_CLI, opts, state) == 0);
    state->samplesPerSymbol = 10;
    state->lcn_freq_count = 2;
    for (int row = 0; row < 2; row++) {
        *dsd_state_trunk_lcn_slot(state, row) = 150000000;
    }
    assert(dsd_channel_mode_set(state, 0, DSD_SCAN_MODE_NFM) == 0);
    assert(dsd_channel_mode_set(state, 1, DSD_SCAN_MODE_DMR) == 0);
    const dsd_rtl_stream_metrics_hooks hooks = {.output_rate_hz = output_rate};
    dsd_rtl_stream_metrics_hooks_set(&hooks);
    expected_nxdn = 0;
    g_family_requests = 0U;

    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    assert(dsd_engine_channel_scan_step(opts, state) == 1);
    assert(state->lcn_freq_roll == 1 && opts->analog_only == 1 && dsd_scan_mode_active(state) == DSD_SCAN_MODE_NFM);
    g_frontend_analog = 1;

    /* The DMR row's tune is outstanding when the width command changes the configured NFM width the nfm row on air
     * runs, and republishes that row's monitor at it. The retune carries the digital family off the monitor. */
    tune_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    assert(dsd_engine_channel_scan_step(opts, state) == 0);
    assert(tuned_analog_only == 0);
    assert(dsd_scan_mode_set_configured_nfm_bandwidth(opts, state, 12500) == 1);
    g_family_requests++;
    int before = tunes;
    dsd_trunk_tuning_request_publish(request, DSD_TRUNK_TUNE_RESULT_OK);
    assert(dsd_engine_channel_scan_pending(opts, state) == 1);
    assert(tunes == before && state->lcn_freq_roll == 1 && opts->analog_only == 1 && !opts->frame_dmr);
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    assert(dsd_engine_channel_scan_pending(opts, state) == 0);
    assert(tunes == before + 1 && tuned_analog_only == 0);
    assert(state->lcn_freq_roll == 2 && opts->frame_dmr && !opts->analog_only);
    g_frontend_analog = 0;

    /* The nfm row's tune is outstanding when a config apply republishes the DMR row's symbol profile, which asks for
     * the digital family. */
    tune_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    assert(dsd_engine_channel_scan_step(opts, state) == 0);
    assert(tuned_analog_only == 1 && tuned_nfm_width_hz == 12500);
    g_family_requests++;
    before = tunes;
    dsd_trunk_tuning_request_publish(request, DSD_TRUNK_TUNE_RESULT_OK);
    assert(dsd_engine_channel_scan_pending(opts, state) == 1);
    assert(tunes == before && state->lcn_freq_roll == 2 && opts->frame_dmr && !opts->analog_only);
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    assert(dsd_engine_channel_scan_pending(opts, state) == 0);
    assert(tunes == before + 1 && tuned_analog_only == 1);
    assert(state->lcn_freq_roll == 1 && opts->analog_only == 1 && dsd_scan_mode_active(state) == DSD_SCAN_MODE_NFM);
    g_frontend_analog = 1;

    /* A request made before the DMR row's tune was queued: the row commits as staged. */
    g_family_requests++;
    tune_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    assert(dsd_engine_channel_scan_step(opts, state) == 0);
    before = tunes;
    dsd_trunk_tuning_request_publish(request, DSD_TRUNK_TUNE_RESULT_OK);
    assert(dsd_engine_channel_scan_pending(opts, state) == 0);
    assert(tunes == before && state->lcn_freq_roll == 2 && opts->frame_dmr && !opts->analog_only);

    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    g_family_requests = 0U;
    g_frontend_analog = 0;
    dsd_engine_channel_scan_leave(opts, state);
    dsd_rtl_stream_metrics_hooks_set(NULL);
    dsd_state_trunk_lcn_free(state);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    tunes = reset_count = 0;
}

/* A typed digital row's retune prepared with the front end digital already carries no receive family. A live analog
 * request made while it is outstanding (issue #582) asks for the monitor, which the front end takes as newer than the
 * row's symbol profile, and lands that retune with its centre only, so the DMR row would commit on the analog monitor.
 * The commit restages the row instead, and its retry lands the row's own profile. So it does for a digital request,
 * whose symbol profile is another row's (issue #1195). */
static void
test_typed_row_restages_after_a_live_analog_request(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    opts->scanner_mode = 1;
    opts->audio_in_type = AUDIO_IN_RTL;
    assert(dsd_apply_decode_mode_preset(DSDCFG_MODE_ANALOG, DSD_DECODE_PRESET_PROFILE_CLI, opts, state) == 0);
    state->samplesPerSymbol = 10;
    state->lcn_freq_count = 2;
    for (int row = 0; row < 2; row++) {
        *dsd_state_trunk_lcn_slot(state, row) = 150000000;
    }
    assert(dsd_channel_mode_set(state, 0, DSD_SCAN_MODE_NFM) == 0);
    assert(dsd_channel_mode_set(state, 1, DSD_SCAN_MODE_DMR) == 0);
    const dsd_rtl_stream_metrics_hooks hooks = {.output_rate_hz = output_rate};
    dsd_rtl_stream_metrics_hooks_set(&hooks);
    expected_nxdn = 0;
    g_family_requests = 0U;
    g_familyless_supersedes = 0U;
    /* The typed row's retune attaches no family. */
    g_frontend_analog = 0;

    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    assert(dsd_engine_channel_scan_step(opts, state) == 1);
    assert(state->lcn_freq_roll == 1 && opts->analog_only == 1 && dsd_scan_mode_active(state) == DSD_SCAN_MODE_NFM);

    /* The DMR row's tune is outstanding when the width command republishes the nfm row's monitor. */
    tune_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    assert(dsd_engine_channel_scan_step(opts, state) == 0);
    assert(tuned_analog_only == 0);
    assert(dsd_scan_mode_set_configured_nfm_bandwidth(opts, state, 12500) == 1);
    g_family_requests++;
    g_familyless_supersedes++;
    int before = tunes;
    dsd_trunk_tuning_request_publish(request, DSD_TRUNK_TUNE_RESULT_OK);
    assert(dsd_engine_channel_scan_pending(opts, state) == 1);
    assert(tunes == before && state->lcn_freq_roll == 1 && opts->analog_only == 1 && !opts->frame_dmr);
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    assert(dsd_engine_channel_scan_pending(opts, state) == 0);
    assert(tunes == before + 1 && tuned_analog_only == 0);
    assert(state->lcn_freq_roll == 2 && opts->frame_dmr && !opts->analog_only);

    /* Back on the nfm row, then the DMR row's tune outstanding again, when a digital request is made: the row restages. */
    assert(dsd_engine_channel_scan_step(opts, state) == 1);
    assert(state->lcn_freq_roll == 1 && opts->analog_only == 1);
    tune_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    assert(dsd_engine_channel_scan_step(opts, state) == 0);
    g_family_requests++;
    before = tunes;
    dsd_trunk_tuning_request_publish(request, DSD_TRUNK_TUNE_RESULT_OK);
    assert(dsd_engine_channel_scan_pending(opts, state) == 1);
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    assert(dsd_engine_channel_scan_pending(opts, state) == 0);
    assert(tunes == before + 1 && state->lcn_freq_roll == 2 && opts->frame_dmr && !opts->analog_only);

    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    g_family_requests = 0U;
    g_familyless_supersedes = 0U;
    dsd_engine_channel_scan_leave(opts, state);
    assert(opts->analog_only == 1);
    dsd_rtl_stream_metrics_hooks_set(NULL);
    dsd_state_trunk_lcn_free(state);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    tunes = reset_count = 0;
}

/* Leaving the scan supersedes the family-less retunes outstanding on an RTL front end, before its own requests (issue
 * #582): a typed row's retune, which the controller can still land after the leave's requests were taken, would
 * otherwise put the row's symbol profile back over the configured decoder's, a digital one's as well, for good. */
static void
test_leave_supersedes_familyless_retunes(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    opts->scanner_mode = 1;
    opts->audio_in_type = AUDIO_IN_RTL;
    state->samplesPerSymbol = 10;
    const dsd_rtl_stream_metrics_hooks hooks = {.apply_demod_profile = record_digital_restore,
                                                .apply_analog_profile = record_analog_restore};
    dsd_rtl_stream_metrics_hooks_set(&hooks);
    static const dsdneoUserDecodeMode configured[2] = {DSDCFG_MODE_DMR, DSDCFG_MODE_ANALOG};
    for (size_t i = 0; i < sizeof configured / sizeof configured[0]; i++) {
        assert(dsd_apply_decode_mode_preset(configured[i], DSD_DECODE_PRESET_PROFILE_CLI, opts, state) == 0);
        reset_frontend_records();
        g_familyless_supersede_calls = 0;
        assert(dsd_scan_mode_enter(opts, state, DSD_SCAN_MODE_P25) == 0);
        (void)dsd_engine_channel_scan_leave(opts, state);
        assert(g_familyless_supersede_calls == 1);
        assert(digital_restore_calls + analog_restore_calls >= 1);
    }

    /* Not on another input, which has no RTL front end to ask. */
    opts->audio_in_type = AUDIO_IN_PULSE;
    g_familyless_supersede_calls = 0;
    assert(dsd_scan_mode_enter(opts, state, DSD_SCAN_MODE_P25) == 0);
    (void)dsd_engine_channel_scan_leave(opts, state);
    assert(g_familyless_supersede_calls == 0);

    g_familyless_supersedes = 0U;
    dsd_rtl_stream_metrics_hooks_set(NULL);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
}

/* A command that republishes the digital row on air while another digital row's tune is outstanding (issue #1195) is the
 * newer word on the symbol profile: the demod thread takes it after that tune landed, and would leave the NXDN48 row on
 * the DMR row's 4800 sym/s. The commit restages the row, whose fresh tune lands its own profile, and commits then. So it is between two P25 rows (@p p25), whose class has two rates. */
static void
test_digital_row_restages_after_the_row_left_was_republished(int p25) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    opts->scanner_mode = 1;
    opts->audio_in_type = AUDIO_IN_RTL;
    assert(dsd_apply_decode_mode_preset(DSDCFG_MODE_DMR, DSD_DECODE_PRESET_PROFILE_CLI, opts, state) == 0);
    state->samplesPerSymbol = 10;
    state->lcn_freq_count = 2;
    for (int row = 0; row < 2; row++) {
        *dsd_state_trunk_lcn_slot(state, row) = 150000000;
    }
    assert(dsd_channel_mode_set(state, 0, p25 ? DSD_SCAN_MODE_P25 : DSD_SCAN_MODE_DMR) == 0);
    assert(dsd_channel_mode_set(state, 1, p25 ? DSD_SCAN_MODE_P25 : DSD_SCAN_MODE_NXDN48) == 0);
    const dsd_rtl_stream_metrics_hooks hooks = {.output_rate_hz = output_rate};
    dsd_rtl_stream_metrics_hooks_set(&hooks);
    expected_nxdn = 0;
    g_family_requests = 0U;
    g_frontend_analog = 0;
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    assert(dsd_engine_channel_scan_step(opts, state) == 1 && opts->frame_dmr == !p25);

    expected_nxdn = !p25;
    tune_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    assert(dsd_engine_channel_scan_step(opts, state) == 0);
    g_family_requests++;
    const int before = tunes;
    dsd_trunk_tuning_request_publish(request, DSD_TRUNK_TUNE_RESULT_OK);
    assert(dsd_engine_channel_scan_pending(opts, state) == 1);
    assert(tunes == before && state->lcn_freq_roll == 1); /* not committed on the profile of the row left */
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    assert(dsd_engine_channel_scan_pending(opts, state) == 0);
    assert(tunes == before + 1 && state->lcn_freq_roll == 2 && !opts->frame_dmr
           && (p25 ? opts->frame_p25p1 : opts->frame_nxdn48));

    expected_nxdn = 0;
    g_family_requests = 0U;
    dsd_engine_channel_scan_leave(opts, state);
    dsd_rtl_stream_metrics_hooks_set(NULL);
    dsd_state_trunk_lcn_free(state);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    tunes = reset_count = 0;
}

/* The commit restages a row only for a change its staged tune carries. A live family request made while a digital row's
 * tune is outstanding on the digital family (a config apply republishing the DMR row on air) changes nothing for
 * another DMR row, since that retune attaches no family and the request asks for the profile it lands. A configured NFM width edit made
 * while an nfm row that sets its own width is being tuned, or while a typed digital row is on an analog session, leaves
 * the width that tune carries as it was. Each commits as staged, with no second tune to the same channel. */
static void
test_row_commits_when_nothing_its_tune_carries_changed(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    opts->scanner_mode = 1;
    opts->audio_in_type = AUDIO_IN_RTL;
    assert(dsd_apply_decode_mode_preset(DSDCFG_MODE_DMR, DSD_DECODE_PRESET_PROFILE_CLI, opts, state) == 0);
    opts->analog_nfm_bandwidth_hz = 20000;
    state->samplesPerSymbol = 10;
    state->lcn_freq_count = 3;
    for (int row = 0; row < 3; row++) {
        *dsd_state_trunk_lcn_slot(state, row) = 150000000;
    }
    assert(dsd_channel_mode_set(state, 0, DSD_SCAN_MODE_DMR) == 0);
    assert(dsd_channel_mode_set(state, 1, DSD_SCAN_MODE_DMR) == 0);
    assert(dsd_channel_mode_set(state, 2, DSD_SCAN_MODE_NFM) == 0);
    dsd_scan_row_profile* profile = (dsd_scan_row_profile*)calloc(1, sizeof(*profile));
    assert(profile);
    profile->values.present = DSD_SCAN_OPT_BANDWIDTH;
    profile->values.channel_bw_hz = 12500;
    assert(dsd_channel_profile_set(state, 2, profile) == 0);
    const dsd_rtl_stream_metrics_hooks hooks = {.output_rate_hz = output_rate};
    dsd_rtl_stream_metrics_hooks_set(&hooks);
    expected_nxdn = 0;
    g_family_requests = 0U;
    g_frontend_analog = 0;

    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    assert(dsd_engine_channel_scan_step(opts, state) == 1);
    assert(state->lcn_freq_roll == 1 && opts->frame_dmr && !opts->analog_only);

    /* The second DMR row's tune is outstanding when a config apply republishes the first on the digital family. */
    tune_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    assert(dsd_engine_channel_scan_step(opts, state) == 0);
    g_family_requests++;
    int before = tunes;
    dsd_trunk_tuning_request_publish(request, DSD_TRUNK_TUNE_RESULT_OK);
    assert(dsd_engine_channel_scan_pending(opts, state) == 0);
    assert(tunes == before && state->lcn_freq_roll == 2 && opts->frame_dmr);

    /* The nfm row's own 12.5 kHz tune is outstanding when the configured width is edited. */
    assert(dsd_engine_channel_scan_step(opts, state) == 0);
    assert(tuned_analog_only == 1 && tuned_nfm_width_hz == 12500);
    assert(dsd_scan_mode_set_configured_nfm_bandwidth(opts, state, 16000) == 1);
    before = tunes;
    dsd_trunk_tuning_request_publish(request, DSD_TRUNK_TUNE_RESULT_OK);
    assert(dsd_engine_channel_scan_pending(opts, state) == 0);
    assert(tunes == before && state->lcn_freq_roll == 3 && opts->analog_only == 1);
    assert(opts->analog_nfm_bandwidth_hz == 12500);
    dsd_engine_channel_scan_leave(opts, state);
    assert(!opts->analog_only && opts->analog_nfm_bandwidth_hz == 16000);

    /* An analog session: a typed DMR row leaves the monitor, so its tune carries no width either. */
    assert(dsd_apply_decode_mode_preset(DSDCFG_MODE_ANALOG, DSD_DECODE_PRESET_PROFILE_CLI, opts, state) == 0);
    g_frontend_analog = 1;
    state->lcn_freq_roll = 0;
    assert(dsd_engine_channel_scan_step(opts, state) == 0);
    assert(tuned_analog_only == 0);
    assert(dsd_scan_mode_set_configured_nfm_bandwidth(opts, state, 11250) == 1);
    before = tunes;
    dsd_trunk_tuning_request_publish(request, DSD_TRUNK_TUNE_RESULT_OK);
    assert(dsd_engine_channel_scan_pending(opts, state) == 0);
    assert(tunes == before && state->lcn_freq_roll == 1 && opts->frame_dmr && !opts->analog_only);

    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    g_family_requests = 0U;
    g_frontend_analog = 0;
    dsd_engine_channel_scan_leave(opts, state);
    assert(opts->analog_only == 1 && opts->analog_nfm_bandwidth_hz == 11250);
    dsd_rtl_stream_metrics_hooks_set(NULL);
    dsd_state_trunk_lcn_free(state);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    tunes = reset_count = 0;
}

/* Four rows on one frequency: nfm with a 20 kHz width and its own -50 dB squelch, nfm with its squelch off, DMR with a
 * squelch, and nfm on the configured squelch. */
static void
nfm_warning_rows_setup(dsd_opts* opts, dsd_state* state, int audio_in_type, double configured_sql_db) {
    opts->scanner_mode = 1;
    opts->audio_in_type = audio_in_type;
    opts->wav_sample_rate = 48000;
    opts->frame_dmr = 1;
    opts->rtl_squelch_level = dsd_squelch_level_from_sql(configured_sql_db);
    state->samplesPerSymbol = 10;
    state->lcn_freq_count = 4;
    for (int row = 0; row < 4; row++) {
        *dsd_state_trunk_lcn_slot(state, row) = 150000000;
    }
    assert(dsd_channel_mode_set(state, 0, DSD_SCAN_MODE_NFM) == 0);
    assert(dsd_channel_mode_set(state, 1, DSD_SCAN_MODE_NFM) == 0);
    assert(dsd_channel_mode_set(state, 2, DSD_SCAN_MODE_DMR) == 0);
    assert(dsd_channel_mode_set(state, 3, DSD_SCAN_MODE_NFM) == 0);
    (void)nfm_row_profile(state, 0, DSD_SCAN_OPT_BANDWIDTH | DSD_SCAN_OPT_SQUELCH, 20000, -50);
    (void)nfm_row_profile(state, 1, DSD_SCAN_OPT_SQUELCH, 0, 0);
    (void)nfm_row_profile(state, 2, DSD_SCAN_OPT_SQUELCH, 0, 0);
    g_analog_warnings = 0;
    g_squelch_warnings = 0;
    expected_nxdn = 0;
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
}

static void
nfm_warning_rows_visit(dsd_opts* opts, dsd_state* state, int visits) {
    for (int visit = 0; visit < visits; visit++) {
        (void)dsd_engine_channel_scan_step(opts, state);
    }
}

/* What the nfm rows owe the operator: once per row per map when the scan starts, a squelch that holds on noise; and
 * once per map and DSP rate, a width on an input with no demodulator for it or a width the running DSP rate cannot
 * filter. Digital rows and well-set nfm rows say nothing. */
static const char* g_nfm_warning_input_dev = "";
/* 1: the configured squelch is the auto squelch, 2 the noise squelch (its level stays configured_sql_db, for a switch
   back). */
static int g_nfm_warning_auto = 0;

static int
nfm_row_warnings(int audio_in_type, int dsp_rate_hz, double configured_sql_db) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    nfm_warning_rows_setup(opts, state, audio_in_type, configured_sql_db);
    if (g_nfm_warning_auto) {
        opts->rtl_squelch_mode = g_nfm_warning_auto == 2 ? DSD_SQUELCH_MODE_NOISE : DSD_SQUELCH_MODE_AUTO;
        opts->rtl_squelch_margin_db = DSD_SQUELCH_MARGIN_DEFAULT_DB;
    }
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", g_nfm_warning_input_dev);
    g_scan_dsp_rate_hz = dsp_rate_hz;
    nfm_warning_rows_visit(opts, state, 8);
    dsd_engine_channel_scan_leave(opts, state);
    g_scan_dsp_rate_hz = 0;
    dsd_state_trunk_lcn_free(state);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    tunes = reset_count = 0;
    return g_analog_warnings;
}

static void
test_nfm_row_warnings_once_per_row(void) {
    /* RTL input at a 48 kHz DSP rate with a -60 dB default: only row 2 (squelch off) holds on noise, and the text
       says what does move on from it: the visit cap or the operator, never -t, which its carrier keeps re-arming. */
    assert(nfm_row_warnings(AUDIO_IN_RTL, 48000, -60.0) == 1);
    assert(strstr(g_analog_warning_rows[0], "Scan channel 2 (150.000000 MHz): the analog channel's squelch is off"));
    assert(strstr(g_analog_warning_rows[0], "until --scan-max-visit-ms or a manual advance or avoid moves on"));
    assert(!strstr(g_analog_warning_rows[0], "-t "));
    /* The default is open as well (-110 dB, the unset level): row 4 inherits it. */
    assert(nfm_row_warnings(AUDIO_IN_RTL, 48000, -110.0) == 2);
    assert(strstr(g_analog_warning_rows[1], "Scan channel 4 "));
    /* A 16 kHz DSP rate cannot filter row 1's 20 kHz: named with the validator's text, after the squelch. */
    assert(nfm_row_warnings(AUDIO_IN_RTL, 16000, -60.0) == 2);
    assert(strstr(g_analog_warning_rows[1], "Scan channel 1 (150.000000 MHz): NFM bandwidth 20 kHz does not fit the "
                                            "16 kHz DSP rate"));
    assert(strstr(g_analog_warning_rows[1], "until then it is skipped at every visit"));
    /* The fix is the one the input allows (issue #525's wording): an RTL-SDR's DSP bandwidth is its rate, a SoapySDR or
       Airspy device's capture rate is stepped to the DSP bandwidth (issue #806; it only followed it before, and the fix
       was "raise the DSP bandwidth or narrow the NFM width"), and an I/Q replay's rate plan follows the DSP bandwidth
       as an RTL-SDR's does (issue #701), so the last two name the bandwidths that fit without calling them RTL's. */
    assert(strstr(g_analog_warning_rows[1], "set the RTL DSP bandwidth to 24, 48 or 72 kHz"));
    g_nfm_warning_input_dev = "soapy:driver=airspy";
    assert(nfm_row_warnings(AUDIO_IN_RTL, 16000, -60.0) == 2);
    assert(strstr(g_analog_warning_rows[1], "; set the DSP bandwidth to 24, 48 or 72 kHz"));
    assert(!strstr(g_analog_warning_rows[1], "RTL DSP bandwidth"));
    g_nfm_warning_input_dev = "airspy";
    assert(nfm_row_warnings(AUDIO_IN_RTL, 16000, -60.0) == 2);
    assert(strstr(g_analog_warning_rows[1], "; set the DSP bandwidth to 24, 48 or 72 kHz"));
    assert(!strstr(g_analog_warning_rows[1], "RTL DSP bandwidth"));
    g_nfm_warning_input_dev = "iqreplay:capture.iq.json";
    assert(nfm_row_warnings(AUDIO_IN_RTL, 16000, -60.0) == 2);
    assert(strstr(g_analog_warning_rows[1], "; set the DSP bandwidth to 24, 48 or 72 kHz"));
    assert(!strstr(g_analog_warning_rows[1], "RTL DSP bandwidth"));
    g_nfm_warning_input_dev = "";
    /* Audio input: the width has nothing to act on, while an nfm row's squelch still gates its monitor and
       carrier there, so only the digital row's squelch draws the #521 warning. */
    assert(nfm_row_warnings(AUDIO_IN_WAV, 0, -60.0) == 2);
    assert(strstr(g_analog_warning_rows[1], "Scan channel 1 (150.000000 MHz): --nfm-bandwidth-hz 20000 has no effect"));
    assert(g_squelch_warnings == 1 && strstr(g_squelch_warning_rows[0], "Scan channel 3 "));
    /* The auto squelch closes on noise on a radio input, whatever level it keeps beneath it (issue #518 follow-up):
       row 4 inherits it and is quiet even with the unset -110 dB level, and only row 2's own off warns. On audio
       input auto is off, so row 4 holds on noise there, and the warning names the auto squelch as a fix. */
    g_nfm_warning_auto = 1;
    assert(nfm_row_warnings(AUDIO_IN_RTL, 48000, -110.0) == 1);
    assert(strstr(g_analog_warning_rows[0], "Scan channel 2 "));
    assert(strstr(g_analog_warning_rows[0], "--squelch auto"));
    assert(nfm_row_warnings(AUDIO_IN_WAV, 0, -60.0) == 3);
    assert(strstr(g_analog_warning_rows[2], "Scan channel 4 ") || strstr(g_analog_warning_rows[1], "Scan channel 4 "));
    /* The noise squelch closes on noise on audio input's nfm rows too (issue #628): row 4 inherits it and is quiet
       there as on a radio input, and the warning names the noise squelch as a fix. */
    g_nfm_warning_auto = 2;
    assert(nfm_row_warnings(AUDIO_IN_RTL, 48000, -110.0) == 1);
    assert(nfm_row_warnings(AUDIO_IN_WAV, 0, -60.0) == 2);
    assert(strstr(g_analog_warning_rows[0], "Scan channel 2 ") || strstr(g_analog_warning_rows[1], "Scan channel 2 "));
    assert(!strstr(g_analog_warning_rows[0], "Scan channel 4 ")
           && !strstr(g_analog_warning_rows[1], "Scan channel 4 "));
    assert(strstr(g_analog_warning_rows[0], "--squelch noise") || strstr(g_analog_warning_rows[1], "--squelch noise"));
    g_nfm_warning_auto = 0;
}

/* The width checks follow the DSP rate a width must fit. An RTL stream that has published none yet leaves them to a
 * later row start rather than skip the width check for good, and a new rate names the widths again: a width that fit
 * the old rate may not fit the new one, and the scanner skips such a row quietly. The squelch does not depend on the
 * rate: it is named once, when the scan starts, whatever the rate does after. */
static void
test_nfm_row_warnings_follow_the_dsp_rate(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    nfm_warning_rows_setup(opts, state, AUDIO_IN_RTL, -60.0);
    g_scan_dsp_rate_hz = 0;
    nfm_warning_rows_visit(opts, state, 4);
    assert(g_analog_warnings == 1);
    assert(strstr(g_analog_warning_rows[0], "Scan channel 2 (150.000000 MHz): the analog channel's squelch is off"));
    assert(state->ui_msg[0] == '\0');
    /* The rate arrives: row 1's 20 kHz, once, in the log and on the status line every frontend shows. */
    g_scan_dsp_rate_hz = 16000;
    nfm_warning_rows_visit(opts, state, 8);
    assert(g_analog_warnings == 2);
    assert(strstr(g_analog_warning_rows[1], "Scan channel 1 (150.000000 MHz): NFM bandwidth 20 kHz does not fit the "
                                            "16 kHz DSP rate"));
    assert(strcmp(state->ui_msg, "Skipped at every visit: Scan channel 1 (150.000000 MHz): NFM 20 kHz does not fit the "
                                 "16 kHz DSP rate")
           == 0);
    assert(state->ui_msg_expire > 0);
    /* A 24 kHz rate fits the 20 kHz width, and the squelch is not named again. */
    state->ui_msg[0] = '\0';
    g_scan_dsp_rate_hz = 24000;
    nfm_warning_rows_visit(opts, state, 8);
    assert(g_analog_warnings == 2);
    assert(state->ui_msg[0] == '\0');
    /* Back to 16 kHz: the width is named again, the squelch still not. */
    g_scan_dsp_rate_hz = 16000;
    nfm_warning_rows_visit(opts, state, 8);
    assert(g_analog_warnings == 3);
    assert(strstr(g_analog_warning_rows[2], "Scan channel 1 (150.000000 MHz): NFM bandwidth 20 kHz"));
    dsd_engine_channel_scan_leave(opts, state);
    g_scan_dsp_rate_hz = 0;
    dsd_state_trunk_lcn_free(state);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    tunes = reset_count = 0;
}

/* Issue #697: the rows are checked once per list. A channel a site announces over the air
 * (dsd_state_set_trunk_chan_freq(), which the protocols' channel learning runs) moves the learned map, not the list, so
 * it names no row again and reposts no "Skipped at every visit" toast; a replaced list
 * (dsd_state_trunk_lcn_replace_begin(), which every list replacement runs) is checked afresh. */
static void
test_nfm_row_warnings_once_per_list_not_per_learned_channel(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    nfm_warning_rows_setup(opts, state, AUDIO_IN_RTL, -60.0);
    g_scan_dsp_rate_hz = 16000;
    nfm_warning_rows_visit(opts, state, 8);
    /* Row 2's open squelch and row 1's width, once each. */
    assert(g_analog_warnings == 2);
    assert(strstr(g_analog_warning_rows[0], "Scan channel 2 (150.000000 MHz): the analog channel's squelch is off"));
    assert(strstr(g_analog_warning_rows[1], "Scan channel 1 (150.000000 MHz): NFM bandwidth 20 kHz"));
    assert(strncmp(state->ui_msg, "Skipped at every visit: Scan channel 1 ", 39) == 0);
    state->ui_msg[0] = '\0';

    const uint64_t map_seq = state->trunk_chan_map_seq;
    const uint64_t list_rev = state->lcn_list_rev;
    dsd_state_set_trunk_chan_freq(state, 0x1005U, 851062500L);
    assert(state->trunk_chan_map_seq != map_seq && state->lcn_list_rev == list_rev);
    nfm_warning_rows_visit(opts, state, 8);
    assert(g_analog_warnings == 2);
    assert(state->ui_msg[0] == '\0');

    dsd_state_trunk_lcn_replace_begin(state);
    nfm_warning_rows_visit(opts, state, 1);
    assert(g_analog_warnings == 4);
    assert(strstr(g_analog_warning_rows[2], "Scan channel 2 (150.000000 MHz): the analog channel's squelch is off"));
    assert(strstr(g_analog_warning_rows[3], "Scan channel 1 (150.000000 MHz): NFM bandwidth 20 kHz"));
    assert(strncmp(state->ui_msg, "Skipped at every visit: Scan channel 1 ", 39) == 0);
    dsd_engine_channel_scan_leave(opts, state);
    g_scan_dsp_rate_hz = 0;
    dsd_state_trunk_lcn_free(state);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    tunes = reset_count = 0;
}

/* An nfm row that sets no width of its own runs the configured NFM width, which nothing holds to the DSP rate on a
 * digital session: a rate that cannot filter it skips those rows at every visit, so the scan start names them with
 * that width beside the rows whose own width does not fit, and a changed configured width names again only the rows
 * that run it. */
static void
test_nfm_row_warnings_for_the_configured_width(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    nfm_warning_rows_setup(opts, state, AUDIO_IN_RTL, -60.0);
    opts->analog_nfm_bandwidth_hz = 16000;
    g_scan_dsp_rate_hz = 16000;
    nfm_warning_rows_visit(opts, state, 8);
    /* Row 2's open squelch, row 1's own 20 kHz, and rows 2 and 4, which run the configured 16 kHz. */
    assert(g_analog_warnings == 4);
    assert(strstr(g_analog_warning_rows[1], "Scan channel 1 (150.000000 MHz): NFM bandwidth 20 kHz does not fit"));
    assert(strstr(g_analog_warning_rows[2], "Scan channel 2 (150.000000 MHz): it sets no NFM width of its own, and the "
                                            "configured NFM bandwidth 16 kHz does not fit the 16 kHz DSP rate"));
    assert(strstr(g_analog_warning_rows[2],
                  "set the RTL DSP bandwidth to 24, 48 or 72 kHz; until then it is skipped at "
                  "every visit"));
    assert(strstr(g_analog_warning_rows[3], "Scan channel 4 (150.000000 MHz): it sets no NFM width of its own"));
    assert(strcmp(state->ui_msg, "Skipped at every visit: Scan channel 1 (150.000000 MHz) and 2 more: NFM 20 kHz does "
                                 "not fit the 16 kHz DSP rate")
           == 0);
    /* A configured width the rate fits names nothing; one it does not names the two rows again, not row 1. The status
       line still counts row 1, whose own width still does not fit, so it stays a full count of the rows skipped. */
    assert(dsd_scan_mode_configured_view(state) != NULL);
    state->ui_msg[0] = '\0';
    (void)dsd_scan_mode_set_configured_nfm_bandwidth(opts, state, 12500);
    nfm_warning_rows_visit(opts, state, 8);
    assert(g_analog_warnings == 4);
    assert(strcmp(state->ui_msg, "Skipped at every visit: Scan channel 1 (150.000000 MHz): NFM 20 kHz does not fit the "
                                 "16 kHz DSP rate")
           == 0);
    state->ui_msg[0] = '\0';
    (void)dsd_scan_mode_set_configured_nfm_bandwidth(opts, state, 20000);
    nfm_warning_rows_visit(opts, state, 8);
    assert(g_analog_warnings == 6);
    assert(strstr(g_analog_warning_rows[4], "Scan channel 2 (150.000000 MHz): it sets no NFM width of its own, and the "
                                            "configured NFM bandwidth 20 kHz does not fit"));
    assert(strstr(g_analog_warning_rows[5], "Scan channel 4 "));
    assert(strcmp(state->ui_msg, "Skipped at every visit: Scan channel 1 (150.000000 MHz) and 2 more: NFM 20 kHz does "
                                 "not fit the 16 kHz DSP rate")
           == 0);
    /* The unset default runs at any rate (DSP-limited where it cannot filter), so it names nothing. */
    (void)dsd_scan_mode_set_configured_nfm_bandwidth(opts, state, 0);
    nfm_warning_rows_visit(opts, state, 8);
    assert(g_analog_warnings == 6);
    dsd_engine_channel_scan_leave(opts, state);
    g_scan_dsp_rate_hz = 0;
    dsd_state_trunk_lcn_free(state);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    tunes = reset_count = 0;
}

/* A placeholder row (frequency 0) is never tuned, so the scan start names nothing about it, neither its squelch nor
 * its width, and the status line does not count it, as a channel-map import's count leaves it out
 * (dsd_engine_channel_scan_refused_rows()). */
static void
test_nfm_placeholder_rows_owe_nothing(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    nfm_warning_rows_setup(opts, state, AUDIO_IN_RTL, -110.0);
    opts->analog_nfm_bandwidth_hz = 16000;
    *dsd_state_trunk_lcn_slot(state, 3) = 0;
    g_scan_dsp_rate_hz = 16000;
    nfm_warning_rows_visit(opts, state, 8);
    /* Row 2's open squelch, row 1's own 20 kHz and row 2's configured 16 kHz; row 4 inherits both the open squelch and
       the configured width, but is neither named nor counted. */
    assert(g_analog_warnings == 3);
    for (int i = 0; i < g_analog_warnings; i++) {
        assert(!strstr(g_analog_warning_rows[i], "Scan channel 4 "));
    }
    assert(strcmp(state->ui_msg, "Skipped at every visit: Scan channel 1 (150.000000 MHz) and 1 more: NFM 20 kHz does "
                                 "not fit the 16 kHz DSP rate")
           == 0);
    char brief[DSD_ANALOG_ERROR_TEXT_MAX];
    int first_row = -1;
    assert(dsd_engine_channel_scan_refused_rows(opts, state, 16000, &first_row, brief, sizeof brief) == 2);
    assert(first_row == 0 && strcmp(brief, "NFM 20 kHz does not fit the 16 kHz DSP rate") == 0);
    dsd_engine_channel_scan_leave(opts, state);
    g_scan_dsp_rate_hz = 0;
    dsd_state_trunk_lcn_free(state);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    tunes = reset_count = 0;
}

/* DSD_NEO_CHANNEL_LPF=0 turns off the channel filter every explicit width needs, and the front end refuses such a
 * width at any rate, so a row with its own width is skipped at every visit even where the rate fits it: the scan start
 * names it once with that reason, in the log and on the status line, as it names a width the rate cannot fit. A row
 * on the unset default width still runs, and names nothing. */
static void
test_nfm_row_warnings_under_the_channel_lpf_override(void) {
    (void)dsd_test_setenv("DSD_NEO_CHANNEL_LPF", "0", 1);
    dsd_neo_config_init();
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    nfm_warning_rows_setup(opts, state, AUDIO_IN_RTL, -60.0);
    g_scan_dsp_rate_hz = 48000;
    nfm_warning_rows_visit(opts, state, 8);
    /* Row 2's open squelch, then row 1's 20 kHz, which the 48 kHz rate fits. */
    assert(g_analog_warnings == 2);
    assert(strstr(g_analog_warning_rows[1], "Scan channel 1 (150.000000 MHz): NFM bandwidth 20 kHz needs the channel "
                                            "filter, but DSD_NEO_CHANNEL_LPF=0 turns it off"));
    assert(strstr(g_analog_warning_rows[1], "until then it is skipped at every visit"));
    assert(strcmp(state->ui_msg, "Skipped at every visit: Scan channel 1 (150.000000 MHz): NFM 20 kHz needs the "
                                 "filter DSD_NEO_CHANNEL_LPF=0 turns off")
           == 0);
    /* Said once: more rotations at the same rate name nothing more. */
    nfm_warning_rows_visit(opts, state, 8);
    assert(g_analog_warnings == 2);
    dsd_engine_channel_scan_leave(opts, state);
    g_scan_dsp_rate_hz = 0;
    dsd_state_trunk_lcn_free(state);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    tunes = reset_count = 0;
    (void)dsd_test_unsetenv("DSD_NEO_CHANNEL_LPF");
    dsd_neo_config_init();
}

/* --- Issue #526: am rows --- */

/* A map mixing am, nfm and digital rows moves between the demodulators and the families at every commit: digital ->
 * AM -> NFM -> AM -> digital. Each analog row tunes with its own demodulator and its width in force -- its own, else
 * the configured one of its kind -- the width a rigctl leg would take from the row being tuned is that row's own, the
 * other kind's width and the configured view are never touched, each commit opens the sink its row plays through, and
 * the digital row and the leave put the configured decoder and both configured widths back. */
static void
test_am_rows_switch_demodulator_width_and_sink(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    opts->scanner_mode = 1;
    opts->audio_in_type = AUDIO_IN_WAV;
    opts->wav_sample_rate = 48000;
    assert(dsd_apply_decode_mode_preset(DSDCFG_MODE_DMR, DSD_DECODE_PRESET_PROFILE_CLI, opts, state) == 0);
    opts->analog_nfm_bandwidth_hz = 20000;
    opts->analog_am_bandwidth_hz = 10000;
    opts->rtl_squelch_level = dsd_squelch_level_from_sql(-60.0);
    state->samplesPerSymbol = 10;
    state->lcn_freq_count = 5;
    for (int row = 0; row < 5; row++) {
        *dsd_state_trunk_lcn_slot(state, row) = 150000000;
    }
    const dsd_scan_mode modes[] = {DSD_SCAN_MODE_DMR, DSD_SCAN_MODE_AM, DSD_SCAN_MODE_NFM, DSD_SCAN_MODE_AM,
                                   DSD_SCAN_MODE_DMR};
    for (int row = 0; row < 5; row++) {
        assert(dsd_channel_mode_set(state, (size_t)row, modes[row]) == 0);
    }
    nfm_row_profile(state, 1, DSD_SCAN_OPT_BANDWIDTH, 8333, 0)->values.channel_bw_kind = DSD_ANALOG_DEMOD_AM;
    (void)nfm_row_profile(state, 2, DSD_SCAN_OPT_BANDWIDTH, 12500, 0);
    expected_nxdn = 0;
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    g_ensure_analog_calls = g_ensure_digital_calls = 0;

    assert(dsd_engine_channel_scan_step(opts, state) == 1);
    assert(state->lcn_freq_roll == 1 && opts->frame_dmr && !opts->analog_only && tuned_analog_only == 0);
    assert(tuned_row_width_hz == 0 && g_ensure_digital_calls == 1);

    /* Digital -> AM with the row's own 8.333 kHz. */
    assert(dsd_engine_channel_scan_step(opts, state) == 1);
    assert(tuned_analog_only == 1 && tuned_analog_kind == DSD_ANALOG_DEMOD_AM && tuned_am_width_hz == 8333);
    assert(tuned_nfm_width_hz == 20000 && tuned_row_width_hz == 8333);
    assert(state->lcn_freq_roll == 2 && opts->analog_only == 1 && opts->monitor_input_audio == 1 && !opts->frame_dmr);
    assert(opts->analog_demod == DSD_ANALOG_DEMOD_AM && opts->analog_am_bandwidth_hz == 8333);
    assert(opts->analog_nfm_bandwidth_hz == 20000 && dsd_scan_mode_active(state) == DSD_SCAN_MODE_AM);
    assert(dsd_scan_mode_configured_view(state)->analog_am_bandwidth_hz == 10000);
    assert(dsd_scan_mode_configured_view(state)->analog_only == 0);
    assert(g_ensure_analog_calls == 1);

    /* AM -> NFM with its own 12.5 kHz: the FM discriminator, and the AM width back at the configured one. */
    assert(dsd_engine_channel_scan_step(opts, state) == 1);
    assert(tuned_analog_only == 1 && tuned_analog_kind == DSD_ANALOG_DEMOD_FM && tuned_nfm_width_hz == 12500);
    assert(tuned_am_width_hz == 10000 && tuned_row_width_hz == 12500);
    assert(opts->analog_demod == DSD_ANALOG_DEMOD_FM && opts->analog_nfm_bandwidth_hz == 12500);
    assert(opts->analog_am_bandwidth_hz == 10000 && dsd_scan_mode_active(state) == DSD_SCAN_MODE_NFM);
    assert(g_ensure_analog_calls == 2);

    /* NFM -> AM without a width of its own: the configured AM width, and the NFM width back at the configured one. */
    assert(dsd_engine_channel_scan_step(opts, state) == 1);
    assert(tuned_analog_kind == DSD_ANALOG_DEMOD_AM && tuned_am_width_hz == 10000 && tuned_nfm_width_hz == 20000);
    assert(tuned_row_width_hz == 0);
    assert(opts->analog_demod == DSD_ANALOG_DEMOD_AM && opts->analog_am_bandwidth_hz == 10000);
    assert(opts->analog_nfm_bandwidth_hz == 20000 && g_ensure_analog_calls == 3);

    /* AM -> digital: the digital decoder, the FM demodulator field and both configured widths. */
    assert(dsd_engine_channel_scan_step(opts, state) == 1);
    assert(tuned_analog_only == 0 && tuned_am_width_hz == 10000 && tuned_nfm_width_hz == 20000);
    assert(state->lcn_freq_roll == 5 && opts->frame_dmr && !opts->analog_only && !opts->monitor_input_audio);
    assert(opts->analog_demod == DSD_ANALOG_DEMOD_FM && g_ensure_digital_calls == 2);

    /* Leaving while an am row is on air puts the configured session back, and then asks a rigctl peer for what that
       session runs (the peer may still demodulate the am row's AM): the digital session, no row options. */
    state->lcn_freq_roll = 1;
    assert(dsd_engine_channel_scan_step(opts, state) == 1);
    assert(opts->analog_demod == DSD_ANALOG_DEMOD_AM && opts->analog_am_bandwidth_hz == 8333);
    g_rigctl_restores = 0;
    dsd_engine_channel_scan_leave(opts, state);
    assert(!opts->analog_only && opts->frame_dmr && opts->analog_demod == DSD_ANALOG_DEMOD_FM);
    assert(opts->analog_am_bandwidth_hz == 10000 && opts->analog_nfm_bandwidth_hz == 20000);
    assert(dsd_engine_scan_tuning_row_options(opts, state) == NULL);
    assert(g_rigctl_restores == 1 && g_rigctl_restore_analog_only == 0);
    assert(g_rigctl_restore_demod == DSD_ANALOG_DEMOD_FM && g_rigctl_restore_row_options == 0);
    /* A leave with no scan to leave asks the peer for nothing. */
    dsd_engine_channel_scan_leave(opts, state);
    assert(g_rigctl_restores == 1);
    dsd_state_trunk_lcn_free(state);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    tunes = reset_count = 0;
}

/* The AM widths are held to the DSP rate as the NFM ones are: an am row's own width the rate cannot filter is named
 * once with the AM validator's text, an am row without one is named with the configured AM width it runs, and a
 * change of the configured AM width names again only the am rows that run it -- a change of the NFM width names none
 * of them. The AM default always runs its channel filter, so a rate too low for it is named as well. */
static void
test_am_row_warnings_for_its_widths(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    nfm_warning_rows_setup(opts, state, AUDIO_IN_RTL, -60.0);
    /* Row 1 (am, its own 20 kHz, -50 dB) and row 4 (am, the configured width); row 2 keeps its nfm class. */
    assert(dsd_channel_mode_set(state, 0, DSD_SCAN_MODE_AM) == 0);
    assert(dsd_channel_mode_set(state, 3, DSD_SCAN_MODE_AM) == 0);
    dsd_scan_row_profile* own = (dsd_scan_row_profile*)dsd_channel_profile_get(state, 0);
    assert(own);
    own->values.channel_bw_kind = DSD_ANALOG_DEMOD_AM;
    opts->analog_am_bandwidth_hz = 16000;
    g_scan_dsp_rate_hz = 16000;
    nfm_warning_rows_visit(opts, state, 8);
    /* Row 2's open squelch, row 1's own AM 20 kHz, row 4's configured AM 16 kHz; row 2 runs the unset NFM default. */
    assert(g_analog_warnings == 3);
    assert(strstr(g_analog_warning_rows[1], "Scan channel 1 (150.000000 MHz): AM bandwidth 20 kHz does not fit the "
                                            "16 kHz DSP rate"));
    assert(strstr(g_analog_warning_rows[2], "Scan channel 4 (150.000000 MHz): it sets no AM width of its own, and the "
                                            "configured AM bandwidth 16 kHz does not fit the 16 kHz DSP rate"));
    assert(strcmp(state->ui_msg, "Skipped at every visit: Scan channel 1 (150.000000 MHz) and 1 more: AM 20 kHz does "
                                 "not fit the 16 kHz DSP rate")
           == 0);
    /* A configured NFM width the rate cannot filter names row 2, which runs it, and none of the am rows. */
    (void)dsd_scan_mode_set_configured_nfm_bandwidth(opts, state, 20000);
    nfm_warning_rows_visit(opts, state, 8);
    assert(g_analog_warnings == 4);
    assert(strstr(g_analog_warning_rows[3], "Scan channel 2 (150.000000 MHz): it sets no NFM width of its own"));
    /* A configured AM width the rate fits names nothing; one it does not names row 4 again, not row 1. */
    (void)dsd_scan_mode_set_configured_analog_width(opts, state, DSD_ANALOG_DEMOD_AM, 10000);
    nfm_warning_rows_visit(opts, state, 8);
    assert(g_analog_warnings == 4);
    (void)dsd_scan_mode_set_configured_analog_width(opts, state, DSD_ANALOG_DEMOD_AM, 18000);
    nfm_warning_rows_visit(opts, state, 8);
    assert(g_analog_warnings == 5);
    assert(strstr(g_analog_warning_rows[4], "Scan channel 4 (150.000000 MHz): it sets no AM width of its own, and the "
                                            "configured AM bandwidth 18 kHz does not fit"));
    int first_row = -1;
    char brief[DSD_ANALOG_ERROR_TEXT_MAX];
    assert(dsd_engine_channel_scan_refused_rows(opts, state, 16000, &first_row, brief, sizeof brief) == 3);
    assert(first_row == 0 && strcmp(brief, "AM 20 kHz does not fit the 16 kHz DSP rate") == 0);
    /* The unset AM default (6 kHz) runs its channel filter too, unlike the unset NFM default: a rate that cannot filter
       it skips the am row without a width of its own. */
    (void)dsd_scan_mode_set_configured_analog_width(opts, state, DSD_ANALOG_DEMOD_AM, 0);
    (void)dsd_scan_mode_set_configured_nfm_bandwidth(opts, state, 0);
    assert(dsd_engine_channel_scan_refused_rows(opts, state, 16000, &first_row, brief, sizeof brief) == 1);
    assert(dsd_engine_channel_scan_refused_rows(opts, state, 6000, &first_row, brief, sizeof brief) == 2);
    assert(first_row == 0 && strcmp(brief, "AM 20 kHz does not fit the 6 kHz DSP rate") == 0);
    dsd_engine_channel_scan_leave(opts, state);
    g_scan_dsp_rate_hz = 0;
    dsd_state_trunk_lcn_free(state);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    tunes = reset_count = 0;
}

/* On audio input a row's own width filters nothing: with no rigctl peer to take it as a passband it is named once, as
 * the option of its kind (--nfm-bandwidth-hz), and with a rigctl peer, which demodulates and is asked for it
 * (trunk_tuning.c), it is no warning. An am row there has nothing to demodulate it as AM without a rigctl peer, so it is
 * named once, with or without a width of its own, as skipped at every visit, and reaches the status line (issue #526);
 * with a rigctl peer, which is asked for AM, it is no warning either. The squelch warnings are the same either way. */
static void
test_row_widths_on_audio_input(void) {
    for (int rigctl = 0; rigctl <= 1; rigctl++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
        assert(opts && state);
        nfm_warning_rows_setup(opts, state, AUDIO_IN_WAV, -60.0);
        opts->use_rigctl = rigctl;
        /* Row 3: am with no options (the configured squelch); row 4: am with its own 8.333 kHz. */
        assert(dsd_channel_mode_set(state, 2, DSD_SCAN_MODE_AM) == 0);
        dsd_scan_row_profile* bare = (dsd_scan_row_profile*)dsd_channel_profile_get(state, 2);
        assert(bare);
        bare->values.present = 0U;
        assert(dsd_channel_mode_set(state, 3, DSD_SCAN_MODE_AM) == 0);
        nfm_row_profile(state, 3, DSD_SCAN_OPT_BANDWIDTH, 8333, 0)->values.channel_bw_kind = DSD_ANALOG_DEMOD_AM;
        nfm_warning_rows_visit(opts, state, 8);
        int nfm_width = 0;
        int am_width = 0;
        int am_unreceivable = 0;
        int squelch = 0;
        for (int i = 0; i < g_analog_warnings && i < 8; i++) {
            nfm_width += strstr(g_analog_warning_rows[i], "Scan channel 1 (150.000000 MHz): --nfm-bandwidth-hz 20000 "
                                                          "has no effect on audio input")
                         != NULL;
            am_width += strstr(g_analog_warning_rows[i], "--am-bandwidth-hz") != NULL;
            for (int row = 3; row <= 4; row++) {
                char head[192];
                DSD_SNPRINTF(
                    head, sizeof head,
                    "Scan channel %d (150.000000 MHz): AM rows need an input DSD-neo demodulates (rtl, rtltcp, "
                    "soapy, airspy) or a rigctl peer",
                    row);
                am_unreceivable += strstr(g_analog_warning_rows[i], head) != NULL
                                   && strstr(g_analog_warning_rows[i], "skipped at every visit") != NULL;
            }
            squelch += strstr(g_analog_warning_rows[i], "Scan channel 2 (150.000000 MHz): the analog channel's squelch "
                                                        "is off")
                       != NULL;
        }
        assert(g_analog_warnings == (rigctl ? 1 : 4));
        assert(nfm_width == !rigctl && am_width == 0 && am_unreceivable == (rigctl ? 0 : 2) && squelch == 1);
        assert(!rigctl || !strstr(g_analog_warning_rows[0], "bandwidth-hz"));
        if (rigctl) {
            assert(state->ui_msg[0] == '\0');
        } else {
            assert(strcmp(state->ui_msg, "Skipped at every visit: Scan channel 3 (150.000000 MHz) and 1 more: AM needs "
                                         "an I/Q input or a rigctl peer")
                   == 0);
        }
        dsd_engine_channel_scan_leave(opts, state);
        dsd_state_trunk_lcn_free(state);
        dsd_state_ext_free_all(state);
        free(state);
        free(opts);
        tunes = reset_count = 0;
    }
}

/* Issue #834: the stream output generation a typed row's tune request reads, before the tune is issued. */
static uint32_t
quiet_stream_generation(void) {
    return 41U;
}

/* Issue #518: session edits of a typed -Y row's own settings ("this channel"). The committed row runs an edit at once
 * (its squelch reaches the demod, its width is for the caller to publish), a row off air keeps it for its next visit,
 * a tune staged before an edit restages, refusals change nothing, and the edits and the published row go when the
 * scanner leaves, so the next scan runs the list again under a new session. */
static void
test_row_session_edits(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    opts->scanner_mode = 1;
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->wav_sample_rate = 48000;
    assert(dsd_apply_decode_mode_preset(DSDCFG_MODE_DMR, DSD_DECODE_PRESET_PROFILE_CLI, opts, state) == 0);
    opts->analog_nfm_bandwidth_hz = 20000;
    opts->rtl_squelch_level = dsd_squelch_level_from_sql(-80.0);
    state->samplesPerSymbol = 10;
    state->lcn_freq_count = 3;
    for (int row = 0; row < 3; row++) {
        *dsd_state_trunk_lcn_slot(state, row) = 150000000;
    }
    assert(dsd_channel_mode_set(state, 0, DSD_SCAN_MODE_NFM) == 0);
    assert(dsd_channel_mode_set(state, 1, DSD_SCAN_MODE_DMR) == 0);
    assert(dsd_channel_mode_set(state, 2, DSD_SCAN_MODE_NFM) == 0);
    (void)nfm_row_profile(state, 0, DSD_SCAN_OPT_BANDWIDTH | DSD_SCAN_OPT_SQUELCH, 12500, -60);
    const dsd_rtl_stream_metrics_hooks hooks = {.output_rate_hz = output_rate,
                                                .set_channel_squelch = record_squelch_push,
                                                .stream_generation = quiet_stream_generation};
    dsd_rtl_stream_metrics_hooks_set(&hooks);
    g_squelch_pushes = 0;
    g_scan_dsp_rate_hz = 0;
    expected_nxdn = 0;
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;

    assert(dsd_engine_channel_scan_step(opts, state) == 1);
    assert(state->lcn_freq_roll == 1 && tuned_nfm_width_hz == 12500 && g_squelch_pushes == 1);
    /* Issue #834: the landing names the visit: the row's tune request, the output generation read before the tune was
       issued, a fresh epoch. */
    const dsd_engine_scan_landing* landing = dsd_engine_scan_landing_get(state);
    assert(landing && landing->index == 0 && landing->tune_request == request && request != 0U
           && landing->generation_before_tune == 41U && landing->epoch != 0U);
    assert(state->scan_row_scanner == (uint8_t)DSD_SCAN_ROW_SCANNER_CHANNEL_SCAN && state->scan_row_index == 0);
    assert(state->scan_row_session != 0U && state->scan_row_edited == 0U);
    assert(state->scan_row_editable
           == (uint16_t)(DSD_SCAN_ROW_FIELD_SQUELCH | DSD_SCAN_ROW_FIELD_WIDTH | DSD_SCAN_ROW_FIELD_TONE
                         | DSD_SCAN_ROW_FIELD_NAMES));
    assert(state->scan_row_listed == (uint8_t)(DSD_SCAN_ROW_FIELD_SQUELCH | DSD_SCAN_ROW_FIELD_WIDTH));
    const uint32_t session = state->scan_row_session;

    dsd_scan_row_edit_value value;
    DSD_MEMSET(&value, 0, sizeof value);
    dsd_scan_row_edit_result result;
    value.squelch_db = -45;
    assert(dsd_engine_channel_scan_edit_row(opts, state, session, 0, DSD_SCAN_ROW_FIELD_SQUELCH, DSD_SCAN_ROW_EDIT_SET,
                                            &value, &result)
           == DSD_SCAN_ROW_EDIT_APPLIED);
    assert(g_squelch_pushes == 2 && squelch_level_is(g_squelch_pushed, -45.0) && !result.publish_width);
    assert(state->scan_row_edited == (uint8_t)DSD_SCAN_ROW_FIELD_SQUELCH);
    value.width_hz = 16000;
    assert(dsd_engine_channel_scan_edit_row(opts, state, session, 0, DSD_SCAN_ROW_FIELD_WIDTH, DSD_SCAN_ROW_EDIT_SET,
                                            &value, &result)
           == DSD_SCAN_ROW_EDIT_APPLIED);
    assert(result.publish_width && opts->analog_nfm_bandwidth_hz == 16000 && g_squelch_pushes == 2);
    /* A rigctl request for the row on air reads its edited width (dsd_rigctl_passband_of()). */
    const dsd_scan_option_values* tuning = dsd_engine_scan_tuning_row_options(opts, state);
    assert(tuning && (tuning->present & DSD_SCAN_OPT_BANDWIDTH) && tuning->channel_bw_hz == 16000);
    assert((result.previous.set & DSD_SCAN_ROW_FIELD_SQUELCH) && !(result.previous.set & DSD_SCAN_ROW_FIELD_WIDTH));

    /* Off air: stored, and run on the row's visit. The edit moves the counter a scan quiet check snapshots (#834). */
    value.width_hz = 11250;
    const uint32_t edits_epoch = dsd_engine_channel_scan_quiet_edits_epoch(state);
    assert(dsd_engine_channel_scan_edit_row(opts, state, session, 2, DSD_SCAN_ROW_FIELD_WIDTH, DSD_SCAN_ROW_EDIT_SET,
                                            &value, &result)
           == DSD_SCAN_ROW_EDIT_STORED);
    assert(dsd_engine_channel_scan_quiet_edits_epoch(state) != edits_epoch);
    assert(opts->analog_nfm_bandwidth_hz == 16000);
    assert(dsd_engine_channel_scan_step(opts, state) == 1);
    assert(state->lcn_freq_roll == 2 && opts->frame_dmr && state->scan_row_index == 1 && state->scan_row_edited == 0U);
    assert(dsd_engine_channel_scan_step(opts, state) == 1);
    assert(state->lcn_freq_roll == 3 && tuned_nfm_width_hz == 11250 && opts->analog_nfm_bandwidth_hz == 11250);
    assert(state->scan_row_edited == (uint8_t)DSD_SCAN_ROW_FIELD_WIDTH && state->scan_row_listed == 0U);

    /* A tune staged before an edit to its row restages and lands the edit. */
    tune_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    assert(dsd_engine_channel_scan_step(opts, state) == 0);
    assert(tuned_nfm_width_hz == 16000);
    assert(dsd_engine_channel_scan_edit_row(opts, state, session, 0, DSD_SCAN_ROW_FIELD_WIDTH,
                                            DSD_SCAN_ROW_EDIT_INHERIT, NULL, &result)
           == DSD_SCAN_ROW_EDIT_STORED);
    int before = tunes;
    dsd_trunk_tuning_request_publish(request, DSD_TRUNK_TUNE_RESULT_OK);
    assert(dsd_engine_channel_scan_pending(opts, state) == 1);
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    assert(dsd_engine_channel_scan_pending(opts, state) == 0);
    assert(tunes == before + 1 && tuned_nfm_width_hz == 20000 && opts->analog_nfm_bandwidth_hz == 20000);
    assert(state->lcn_freq_roll == 1 && squelch_level_is(opts->rtl_squelch_level, -45.0));
    assert(state->scan_row_edited == (uint8_t)(DSD_SCAN_ROW_FIELD_SQUELCH | DSD_SCAN_ROW_FIELD_WIDTH));

    /* The default's own width as the row's: the decoder's width stays, but a rigctl peer is asked for the row's
       passband rather than -B, so there is still a request to make; and back to the default again. */
    value.width_hz = 20000;
    assert(dsd_engine_channel_scan_edit_row(opts, state, session, 0, DSD_SCAN_ROW_FIELD_WIDTH, DSD_SCAN_ROW_EDIT_SET,
                                            &value, &result)
           == DSD_SCAN_ROW_EDIT_APPLIED);
    assert(result.publish_width && opts->analog_nfm_bandwidth_hz == 20000);
    assert(dsd_engine_channel_scan_edit_row(opts, state, session, 0, DSD_SCAN_ROW_FIELD_WIDTH,
                                            DSD_SCAN_ROW_EDIT_INHERIT, NULL, &result)
           == DSD_SCAN_ROW_EDIT_APPLIED);
    assert(result.publish_width && opts->analog_nfm_bandwidth_hz == 20000);

    /* Refusals. */
    assert(dsd_engine_channel_scan_edit_row(opts, state, session, 1, DSD_SCAN_ROW_FIELD_WIDTH, DSD_SCAN_ROW_EDIT_SET,
                                            &value, &result)
           == DSD_SCAN_ROW_EDIT_REFUSED);
    assert(dsd_engine_channel_scan_edit_row(opts, state, session, 0, DSD_SCAN_ROW_FIELD_GAIN, DSD_SCAN_ROW_EDIT_SET,
                                            &value, &result)
           == DSD_SCAN_ROW_EDIT_REFUSED);
    g_scan_dsp_rate_hz = 24000;
    value.width_hz = 25000;
    assert(dsd_engine_channel_scan_edit_row(opts, state, session, 0, DSD_SCAN_ROW_FIELD_WIDTH, DSD_SCAN_ROW_EDIT_SET,
                                            &value, &result)
           == DSD_SCAN_ROW_EDIT_REFUSED);
    assert(result.err[0] != '\0' && opts->analog_nfm_bandwidth_hz == 20000);
    g_scan_dsp_rate_hz = 0;
    value.squelch_db = -50;
    assert(dsd_engine_channel_scan_edit_row(opts, state, session + 1U, 0, DSD_SCAN_ROW_FIELD_SQUELCH,
                                            DSD_SCAN_ROW_EDIT_SET, &value, NULL)
           == DSD_SCAN_ROW_EDIT_STALE);
    assert(dsd_engine_channel_scan_edit_row(opts, state, session, 3, DSD_SCAN_ROW_FIELD_SQUELCH, DSD_SCAN_ROW_EDIT_SET,
                                            &value, NULL)
           == DSD_SCAN_ROW_EDIT_STALE);

    /* The restore puts the field it names back (here: the squelch edit), and keeps an edit of another field made since
       (the width). */
    assert(dsd_engine_channel_scan_edit_row(opts, state, session, 0, DSD_SCAN_ROW_FIELD_SQUELCH,
                                            DSD_SCAN_ROW_EDIT_RESET, NULL, &result)
           == DSD_SCAN_ROW_EDIT_APPLIED);
    assert(squelch_level_is(opts->rtl_squelch_level, -60.0));
    const dsd_scan_row_edit squelch_back = result.previous;
    value.width_hz = 16000;
    assert(dsd_engine_channel_scan_edit_row(opts, state, session, 0, DSD_SCAN_ROW_FIELD_WIDTH, DSD_SCAN_ROW_EDIT_SET,
                                            &value, &result)
           == DSD_SCAN_ROW_EDIT_APPLIED);
    assert(dsd_engine_channel_scan_restore_row_edit(opts, state, session, 0, DSD_SCAN_ROW_FIELD_SQUELCH, &squelch_back,
                                                    &result)
           == DSD_SCAN_ROW_EDIT_APPLIED);
    assert(squelch_level_is(opts->rtl_squelch_level, -45.0) && opts->analog_nfm_bandwidth_hz == 16000);

    /* Leave: everything goes with the scan. */
    dsd_engine_channel_scan_leave(opts, state);
    assert(state->scan_row_scanner == (uint8_t)DSD_SCAN_ROW_SCANNER_NONE && state->scan_row_session == 0U);
    assert(dsd_engine_channel_scan_edit_row(opts, state, session, 0, DSD_SCAN_ROW_FIELD_SQUELCH, DSD_SCAN_ROW_EDIT_SET,
                                            &value, NULL)
           == DSD_SCAN_ROW_EDIT_STALE);
    state->lcn_freq_roll = 0;
    assert(dsd_engine_channel_scan_step(opts, state) == 1);
    assert(state->lcn_freq_roll == 1 && tuned_nfm_width_hz == 12500
           && squelch_level_is(opts->rtl_squelch_level, -60.0));
    assert(state->scan_row_session != session && state->scan_row_edited == 0U);
    opts->scanner_mode = 0;
    assert(dsd_engine_channel_scan_edit_row(opts, state, state->scan_row_session, 0, DSD_SCAN_ROW_FIELD_SQUELCH,
                                            DSD_SCAN_ROW_EDIT_SET, &value, NULL)
           == DSD_SCAN_ROW_EDIT_UNAVAILABLE);
    opts->scanner_mode = 1;

    dsd_engine_channel_scan_leave(opts, state);
    dsd_rtl_stream_metrics_hooks_set(NULL);
    dsd_state_trunk_lcn_free(state);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    tunes = reset_count = 0;
}

/* No timed-out manual tune, trunk-scan retune or signal-search tune is ever outstanding here (issue #899): the -Y
   scan's own requests and the receive requests are the only ones the gate waits for. */
int
dsd_engine_manual_tune_awaited(void) {
    return 0;
}

int
dsd_engine_trunk_scan_retune_pending(const dsd_state* state) {
    (void)state;
    return 0;
}

int
dsd_engine_signal_search_tune_pending(const dsd_state* state) {
    (void)state;
    return 0;
}

/* No walk off the scan is ever noted here, so a start takes nothing over (issue #644). */
int
dsd_engine_manual_tune_operator_walk_noted(void) {
    return 0;
}

int
dsd_engine_manual_tune_adopt_walk(const dsd_state* state) {
    (void)state;
    return 0;
}

/* The typed-frequency match (scan_entry.c, issue #644) built in: no manual tune is ever noted here, and no trunk scan
   runs. */
int
dsd_engine_manual_tune_pending_row(const dsd_state* state, int* out_scan_walk) {
    (void)state;
    if (out_scan_walk) {
        *out_scan_walk = 0;
    }
    return -1;
}

void
dsd_engine_trunk_scan_entry_rows(const dsd_opts* opts, const dsd_state* state, uint32_t hz,
                                 dsd_scan_entry_tally* tally) {
    (void)opts;
    (void)state;
    (void)hz;
    (void)tally;
}

/* The TETRA state extension a decoder would hold: a stand-in whose frees are counted (issue #890). */
static int g_fake_tetra_ext;
static int g_fake_tetra_ext_frees;

static void
fake_tetra_ext_free(void* ptr) {
    (void)ptr;
    g_fake_tetra_ext_frees++;
}

/* A list of many tetra-dmo rows is named row by row once for the scan session (issue #890): at a 48 kHz DSP rate the
 * list-wide check names each of the 400 rows (more than the record's first allocation holds) exactly once, and a rate
 * that moves to another rate TETRA cannot run at names none again, the status line still counting them. The record is
 * one bit per row, so the check stays linear in the rows however many were named before. */
static void
test_tetra_dmo_rows_named_once_list_wide(void) {
    enum { k_tetra_rows = 400 };

    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    opts->scanner_mode = 1;
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->wav_sample_rate = 48000;
    DSD_SNPRINTF(opts->chan_in_file, sizeof opts->chan_in_file, "%s", "channels.csv");
    assert(dsd_apply_decode_mode_preset(DSDCFG_MODE_DMR, DSD_DECODE_PRESET_PROFILE_CLI, opts, state) == 0);
    state->samplesPerSymbol = 10;
    assert(dsd_state_trunk_lcn_reserve(state, (size_t)k_tetra_rows + 1U) == 0);
    state->lcn_freq_count = k_tetra_rows + 1;
    *dsd_state_trunk_lcn_slot(state, 0) = 461000000;
    assert(dsd_channel_mode_set(state, 0, DSD_SCAN_MODE_DMR) == 0);
    for (int row = 1; row <= k_tetra_rows; row++) {
        *dsd_state_trunk_lcn_slot(state, row) = 420000000L + (long)row * 12500L;
        assert(dsd_channel_mode_set(state, (size_t)row, DSD_SCAN_MODE_TETRA_DMO) == 0);
    }
    g_scan_dsp_rate_hz = 48000;
    expected_nxdn = 0;
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    tune_sps_any = 1;
    tunes = 0;
    state->lcn_freq_roll = 0;
    expected_tune_hz = 461000000;
    /* The process's log tap (count_squelch_warnings()) counts every "skipped at every visit" warning. */
    const int warnings_before = g_analog_warnings;
    assert(dsd_engine_channel_scan_step(opts, state) == 1);
    const int named_first = g_analog_warnings - warnings_before;
    /* Another rate TETRA cannot run at: the list-wide check runs again and names none of them again. */
    g_scan_dsp_rate_hz = 24000;
    state->lcn_freq_roll = 0;
    (void)dsd_engine_channel_scan_step(opts, state);
    const int named_after = g_analog_warnings - warnings_before;
    if (named_first != k_tetra_rows || named_after != k_tetra_rows) {
        DSD_FPRINTF(stderr, "FAIL tetra-dmo rows named once list-wide: %d at 48 kHz, %d after 24 kHz (want %d)\n",
                    named_first, named_after, (int)k_tetra_rows);
        assert(0);
    }
    dsd_engine_channel_scan_leave(opts, state);
    tune_sps_any = 0;
    g_scan_dsp_rate_hz = 0;
    expected_tune_hz = 150000000;
    dsd_state_trunk_lcn_free(state);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    tunes = reset_count = 0;
}

/* Typed tetra-dmo rows (issue #890 D5) take the TETRA eligibility of a trunk-scan target: at a 48 kHz DSP rate the
 * row is named once, skipped at every visit with no tune, and a typed frequency is told why; at 72 kHz it lands. A list
 * with such a row holds the TETRA state from its first landing: every landing starts it cold, a DMR row's leaves it
 * allocated, and the scan's stop lets it go, freed under a configured DMR session. An untyped list under -fT keeps its
 * decoding: no hold, no reset. */
static void
test_tetra_dmo_rows(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    opts->scanner_mode = 1;
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->wav_sample_rate = 48000;
    DSD_SNPRINTF(opts->chan_in_file, sizeof opts->chan_in_file, "%s", "channels.csv");
    assert(dsd_apply_decode_mode_preset(DSDCFG_MODE_DMR, DSD_DECODE_PRESET_PROFILE_CLI, opts, state) == 0);
    state->samplesPerSymbol = 10;
    state->lcn_freq_count = 3;
    *dsd_state_trunk_lcn_slot(state, 0) = 461000000;
    *dsd_state_trunk_lcn_slot(state, 1) = 425000000;
    *dsd_state_trunk_lcn_slot(state, 2) = 462000000;
    assert(dsd_channel_mode_set(state, 0, DSD_SCAN_MODE_DMR) == 0);
    assert(dsd_channel_mode_set(state, 1, DSD_SCAN_MODE_TETRA_DMO) == 0);
    assert(dsd_channel_mode_set(state, 2, DSD_SCAN_MODE_DMR) == 0);
    g_scan_dsp_rate_hz = 48000;
    g_tetra_visit_resets = 0;
    g_fake_tetra_ext_frees = 0;
    expected_nxdn = 0;
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    tune_sps_any = 1;
    tunes = 0;
    state->lcn_freq_roll = 0;
    expected_tune_hz = 461000000;
    assert(dsd_engine_channel_scan_step(opts, state) == 1);
    assert(strstr(state->ui_msg,
                  "Skipped at every visit: Scan channel 2 (425.000000 MHz): TETRA DMO needs a 72 kHz DSP "
                  "bandwidth, not 48 kHz")
           != NULL);
    /* The list has a tetra-dmo row: its first landing takes the hold. */
    assert(state->tetra_ext_scan_held == 1U && g_tetra_visit_resets == 1);
    dsd_scan_entry_match_t match;
    assert(dsd_engine_scan_entry_match(opts, state, 425000000U, &match) == 0);
    assert(match.reason == DSD_SCAN_ENTRY_TETRA_RATE && match.row == 1);
    assert(dsd_engine_channel_scan_reachable_rows(opts, state) == 2);
    /* The step to it: refused before any backend moves, the cursor past it. */
    const int tunes_before = tunes;
    assert(dsd_engine_channel_scan_step(opts, state) == -1);
    assert(tunes == tunes_before && state->lcn_freq_roll == 2);
    expected_tune_hz = 462000000;
    assert(dsd_engine_channel_scan_step(opts, state) == 1);

    /* 72 kHz: the row lands, the TETRA preset over the state the list holds. */
    g_scan_dsp_rate_hz = 72000;
    assert(dsd_engine_scan_entry_match(opts, state, 425000000U, &match) == 1 && match.row == 1);
    expected_tune_hz = 461000000;
    assert(dsd_engine_channel_scan_step(opts, state) == 1);
    expected_tune_hz = 425000000;
    int resets = g_tetra_visit_resets;
    assert(dsd_engine_channel_scan_step(opts, state) == 1);
    assert(opts->frame_tetra == 1 && g_tetra_visit_resets == resets + 1 && g_tetra_visit_reset_held);
    (void)dsd_state_ext_set(state, DSD_STATE_EXT_PROTO_TETRA, &g_fake_tetra_ext, fake_tetra_ext_free);
    /* A DMR row after it: the TETRA decoder is off, its state dormant, cold and kept. */
    expected_tune_hz = 462000000;
    resets = g_tetra_visit_resets;
    assert(dsd_engine_channel_scan_step(opts, state) == 1);
    assert(opts->frame_tetra == 0 && g_tetra_visit_resets == resets + 1 && g_fake_tetra_ext_frees == 0
           && dsd_state_ext_get(state, DSD_STATE_EXT_PROTO_TETRA) == &g_fake_tetra_ext);
    /* The stop: cold, then freed, the configured session running DMR. */
    dsd_engine_channel_scan_leave(opts, state);
    assert(state->tetra_ext_scan_held == 0U && g_fake_tetra_ext_frees == 1
           && dsd_state_ext_get(state, DSD_STATE_EXT_PROTO_TETRA) == NULL);

    /* An untyped list under -fT: every row runs the configured TETRA session, which the scan neither holds nor resets. */
    dsd_channel_modes_clear(state);
    assert(dsd_apply_decode_mode_preset(DSDCFG_MODE_TETRA, DSD_DECODE_PRESET_PROFILE_CLI, opts, state) == 0);
    state->samplesPerSymbol = 10;
    g_tetra_visit_resets = 0;
    state->lcn_freq_roll = 0;
    expected_tune_hz = 461000000;
    assert(dsd_engine_channel_scan_step(opts, state) == 1);
    expected_tune_hz = 425000000;
    assert(dsd_engine_channel_scan_step(opts, state) == 1);
    assert(state->tetra_ext_scan_held == 0U && g_tetra_visit_resets == 0 && opts->frame_tetra == 1);
    dsd_engine_channel_scan_leave(opts, state);
    assert(g_tetra_visit_resets == 0);

    tune_sps_any = 0;
    g_scan_dsp_rate_hz = 0;
    expected_tune_hz = 150000000;
    dsd_state_trunk_lcn_free(state);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    tunes = reset_count = 0;
}

/* A frequency typed by hand picks an nfm row only when the width the row runs fits the DSP rate (issue #644 D5): its
 * effective width, which a session edit sets over the list's, as the scan's own skip reads it. */
static void
test_entry_match_reads_the_rows_effective_width(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    opts->scanner_mode = 1;
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->wav_sample_rate = 48000;
    DSD_SNPRINTF(opts->chan_in_file, sizeof opts->chan_in_file, "%s", "channels.csv");
    assert(dsd_apply_decode_mode_preset(DSDCFG_MODE_DMR, DSD_DECODE_PRESET_PROFILE_CLI, opts, state) == 0);
    state->samplesPerSymbol = 10;
    state->lcn_freq_count = 2;
    *dsd_state_trunk_lcn_slot(state, 0) = 461000000;
    *dsd_state_trunk_lcn_slot(state, 1) = 154430000;
    assert(dsd_channel_mode_set(state, 0, DSD_SCAN_MODE_DMR) == 0);
    assert(dsd_channel_mode_set(state, 1, DSD_SCAN_MODE_NFM) == 0);
    (void)nfm_row_profile(state, 1, DSD_SCAN_OPT_BANDWIDTH, 20000, 0);
    g_scan_dsp_rate_hz = 16000;
    expected_nxdn = 0;
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    expected_tune_hz = 461000000;
    assert(dsd_engine_channel_scan_step(opts, state) == 1);
    expected_tune_hz = 150000000;
    const uint32_t session = state->scan_row_session;

    dsd_scan_entry_match_t match;
    assert(dsd_engine_scan_entry_match(opts, state, 154430000U, &match) == 0);
    assert(match.scanner == DSD_SCAN_ENTRY_NONE && match.reason == DSD_SCAN_ENTRY_WIDTH && match.row == 1);
    dsd_scan_row_edit_value value;
    DSD_MEMSET(&value, 0, sizeof value);
    dsd_scan_row_edit_result result;
    value.width_hz = 12500;
    assert(dsd_engine_channel_scan_edit_row(opts, state, session, 1, DSD_SCAN_ROW_FIELD_WIDTH, DSD_SCAN_ROW_EDIT_SET,
                                            &value, &result)
           == DSD_SCAN_ROW_EDIT_STORED);
    assert(dsd_engine_scan_entry_match(opts, state, 154430000U, &match) == 1);
    assert(match.scanner == DSD_SCAN_ENTRY_CHANNEL && match.row == 1 && match.count == 1U);
    /* The edit dropped: the list's width is back, and so is the reason. */
    assert(dsd_engine_channel_scan_edit_row(opts, state, session, 1, DSD_SCAN_ROW_FIELD_WIDTH, DSD_SCAN_ROW_EDIT_RESET,
                                            NULL, &result)
           == DSD_SCAN_ROW_EDIT_STORED);
    assert(dsd_engine_scan_entry_match(opts, state, 154430000U, &match) == 0 && match.reason == DSD_SCAN_ENTRY_WIDTH);
    g_scan_dsp_rate_hz = 0;
    dsd_engine_channel_scan_leave(opts, state);
    dsd_state_trunk_lcn_free(state);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
}

static void
test_receive_row_session_edits(void) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts && state);
    opts->scanner_mode = 1;
    opts->audio_in_type = AUDIO_IN_WAV;
    opts->wav_sample_rate = 48000;
    state->samplesPerSymbol = 10;
    state->lcn_freq_count = 2;
    for (int row = 0; row < 2; row++) {
        *dsd_state_trunk_lcn_slot(state, row) = 150000000;
        assert(dsd_channel_mode_set(state, row, DSD_SCAN_MODE_DMR) == 0);
    }
    assert(dsd_receive_edit_parse(&opts->receive, DSD_RECEIVE_DCC, 1, "9", "", "", NULL, 0) == 0);
    const dsd_receive_policy defaults = opts->receive;
    dsd_scan_row_profile* listed = calloc(1, sizeof(*listed));
    assert(listed);
    listed->values.present = DSD_SCAN_OPT_DCC;
    assert(dsd_receive_edit_parse(&listed->values.receive, DSD_RECEIVE_DCC, 1, "7", "", "", NULL, 0) == 0);
    assert(dsd_channel_profile_set(state, 0, listed) == 0);
    expected_nxdn = 0;
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    assert(dsd_engine_channel_scan_step(opts, state) == 1);
    const uint32_t session = state->scan_row_session;
    assert(dsd_receive_set_contains(&opts->receive.filters[DSD_RECEIVE_DCC].allow, 7));
    dsd_scan_row_edit_value value = {0};
    assert(dsd_receive_edit_parse(&value.receive, DSD_RECEIVE_DCC, 1, "8", "", "", NULL, 0) == 0);
    assert(dsd_engine_channel_scan_edit_row(opts, state, session, 0, DSD_SCAN_ROW_FIELD_DCC, DSD_SCAN_ROW_EDIT_SET,
                                            &value, NULL)
           == DSD_SCAN_ROW_EDIT_APPLIED);
    assert(dsd_receive_set_contains(&opts->receive.filters[DSD_RECEIVE_DCC].allow, 8));
    assert(dsd_engine_channel_scan_edit_row(opts, state, session, 0, DSD_SCAN_ROW_FIELD_DCC, DSD_SCAN_ROW_EDIT_INHERIT,
                                            NULL, NULL)
           == DSD_SCAN_ROW_EDIT_APPLIED);
    assert(dsd_receive_set_contains(&opts->receive.filters[DSD_RECEIVE_DCC].allow, 9));
    assert(dsd_engine_channel_scan_edit_row(opts, state, session, 0, DSD_SCAN_ROW_FIELD_DCC, DSD_SCAN_ROW_EDIT_RESET,
                                            NULL, NULL)
           == DSD_SCAN_ROW_EDIT_APPLIED);
    assert(dsd_receive_set_contains(&opts->receive.filters[DSD_RECEIVE_DCC].allow, 7));
    assert(dsd_receive_names_parse("--dcc-name '7=Hospital'", &value.receive.names, NULL, 0) == 0);
    dsd_scan_row_edit_result* result = calloc(1, sizeof(*result));
    assert(result);
    assert(dsd_engine_channel_scan_edit_row(opts, state, session, 1, DSD_SCAN_ROW_FIELD_NAMES, DSD_SCAN_ROW_EDIT_SET,
                                            &value, result)
           == DSD_SCAN_ROW_EDIT_STORED);
    /* The result carries the options the row runs from its next visit (issue #637): its new name, which the configured
       DCC filter (allow 9) it inherits rejects. */
    assert((result->options.present & DSD_SCAN_OPT_NAMES) && result->options.receive.names.count == 1);
    dsd_scan_option_baseline configured;
    dsd_scan_option_baseline_configured(opts, state, &configured);
    assert(dsd_scan_option_unreachable_names(&result->options, &configured, NULL, 0) == 1);
    free(result);
    assert(opts->receive.names.count == 0);
    /* An incompatible table is refused atomically, preserving the stored destination's name. */
    assert(dsd_receive_names_parse("--ran-name '7=Wrong protocol'", &value.receive.names, NULL, 0) == 0);
    assert(dsd_engine_channel_scan_edit_row(opts, state, session, 1, DSD_SCAN_ROW_FIELD_NAMES, DSD_SCAN_ROW_EDIT_SET,
                                            &value, NULL)
           == DSD_SCAN_ROW_EDIT_REFUSED);
    assert(dsd_engine_channel_scan_step(opts, state) == 1);
    assert(strcmp(opts->receive.names.rules[0].name, "Hospital") == 0);
    assert(dsd_engine_channel_scan_edit_row(opts, state, session + 1U, 0, DSD_SCAN_ROW_FIELD_DCC, DSD_SCAN_ROW_EDIT_SET,
                                            &value, NULL)
           == DSD_SCAN_ROW_EDIT_STALE);
    dsd_engine_channel_scan_leave(opts, state);
    assert(dsd_receive_policy_equal(&opts->receive, &defaults));
    dsd_state_trunk_lcn_free(state);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    tunes = reset_count = 0;
}

/* Issue #637: a committed -Y row is the channel calls are heard on (its name the label every event row falls back to),
   and its own options cell's names become the live naming table for the visit: a matching colour code names the call
   by its service, another keeps the row's label. Leaving puts the configured table back. */
static void
test_committed_row_names_its_services(void) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts && state);
    opts->scanner_mode = 1;
    opts->audio_in_type = AUDIO_IN_WAV;
    opts->wav_sample_rate = 48000;
    state->samplesPerSymbol = 10;
    state->lcn_freq_count = 1;
    *dsd_state_trunk_lcn_slot(state, 0) = 150000000;
    assert(dsd_state_trunk_lcn_name_set(state, 0, "Mall") == 0);
    assert(dsd_channel_mode_set(state, 0, DSD_SCAN_MODE_DMR) == 0);
    assert(dsd_receive_names_parse("--dcc-name 3=Configured", &opts->receive.names, NULL, 0) == 0);
    dsd_scan_row_profile* listed = calloc(1, sizeof(*listed));
    assert(listed);
    char error[160];
    dsd_scan_options row;
    DSD_MEMSET(&row, 0, sizeof(row));
    assert(dsd_scan_options_parse("--dcc-name 7=Hospital --dcc-name 14=Municipality", DSD_SCAN_MODE_DMR, 1, &row, error,
                                  sizeof(error))
           == 0);
    listed->values = row.values;
    assert(dsd_channel_profile_set(state, 0, listed) == 0);
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    assert(dsd_engine_channel_scan_step(opts, state) == 1);
    char label[64];
    assert(dsd_channel_label_current(opts, state, label, sizeof(label)) > 0 && strcmp(label, "Mall") == 0);
    dsd_receive_identity identity = {.value = 7, .kind = DSD_RECEIVE_DCC, .known = 1};
    assert(strcmp(dsd_receive_service_name(&opts->receive.names, &identity), "Hospital") == 0);
    identity.value = 14;
    assert(strcmp(dsd_receive_service_name(&opts->receive.names, &identity), "Municipality") == 0);
    identity.value = 2; /* The row's own repeater: no name, so its calls keep the row's label. */
    assert(dsd_receive_service_name(&opts->receive.names, &identity)[0] == '\0');
    identity.value = 3; /* The row's table replaces the configured one rather than adding to it. */
    assert(dsd_receive_service_name(&opts->receive.names, &identity)[0] == '\0');
    dsd_engine_channel_scan_leave(opts, state);
    assert(strcmp(dsd_receive_service_name(&opts->receive.names, &identity), "Configured") == 0);
    dsd_state_trunk_lcn_free(state);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    tunes = reset_count = 0;
}

/* Issue #637: leaving the scanner ends an open NFM call through its own lifecycle before the slots' calls are ended
   and committed, so its per-call recording closes under the row it was heard as, never the emptied one. */
static void
test_leave_ends_the_nfm_call_before_its_row_commits(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    opts->scanner_mode = 1;
    opts->audio_in_type = AUDIO_IN_WAV;
    state->samplesPerSymbol = 10;
    assert(dsd_scan_mode_enter(opts, state, DSD_SCAN_MODE_DMR) == 0);
    dsd_call_observation observation = {.protocol = DSD_SYNC_ANALOG, .slot = 0, .kind = DSD_CALL_KIND_VOICE};
    assert(dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN) == 1);
    analog_call_end_calls = analog_call_end_saw_open_call = 0;
    (void)dsd_engine_channel_scan_leave(opts, state);
    assert(analog_call_end_calls == 1 && analog_call_end_saw_open_call == 1);
    dsd_call_snapshot call;
    assert(dsd_call_state_get(state, 0U, &call) > 0 && call.phase == DSD_CALL_PHASE_ENDED);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
}

/* --- Issue #671: pausing and resuming a -Y scan. --- */

static void
open_manual_call(dsd_state* state) {
    dsd_call_observation observation = {.protocol = DSD_SYNC_ANALOG, .slot = 0, .kind = DSD_CALL_KIND_VOICE};
    assert(dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN) == 1);
}

static int
slot0_call_open(const dsd_state* state) {
    dsd_call_snapshot call;
    return dsd_call_state_get(state, 0U, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE;
}

/* No row is named for a call heard now. */
static int
no_row_named(const dsd_opts* opts, const dsd_state* state) {
    char label[64];
    return dsd_channel_label_current(opts, state, label, sizeof(label)) == 0;
}

/* A typed -Y list of three DMR rows on audio input, row 1 avoided: row 0 ("Mall") keyed and holding voice 4 s, row 2
   ("Depot") plain, under a configured key of 999, a 2 s voice hold and a configured DCC allow list of 9. */
static const unsigned long long k_row0_scalar = 0x123456789ULL;

static void
typed_pause_fixture(dsd_opts* opts, dsd_state* state) {
    opts->scanner_mode = 1;
    opts->audio_in_type = AUDIO_IN_WAV;
    opts->wav_sample_rate = 48000;
    opts->scan_voice_hold_ms = 2000;
    assert(dsd_receive_edit_parse(&opts->receive, DSD_RECEIVE_DCC, 1, "9", "", "", NULL, 0) == 0);
    state->samplesPerSymbol = 10;
    state->R = 999;
    state->lcn_freq_count = 3;
    for (int row = 0; row < 3; row++) {
        *dsd_state_trunk_lcn_slot(state, row) = 150000000;
        assert(dsd_channel_mode_set(state, row, DSD_SCAN_MODE_DMR) == 0);
    }
    dsd_scan_row_profile* profile = (dsd_scan_row_profile*)calloc(1, sizeof(*profile));
    assert(profile);
    profile->values.present = DSD_SCAN_OPT_HOLD;
    profile->values.hold_ms = 4000;
    assert(dsd_channel_profile_set(state, 0, profile) == 0);
    dsd_key_set keys = {0};
    keys.present = 1;
    keys.scalars.R = keys.scalars.RR = k_row0_scalar;
    assert(dsd_state_trunk_lcn_keys_set(state, 0, &keys) == 0);
    assert(dsd_state_trunk_lcn_name_set(state, 0, "Mall") == 0);
    assert(dsd_state_trunk_lcn_name_set(state, 2, "Depot") == 0);
    assert(dsd_state_trunk_lcn_avoid_set(state, 1, 1) == 0);
    expected_nxdn = 0;
}

static void
typed_pause_fixture_free(dsd_opts* opts, dsd_state* state) {
    dsd_engine_channel_scan_leave(opts, state);
    dsd_scan_keys_leave(state);
    dsd_state_trunk_lcn_free(state);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    tunes = reset_count = 0;
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
}

/* A pause keeps what the scan is (its list, cursor, avoids and session edits, in its session) and drops the row it
   had in flight or on air: the staged tune never commits, nothing gates the manual session's frames, the staged
   options reach no rigctl request, and the configured decoder, keys and policy return. The calls end under the row on
   air, the hold goes (B3). A resume then lands from the kept cursor, runs the session edits, and only then publishes
   the scan. */
static void
test_pause_keeps_the_scan_and_drops_its_row(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    typed_pause_fixture(opts, state);
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    assert(dsd_engine_channel_scan_step(opts, state) == 1);
    assert(state->lcn_freq_roll == 1 && state->R == k_row0_scalar && opts->scan_voice_hold_ms == 4000);
    const uint32_t session = state->scan_row_session;
    dsd_scan_row_edit_value value = {0};
    assert(dsd_receive_edit_parse(&value.receive, DSD_RECEIVE_DCC, 1, "8", "", "", NULL, 0) == 0);
    assert(dsd_engine_channel_scan_edit_row(opts, state, session, 2, DSD_SCAN_ROW_FIELD_DCC, DSD_SCAN_ROW_EDIT_SET,
                                            &value, NULL)
           == DSD_SCAN_ROW_EDIT_STORED);
    tune_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    assert(dsd_engine_channel_scan_step(opts, state) == 0);
    const uint64_t staged = request;
    assert(dsd_engine_channel_scan_waiting(state) && dsd_engine_scan_tuning_row_options(opts, state) != NULL);
    open_manual_call(state);
    state->lcn_scan_hold = 1;
    const uint32_t scan_session = state->lcn_scan_session;
    g_rigctl_restores = g_forget_carrier_calls = 0;
    const int resets_before = reset_count;

    assert(dsd_engine_channel_scan_pause(opts, state, 0) == 0);
    assert(!slot0_call_open(state) && g_forget_carrier_calls == 0);
    assert(opts->scanner_mode == 0 && state->lcn_scan_paused == 1 && state->operator_tuned == 1);
    assert(state->lcn_scan_hold == 0 && state->lcn_scan_resume_pending == 0);
    assert(state->lcn_scan_session == scan_session + 1U);
    assert(!dsd_engine_channel_scan_waiting(state) && dsd_engine_scan_tuning_row_options(opts, state) == NULL);
    assert(state->lcn_freq_roll == 1 && dsd_state_trunk_lcn_avoid_get(state, 1) && state->lcn_avoid_count == 1);
    assert(state->scan_row_scanner == (uint8_t)DSD_SCAN_ROW_SCANNER_NONE && !dsd_scan_mode_configured_view(state));
    assert(state->R == 999 && opts->scan_voice_hold_ms == 2000);
    assert(dsd_receive_set_contains(&opts->receive.filters[DSD_RECEIVE_DCC].allow, 9));
    assert(g_rigctl_restores == 1 && g_rigctl_restore_row_options == 0);
    assert(no_row_named(opts, state));
    /* The manual session's frames pass. */
    state->synctype = DSD_SYNC_P25P1_POS;
    assert(dsd_engine_channel_scan_service_sync(opts, state) == 1 && state->synctype == DSD_SYNC_P25P1_POS);
    /* The tune staged before the pause lands: nothing commits. */
    dsd_trunk_tuning_request_publish(staged, DSD_TRUNK_TUNE_RESULT_OK);
    assert(dsd_engine_channel_scan_pending(opts, state) == 0);
    assert(state->lcn_freq_roll == 1 && reset_count == resets_before && opts->scanner_mode == 0);
    /* Row edits wait for the resume; a second pause finds nothing to do. */
    assert(dsd_engine_channel_scan_edit_row(opts, state, session, 2, DSD_SCAN_ROW_FIELD_DCC, DSD_SCAN_ROW_EDIT_SET,
                                            &value, NULL)
           == DSD_SCAN_ROW_EDIT_UNAVAILABLE);
    assert(dsd_engine_channel_scan_pause(opts, state, 1) == 0);
    assert(g_rigctl_restores == 1 && state->lcn_scan_session == scan_session + 1U && g_forget_carrier_calls == 0);

    /* The resume: the manual call ends first, then the next row from the kept cursor (row 1 avoided: row 2) lands. */
    open_manual_call(state);
    opts->trunk_enable = 1;
    g_legacy_cache_forgets = 0;
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    assert(dsd_engine_channel_scan_resume(opts, state) == DSD_SCAN_RESUME_LANDED);
    assert(tune_saw_open_call == 0 && tune_saw_scanner_mode == 1 && !slot0_call_open(state));
    assert(opts->scanner_mode == 1 && state->lcn_scan_paused == 0 && state->operator_tuned == 0);
    assert(state->lcn_scan_resume_pending == 0 && opts->trunk_enable == 0 && g_legacy_cache_forgets == 1);
    assert(state->lcn_freq_roll == 3 && state->scan_row_index == 2 && state->scan_row_session == session);
    assert((state->scan_row_edited & DSD_SCAN_ROW_FIELD_DCC) != 0U);
    assert(dsd_receive_set_contains(&opts->receive.filters[DSD_RECEIVE_DCC].allow, 8));
    char label[64];
    assert(dsd_channel_label_current(opts, state, label, sizeof(label)) > 0 && strcmp(label, "Depot") == 0);
    typed_pause_fixture_free(opts, state);
}

/* A pause no tune follows (a tuner release) forgets the carrier's decoding itself, after the calls end and while the
   row's keys and policy are still in force; an untyped list, with no scope, still ends its calls (F3). */
static void
test_pause_in_place_forgets_the_carrier(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    typed_pause_fixture(opts, state);
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    assert(dsd_engine_channel_scan_step(opts, state) == 1);
    open_manual_call(state);
    g_forget_carrier_calls = g_rxid_resets = g_ras_resets = 0;
    (void)dsd_engine_channel_scan_pause(opts, state, 1);
    assert(g_forget_carrier_calls == 1 && g_rxid_resets == 1 && g_ras_resets == 1);
    assert(g_forget_carrier_saw_open_call == 0 && g_forget_carrier_saw_r == k_row0_scalar);
    assert(g_forget_carrier_saw_hold_ms == 4000);
    assert(state->R == 999 && opts->scan_voice_hold_ms == 2000 && state->lcn_scan_paused == 1);
    typed_pause_fixture_free(opts, state);

    /* Untyped: no modes, so no scope and no scan extension; the row's keys came from the list. */
    opts = (dsd_opts*)calloc(1, sizeof(*opts));
    state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    opts->scanner_mode = 1;
    opts->audio_in_type = AUDIO_IN_WAV;
    state->R = 999;
    state->lcn_freq_count = 2;
    *dsd_state_trunk_lcn_slot(state, 0) = *dsd_state_trunk_lcn_slot(state, 1) = 150000000;
    dsd_key_set keys = {0};
    keys.present = 1;
    keys.scalars.R = keys.scalars.RR = k_row0_scalar;
    assert(dsd_state_trunk_lcn_keys_set(state, 0, &keys) == 0);
    assert(dsd_state_trunk_lcn_name_set(state, 0, "Mall") == 0);
    (void)dsd_scan_row_keys_apply(state, 0);
    state->lcn_freq_roll = 1;
    assert(state->R == k_row0_scalar);
    open_manual_call(state);
    g_forget_carrier_calls = 0;
    (void)dsd_engine_channel_scan_pause(opts, state, 1);
    assert(!slot0_call_open(state) && g_forget_carrier_calls == 1 && g_forget_carrier_saw_r == k_row0_scalar);
    assert(state->R == 999 && opts->scanner_mode == 0 && state->lcn_scan_paused == 1 && state->lcn_freq_roll == 1);
    assert(no_row_named(opts, state));
    dsd_state_trunk_lcn_free(state);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
}

/* An untyped -Y list of the user's own (two named rows on audio input), row 0 heard and keyed, the scan running. */
static void
untyped_running_fixture(dsd_opts* opts, dsd_state* state) {
    opts->scanner_mode = 1;
    opts->audio_in_type = AUDIO_IN_WAV;
    DSD_SNPRINTF(opts->chan_in_file, sizeof opts->chan_in_file, "%s", "scan.csv");
    state->R = 999;
    state->lcn_freq_count = 2;
    *dsd_state_trunk_lcn_slot(state, 0) = 150000000;
    *dsd_state_trunk_lcn_slot(state, 1) = 151000000;
    dsd_key_set keys = {0};
    keys.present = 1;
    keys.scalars.R = keys.scalars.RR = k_row0_scalar;
    assert(dsd_state_trunk_lcn_keys_set(state, 0, &keys) == 0);
    assert(dsd_state_trunk_lcn_name_set(state, 0, "Mall") == 0);
    (void)dsd_scan_row_keys_apply(state, 0);
    dsd_state_lcn_on_air_note(state, 0);
    state->lcn_freq_roll = 1;
    assert(state->R == k_row0_scalar && state->scan_keys_active_set == 1);
}

static void
untyped_fixture_free(dsd_opts* opts, dsd_state* state) {
    dsd_state_trunk_lcn_free(state);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
}

/* Issue #644 (B-3): the leave of a running untyped list ends its calls, where the scan still names the row heard and
   its keys are in force (the stop leaves before it clears the flag and the keys); it found no scan object and no scope
   and ended none, so the call went on past the stop. Nothing else of the configured session changes. A stop over a
   paused untyped list still ends no manual call, nor does a stop over an untyped resume still waiting on its row, nor
   the leave of a -Y session with no list of the user's own (channels learned over the air), which the scan never moved
   for. */
static void
test_untyped_leave_ends_the_running_lists_calls(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    untyped_running_fixture(opts, state);
    open_manual_call(state);
    char label[64];
    assert(dsd_channel_label_current(opts, state, label, sizeof(label)) > 0 && strcmp(label, "Mall") == 0);
    const uint32_t session = state->lcn_scan_session;
    g_rigctl_restores = 0;
    assert(dsd_engine_channel_scan_leave(opts, state) == 0);
    assert(!slot0_call_open(state));
    assert(state->lcn_scan_session == session + 1U && g_rigctl_restores == 0);
    assert(state->R == k_row0_scalar && state->scan_keys_active_set == 1); /* the caller's keys leave comes after */
    untyped_fixture_free(opts, state);

    /* Paused: the pause ended the row's calls; the leave ends none of the manual session's. */
    opts = (dsd_opts*)calloc(1, sizeof(*opts));
    state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    untyped_running_fixture(opts, state);
    (void)dsd_engine_channel_scan_pause(opts, state, 1);
    assert(state->lcn_scan_paused == 1 && opts->scanner_mode == 0);
    open_manual_call(state);
    assert(dsd_engine_channel_scan_leave(opts, state) == 0);
    assert(slot0_call_open(state));
    untyped_fixture_free(opts, state);

    /* A resume still waiting on its row: the calls heard meanwhile are the manual session's, on the frequency the stop
       leaves the receiver on, so the stop ends none. */
    opts = (dsd_opts*)calloc(1, sizeof(*opts));
    state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    untyped_running_fixture(opts, state);
    (void)dsd_engine_channel_scan_pause(opts, state, 1);
    state->lcn_scan_resume_pending = 1U;
    open_manual_call(state);
    assert(dsd_engine_channel_scan_leave(opts, state) == 0);
    assert(slot0_call_open(state));
    untyped_fixture_free(opts, state);

    /* Learned channels only: no list of the user's own. */
    opts = (dsd_opts*)calloc(1, sizeof(*opts));
    state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    untyped_running_fixture(opts, state);
    opts->chan_in_file[0] = '\0';
    open_manual_call(state);
    assert(dsd_engine_channel_scan_leave(opts, state) == 0);
    assert(slot0_call_open(state));
    untyped_fixture_free(opts, state);
}

/* Issue #644 (B-4): `y` starting a stopped -Y scan after a manual tune ends the operator's calls first, named after no
   row (the scanner flag still off), and only then gives the tuner to the scan: scanner_mode 1, operator_tuned 0. The
   start left operator_tuned 1, so frontends showed a manual session and history filed the scan's calls under it. */
static void
test_start_gives_the_tuner_to_the_scan(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    untyped_running_fixture(opts, state);
    (void)dsd_engine_channel_scan_pause(opts, state, 1);
    (void)dsd_engine_channel_scan_leave(opts, state); /* a stop over the pause */
    state->lcn_scan_paused = 0U;
    assert(opts->scanner_mode == 0 && state->operator_tuned == 1U);
    open_manual_call(state);
    assert(no_row_named(opts, state));
    dsd_engine_channel_scan_start(opts, state);
    assert(!slot0_call_open(state));
    assert(opts->scanner_mode == 1 && state->operator_tuned == 0U);
    untyped_fixture_free(opts, state);

    /* With no list of the user's own the scan never moves the receiver, so the start ends no call and the tuner stays
       the operator's; only the scanner flag goes on, as a stop over such a session ends nothing. */
    opts = (dsd_opts*)calloc(1, sizeof(*opts));
    state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    untyped_running_fixture(opts, state);
    opts->chan_in_file[0] = '\0';
    opts->scanner_mode = 0;
    state->operator_tuned = 1U;
    open_manual_call(state);
    dsd_engine_channel_scan_start(opts, state);
    assert(slot0_call_open(state));
    assert(opts->scanner_mode == 1 && state->operator_tuned == 1U);
    untyped_fixture_free(opts, state);

    /* A paused scan, and one whose resume is pending, resume instead: a start changes nothing. */
    for (int pending = 0; pending <= 1; pending++) {
        opts = (dsd_opts*)calloc(1, sizeof(*opts));
        state = (dsd_state*)calloc(1, sizeof(*state));
        assert(opts && state);
        untyped_running_fixture(opts, state);
        (void)dsd_engine_channel_scan_pause(opts, state, 1);
        state->lcn_scan_resume_pending = (uint8_t)pending;
        open_manual_call(state);
        dsd_engine_channel_scan_start(opts, state);
        assert(slot0_call_open(state));
        assert(opts->scanner_mode == 0 && state->operator_tuned == 1U && state->lcn_scan_paused == 1U);
        untyped_fixture_free(opts, state);
    }
}

/* N2, N9: a resume first finds a row to land on. With none it never starts: the manual session and its call go on,
   and nothing names it. A row whose tune is refused leaves the scan paused too, with what the attempt began undone:
   its scope (so a Signal search begins its own and a manual rigctl request is the session's), its staged options and
   the cursor it moved. Its manual call ended first, and a new one on the manual frequency is named after no row. */
static void
test_resume_without_a_landing_stays_paused(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    typed_pause_fixture(opts, state);
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    assert(dsd_engine_channel_scan_step(opts, state) == 1);
    (void)dsd_engine_channel_scan_pause(opts, state, 0);
    assert(dsd_state_trunk_lcn_avoid_set(state, 0, 1) == 0 && dsd_state_trunk_lcn_avoid_set(state, 2, 1) == 0);
    open_manual_call(state);
    const int tunes_before = tunes;
    const uint32_t scan_session = state->lcn_scan_session;
    g_legacy_cache_forgets = 0;
    state->ui_msg[0] = '\0';
    assert(dsd_engine_channel_scan_resume(opts, state) == DSD_SCAN_RESUME_NO_ROW);
    assert(strcmp(state->ui_msg, "Scan stays paused: no scan channel to resume on") == 0);
    assert(slot0_call_open(state) && tunes == tunes_before && g_legacy_cache_forgets == 0);
    assert(opts->scanner_mode == 0 && state->lcn_scan_paused == 1 && state->operator_tuned == 1);
    assert(state->lcn_scan_resume_pending == 0 && state->lcn_scan_session == scan_session);
    assert(no_row_named(opts, state));

    assert(dsd_state_trunk_lcn_avoid_set(state, 0, 0) == 0 && dsd_state_trunk_lcn_avoid_set(state, 2, 0) == 0);
    tune_result = DSD_TRUNK_TUNE_RESULT_FAILED;
    assert(dsd_engine_channel_scan_resume(opts, state) == DSD_SCAN_RESUME_REFUSED);
    assert(tunes == tunes_before + 1 && tune_saw_open_call == 0 && tune_saw_scanner_mode == 1);
    assert(strcmp(state->ui_msg, "Scan stays paused: tune to 150.000000 MHz failed") == 0);
    assert(opts->scanner_mode == 0 && state->lcn_scan_paused == 1 && state->operator_tuned == 1);
    assert(state->lcn_scan_resume_pending == 0 && state->lcn_freq_roll == 1);
    assert(!dsd_engine_channel_scan_waiting(state) && dsd_engine_scan_tuning_row_options(opts, state) == NULL);
    assert(!dsd_scan_mode_configured_view(state) && state->scan_row_scanner == (uint8_t)DSD_SCAN_ROW_SCANNER_NONE);
    assert(state->R == 999 && opts->scan_voice_hold_ms == 2000 && opts->frame_dmr == 0);
    assert(dsd_channel_modes_rigctl_request_is_session(opts, state) == 1);
    open_manual_call(state);
    assert(no_row_named(opts, state));
    /* A Signal search's scope is its own: entered over the session's decoder, it leaves back to it. */
    assert(dsd_scan_mode_enter(opts, state, DSD_SCAN_MODE_P25) == 0 && opts->frame_p25p1 == 1);
    dsd_scan_mode_leave(opts, state);
    assert(opts->frame_p25p1 == 0 && opts->frame_dmr == 0 && opts->scan_voice_hold_ms == 2000);

    /* Every refusal says why: a tune deferred behind another owner's, and a row whose keys could not be prepared, which
       never reached its tune (no "tune failed" for a tune that did not fail). */
    tune_result = DSD_TRUNK_TUNE_RESULT_DEFERRED;
    assert(dsd_engine_channel_scan_resume(opts, state) == DSD_SCAN_RESUME_REFUSED);
    assert(strcmp(state->ui_msg, "Scan stays paused: tune to 150.000000 MHz deferred; retry") == 0);
    assert(state->lcn_scan_paused == 1 && state->lcn_freq_roll == 1);
    /* Row 0's keys gain a key-table entry, whose copy the row's preparation allocates. */
    dsd_key_set entry_keys = {0};
    entry_keys.entries = (dsd_key_set_entry*)calloc(1U, sizeof(*entry_keys.entries));
    assert(entry_keys.entries);
    entry_keys.count = 1U;
    entry_keys.present = 1;
    entry_keys.entries[0].index = 9U;
    entry_keys.entries[0].value = 999ULL;
    entry_keys.entries[0].loaded = 1U;
    assert(dsd_state_trunk_lcn_keys_set(state, 0, &entry_keys) == 0);
    state->lcn_freq_roll = 0;
    const int tunes_before_setup = tunes;
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    dsd_key_set_test_alloc_fail_after(0);
    assert(dsd_engine_channel_scan_resume(opts, state) == DSD_SCAN_RESUME_REFUSED);
    dsd_key_set_test_alloc_fail_after(-1);
    assert(tunes == tunes_before_setup);
    assert(strcmp(state->ui_msg, "Scan stays paused: scan channel 150.000000 MHz could not be set up") == 0);
    assert(state->lcn_scan_paused == 1 && state->lcn_freq_roll == 0 && !dsd_scan_mode_configured_view(state));
    typed_pause_fixture_free(opts, state);
}

/* N10: a resume whose row tune is outstanding waits, still paused and naming no row, until the row lands (then the
   scan publishes) or fails (then it stays paused, with the reason). A second resume while it waits changes nothing:
   no tune, no call ended. A pause meanwhile takes the resume back, and its row never commits. */
static void
test_resume_pending_waits_for_its_row(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    typed_pause_fixture(opts, state);
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    assert(dsd_engine_channel_scan_step(opts, state) == 1);
    (void)dsd_engine_channel_scan_pause(opts, state, 0);
    open_manual_call(state);
    tune_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    assert(dsd_engine_channel_scan_resume(opts, state) == DSD_SCAN_RESUME_PENDING);
    const uint64_t resume_request = request;
    assert(!slot0_call_open(state) && tune_saw_scanner_mode == 1);
    assert(opts->scanner_mode == 0 && state->lcn_scan_paused == 1 && state->lcn_scan_resume_pending == 1);
    assert(state->operator_tuned == 1 && state->lcn_freq_roll == 1 && no_row_named(opts, state));
    assert(dsd_engine_channel_scan_pending(opts, state) == 1 && opts->scanner_mode == 0);
    open_manual_call(state);
    const int tunes_before = tunes;
    assert(dsd_engine_channel_scan_resume(opts, state) == DSD_SCAN_RESUME_PENDING);
    assert(tunes == tunes_before && slot0_call_open(state) && state->lcn_scan_resume_pending == 1);
    dsd_trunk_tuning_request_publish(resume_request, DSD_TRUNK_TUNE_RESULT_OK);
    state->synctype = DSD_SYNC_P25P1_POS;
    assert(dsd_engine_channel_scan_service_sync(opts, state) == 0);
    assert(!slot0_call_open(state));
    assert(opts->scanner_mode == 1 && state->lcn_scan_paused == 0 && state->operator_tuned == 0);
    assert(state->lcn_scan_resume_pending == 0 && state->lcn_freq_roll == 3 && state->scan_row_index == 2);
    char label[64];
    assert(dsd_channel_label_current(opts, state, label, sizeof(label)) > 0 && strcmp(label, "Depot") == 0);

    /* Paused again, the next resume's row (row 0, wrapping) fails late: the scan stays paused, cursor kept. */
    (void)dsd_engine_channel_scan_pause(opts, state, 0);
    assert(dsd_engine_channel_scan_resume(opts, state) == DSD_SCAN_RESUME_PENDING);
    dsd_trunk_tuning_request_publish(request, DSD_TRUNK_TUNE_RESULT_FAILED);
    state->ui_msg[0] = '\0';
    assert(dsd_engine_channel_scan_pending(opts, state) == 0);
    assert(strcmp(state->ui_msg, "Scan stays paused: tune to 150.000000 MHz failed") == 0);
    assert(opts->scanner_mode == 0 && state->lcn_scan_paused == 1 && state->operator_tuned == 1);
    assert(state->lcn_scan_resume_pending == 0 && state->lcn_freq_roll == 3 && state->R == 999);
    assert(!dsd_scan_mode_configured_view(state) && !dsd_engine_channel_scan_waiting(state));

    /* A pause while the resume waits: the row's landing commits nothing. */
    assert(dsd_engine_channel_scan_resume(opts, state) == DSD_SCAN_RESUME_PENDING);
    (void)dsd_engine_channel_scan_pause(opts, state, 0);
    assert(state->lcn_scan_resume_pending == 0 && state->lcn_scan_paused == 1);
    dsd_trunk_tuning_request_publish(request, DSD_TRUNK_TUNE_RESULT_OK);
    assert(dsd_engine_channel_scan_pending(opts, state) == 0);
    assert(opts->scanner_mode == 0 && state->lcn_freq_roll == 3 && state->R == 999);
    typed_pause_fixture_free(opts, state);
}

/* The name a call heard now would carry ("" for none). */
static const char*
row_named(const dsd_opts* opts, const dsd_state* state) {
    static char label[64];
    if (dsd_channel_label_current(opts, state, label, sizeof(label)) == 0) {
        label[0] = '\0';
    }
    return label;
}

/* Issue #666: a typed step to a row whose tune was refused, at once or after it was pending, moves the cursor past that
   row (so the next step does not retry it) while the receiver stays on the row that last landed. The calls heard
   from then on are named after that row, and it is the row on air Avoid flags; the commit of a row that lands makes
   it the row heard. */
static void
test_typed_unlanded_step_keeps_the_row_heard(void) {
    for (int late = 0; late <= 1; late++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
        assert(opts && state);
        typed_pause_fixture(opts, state);
        tune_result = DSD_TRUNK_TUNE_RESULT_OK;
        assert(dsd_engine_channel_scan_step(opts, state) == 1);
        assert(dsd_state_lcn_heard_row(state) == 0 && strcmp(row_named(opts, state), "Mall") == 0);
        if (late) {
            tune_result = DSD_TRUNK_TUNE_RESULT_PENDING;
            assert(dsd_engine_channel_scan_step(opts, state) == 0);
            assert(state->lcn_freq_roll == 1 && strcmp(row_named(opts, state), "Mall") == 0);
            dsd_trunk_tuning_request_publish(request, DSD_TRUNK_TUNE_RESULT_FAILED);
            assert(dsd_engine_channel_scan_pending(opts, state) == 0);
        } else {
            tune_result = DSD_TRUNK_TUNE_RESULT_FAILED;
            assert(dsd_engine_channel_scan_step(opts, state) == -1);
        }
        /* Row 1 is avoided, so the step tried row 2 ("Depot") and moved the cursor past it. */
        assert(state->lcn_freq_roll == 3);
        assert(dsd_state_lcn_heard_row(state) == 0 && dsd_engine_channel_scan_on_air_row(state) == 0);
        assert(strcmp(row_named(opts, state), "Mall") == 0);

        /* The next step lands row 0 again (wrapping), and the one after it row 2: each landing is the row heard. */
        tune_result = DSD_TRUNK_TUNE_RESULT_OK;
        assert(dsd_engine_channel_scan_step(opts, state) == 1);
        assert(state->lcn_freq_roll == 1 && dsd_state_lcn_heard_row(state) == 0);
        tune_result = DSD_TRUNK_TUNE_RESULT_OK;
        assert(dsd_engine_channel_scan_step(opts, state) == 1);
        assert(state->lcn_freq_roll == 3 && dsd_state_lcn_heard_row(state) == 2);
        assert(strcmp(row_named(opts, state), "Depot") == 0);
        typed_pause_fixture_free(opts, state);
    }
}

/* Issue #666 (review gate G1): the first typed step, refused at once or after it was pending, on a list no row has
   landed on. The refusal moved the cursor past row 0, and with no row recorded the row heard fell back to the row
   before the cursor: row 0, never tuned, which named the calls. There is no row heard until a row lands. */
static void
test_typed_first_refusal_names_no_row(void) {
    for (int late = 0; late <= 1; late++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
        assert(opts && state);
        typed_pause_fixture(opts, state);
        dsd_state_lcn_nav_reset(state);
        if (late) {
            tune_result = DSD_TRUNK_TUNE_RESULT_PENDING;
            assert(dsd_engine_channel_scan_step(opts, state) == 0);
            dsd_trunk_tuning_request_publish(request, DSD_TRUNK_TUNE_RESULT_FAILED);
            assert(dsd_engine_channel_scan_pending(opts, state) == 0);
        } else {
            tune_result = DSD_TRUNK_TUNE_RESULT_FAILED;
            assert(dsd_engine_channel_scan_step(opts, state) == -1);
        }
        assert(state->lcn_freq_roll == 1);
        assert(dsd_state_lcn_heard_row(state) == -1 && dsd_engine_channel_scan_on_air_row(state) == -1);
        assert(strcmp(row_named(opts, state), "") == 0);

        /* Row 1 is avoided: the next step lands row 2, the row heard from then on. */
        tune_result = DSD_TRUNK_TUNE_RESULT_OK;
        assert(dsd_engine_channel_scan_step(opts, state) == 1);
        assert(state->lcn_freq_roll == 3 && dsd_state_lcn_heard_row(state) == 2);
        assert(strcmp(row_named(opts, state), "Depot") == 0);
        typed_pause_fixture_free(opts, state);
    }
}

/* Issue #666: a typed -Y list laid out on distinct frequencies, so each step shows the row it picked: North 151 MHz,
   East 152 MHz, a placeholder, West 154 MHz and, on West's frequency, "West P25", a row of another mode (rows that
   share a frequency are kept: each may run another mode, options or keys). No row has landed yet. */
static const long k_walk_hz[] = {151000000, 152000000, 0, 154000000, 154000000};

static void
typed_walk_fixture(dsd_opts* opts, dsd_state* state) {
    static const char* const k_names[] = {"North", "East", NULL, "West", "West P25"};
    opts->scanner_mode = 1;
    opts->audio_in_type = AUDIO_IN_WAV;
    opts->wav_sample_rate = 48000;
    state->samplesPerSymbol = 10;
    state->lcn_freq_count = 5;
    for (int row = 0; row < 5; row++) {
        *dsd_state_trunk_lcn_slot(state, row) = k_walk_hz[row];
        assert(dsd_channel_mode_set(state, row, row == 4 ? DSD_SCAN_MODE_P25 : DSD_SCAN_MODE_DMR) == 0);
        if (k_names[row]) {
            assert(dsd_state_trunk_lcn_name_set(state, (size_t)row, k_names[row]) == 0);
        }
    }
    dsd_state_lcn_nav_reset(state);
    expected_nxdn = 0;
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
}

static void
typed_walk_fixture_free(dsd_opts* opts, dsd_state* state) {
    typed_pause_fixture_free(opts, state);
    expected_tune_hz = 150000000;
}

/* One manual step in direction @p dir that must ask for row @p row's frequency. */
static int
typed_walk_step(dsd_opts* opts, dsd_state* state, int dir, int row) {
    expected_tune_hz = k_walk_hz[row];
    const int tunes_before = tunes;
    const int result = dsd_engine_channel_scan_step_manual_dir(opts, state, dir);
    assert(tunes == tunes_before + 1);
    return result;
}

/* Issue #666: Previous on a typed list walks the rows backward: from the last row on first use, then from the row
   heard, skipping the placeholder, keeping both rows on one frequency, and wrapping. Next and the timed step carry on
   forward from where it landed. */
static void
test_typed_previous_walks_back(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    typed_walk_fixture(opts, state);
    assert(typed_walk_step(opts, state, -1, 4) == 1);
    assert(state->lcn_freq_roll == 5 && dsd_state_lcn_heard_row(state) == 4);
    assert(strcmp(row_named(opts, state), "West P25") == 0);
    assert(typed_walk_step(opts, state, -1, 3) == 1);
    assert(state->lcn_freq_roll == 4 && dsd_state_lcn_heard_row(state) == 3);
    assert(strcmp(row_named(opts, state), "West") == 0);
    assert(typed_walk_step(opts, state, -1, 1) == 1); /* past the placeholder */
    assert(state->lcn_freq_roll == 2 && dsd_state_lcn_heard_row(state) == 1);
    assert(typed_walk_step(opts, state, -1, 0) == 1);
    assert(typed_walk_step(opts, state, -1, 4) == 1); /* wrapping */
    assert(state->lcn_freq_roll == 5 && dsd_state_lcn_heard_row(state) == 4);
    /* Next goes on forward from there (the cursor wraps to row 0), and so does the timed step. */
    assert(typed_walk_step(opts, state, 1, 0) == 1);
    assert(state->lcn_freq_roll == 1 && dsd_state_lcn_heard_row(state) == 0);
    expected_tune_hz = k_walk_hz[1];
    assert(dsd_engine_channel_scan_step(opts, state) == 1);
    assert(state->lcn_freq_roll == 2 && dsd_state_lcn_heard_row(state) == 1);
    /* An avoided row is skipped. */
    assert(dsd_state_trunk_lcn_avoid_set(state, 0, 1) == 0);
    assert(typed_walk_step(opts, state, -1, 4) == 1);
    typed_walk_fixture_free(opts, state);
}

/* Issue #666: a Previous whose row is refused, at once or after it was pending, keeps the cursor and the row heard
   (and so the label); the next Previous goes on from the refused row, past it. A deferral retries the same row. Any
   forward step -- Next, or the timed step -- starts from the cursor again, dropping the retry. */
static void
test_typed_previous_refusal_keeps_the_cursor(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    typed_walk_fixture(opts, state);
    state->lcn_freq_roll = 1;
    assert(typed_walk_step(opts, state, 1, 1) == 1);
    assert(state->lcn_freq_roll == 2 && dsd_state_lcn_heard_row(state) == 1);

    tune_result = DSD_TRUNK_TUNE_RESULT_DEFERRED;
    assert(typed_walk_step(opts, state, -1, 0) == -1);
    assert(state->lcn_freq_roll == 2 && dsd_state_lcn_back_retry_row(state) == -1);
    tune_result = DSD_TRUNK_TUNE_RESULT_FAILED;
    assert(typed_walk_step(opts, state, -1, 0) == -1); /* the deferred row, retried */
    assert(state->lcn_freq_roll == 2 && dsd_state_lcn_heard_row(state) == 1);
    assert(dsd_state_lcn_back_retry_row(state) == 0 && strcmp(row_named(opts, state), "East") == 0);
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    assert(typed_walk_step(opts, state, -1, 4) == 1); /* past the refused row, wrapping */
    assert(state->lcn_freq_roll == 5 && dsd_state_lcn_heard_row(state) == 4);
    assert(dsd_state_lcn_back_retry_row(state) == -1);

    /* Pending, then refused late: the same. */
    tune_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    assert(typed_walk_step(opts, state, -1, 3) == 0);
    assert(state->lcn_freq_roll == 5 && dsd_engine_channel_scan_waiting(state));
    dsd_trunk_tuning_request_publish(request, DSD_TRUNK_TUNE_RESULT_FAILED);
    assert(dsd_engine_channel_scan_pending(opts, state) == 0);
    assert(state->lcn_freq_roll == 5 && dsd_state_lcn_heard_row(state) == 4);
    assert(dsd_state_lcn_back_retry_row(state) == 3 && strcmp(row_named(opts, state), "West P25") == 0);

    /* The timed step goes forward from the cursor and drops the retry. */
    tune_result = DSD_TRUNK_TUNE_RESULT_FAILED;
    expected_tune_hz = k_walk_hz[0];
    assert(dsd_engine_channel_scan_step(opts, state) == -1);
    assert(state->lcn_freq_roll == 1 && dsd_state_lcn_back_retry_row(state) == -1);
    /* So does Next: a refused Previous, then a refused Next, then Previous starts before the row heard again. */
    assert(typed_walk_step(opts, state, -1, 3) == -1);
    assert(dsd_state_lcn_back_retry_row(state) == 3);
    assert(typed_walk_step(opts, state, 1, 1) == -1);
    assert(state->lcn_freq_roll == 2 && dsd_state_lcn_back_retry_row(state) == -1);
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    assert(typed_walk_step(opts, state, -1, 3) == 1);
    assert(state->lcn_freq_roll == 4 && dsd_state_lcn_heard_row(state) == 3);
    typed_walk_fixture_free(opts, state);
}

/* Issue #697 (typed lists): a channel a site announces while a row's tune is pending
   (dsd_state_set_trunk_chan_freq(), which the protocols' channel learning runs) moves the learned map, not the list, so
   the row is still the scan's: a late success lands it, and a late refusal is still that row's, the one the next
   Previous retries. */
static void
test_typed_pending_row_outlives_a_learned_channel(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    typed_walk_fixture(opts, state);
    state->lcn_freq_roll = 1;
    assert(typed_walk_step(opts, state, 1, 1) == 1);
    assert(state->lcn_freq_roll == 2 && dsd_state_lcn_heard_row(state) == 1);

    tune_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    assert(typed_walk_step(opts, state, -1, 0) == 0);
    const uint64_t list_rev = state->lcn_list_rev;
    dsd_state_set_trunk_chan_freq(state, 0x1005U, 851062500L);
    assert(state->lcn_list_rev == list_rev);
    dsd_trunk_tuning_request_publish(request, DSD_TRUNK_TUNE_RESULT_OK);
    assert(dsd_engine_channel_scan_pending(opts, state) == 0);
    assert(state->lcn_freq_roll == 1 && dsd_state_lcn_heard_row(state) == 0);
    assert(dsd_engine_channel_scan_on_air_row(state) == 0 && strcmp(row_named(opts, state), "North") == 0);

    assert(typed_walk_step(opts, state, -1, 4) == 0); /* wrapping */
    dsd_state_set_trunk_chan_freq(state, 0x1006U, 851075000L);
    dsd_trunk_tuning_request_publish(request, DSD_TRUNK_TUNE_RESULT_FAILED);
    assert(dsd_engine_channel_scan_pending(opts, state) == 0);
    assert(state->lcn_freq_roll == 1 && dsd_state_lcn_heard_row(state) == 0);
    assert(dsd_state_lcn_back_retry_row(state) == 4);
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    typed_walk_fixture_free(opts, state);

    /* A row that landed and is owed a restage the tuner defers is the row on air (issue #666, G4) while the row heard
       stays the one before, and still is after a learned channel. */
    opts = (dsd_opts*)calloc(1, sizeof(*opts));
    state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    typed_walk_fixture(opts, state);
    state->lcn_freq_roll = 3;
    assert(typed_walk_step(opts, state, 1, 3) == 1);
    tune_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    assert(typed_walk_step(opts, state, -1, 1) == 0);
    assert(dsd_scan_mode_suspend(opts, state));
    opts->inverted_dmr = !opts->inverted_dmr;
    (void)dsd_scan_mode_resume(opts, state);
    dsd_trunk_tuning_request_publish(request, DSD_TRUNK_TUNE_RESULT_OK);
    assert(dsd_engine_channel_scan_pending(opts, state) == 1); /* landed, owed a restage */
    tune_result = DSD_TRUNK_TUNE_RESULT_DEFERRED;
    assert(dsd_engine_channel_scan_pending(opts, state) == 0);
    assert(dsd_engine_channel_scan_on_air_row(state) == 1 && dsd_state_lcn_heard_row(state) == 3);
    dsd_state_set_trunk_chan_freq(state, 0x1007U, 851087500L);
    assert(dsd_engine_channel_scan_on_air_row(state) == 1 && strcmp(row_named(opts, state), "West") == 0);
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    typed_walk_fixture_free(opts, state);
}

/* A typed resume whose tune to row 3 (154 MHz) is pending when the list under it changes (@p shrink: a shorter list
   leaves row 3 out; else row 3 is rewritten in place to 155 MHz), then fails late: the toast names the frequency the
   tune went to, without reading a row that is gone or holds another frequency now. */
static void
typed_resume_fails_after_its_row_changed(int shrink) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    typed_walk_fixture(opts, state);
    state->lcn_freq_roll = 1;
    assert(typed_walk_step(opts, state, 1, 1) == 1);
    (void)dsd_engine_channel_scan_pause(opts, state, 0);
    tune_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    expected_tune_hz = k_walk_hz[3]; /* past the placeholder */
    assert(dsd_engine_channel_scan_resume(opts, state) == DSD_SCAN_RESUME_PENDING);
    if (shrink) {
        dsd_state_trunk_lcn_replace_begin(state);
        *dsd_state_trunk_lcn_slot(state, 3) = 0;
        *dsd_state_trunk_lcn_slot(state, 4) = 0;
        state->lcn_freq_count = 3;
    } else {
        assert(dsd_state_trunk_lcn_freq_write(state, 3, 155000000L) == 0);
    }
    dsd_trunk_tuning_request_publish(request, DSD_TRUNK_TUNE_RESULT_FAILED);
    state->ui_msg[0] = '\0';
    assert(dsd_engine_channel_scan_pending(opts, state) == 0);
    if (strcmp(state->ui_msg, "Scan stays paused: tune to 154.000000 MHz failed") != 0) {
        DSD_FPRINTF(stderr, "resume failure after %s: toast \"%s\"\n", shrink ? "a shorter list" : "a rewrite",
                    state->ui_msg);
    }
    assert(strcmp(state->ui_msg, "Scan stays paused: tune to 154.000000 MHz failed") == 0);
    assert(opts->scanner_mode == 0 && state->lcn_scan_paused == 1 && state->lcn_scan_resume_pending == 0);
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    typed_walk_fixture_free(opts, state);
}

/* Issue #697: a failed resume's toast names the frequency its tune went to, also when its row left the list or was
   rewritten while the tune was pending (it read the row again, which a shorter list left out of range). */
static void
test_typed_resume_failure_names_the_frequency_tuned(void) {
    typed_resume_fails_after_its_row_changed(1);
    typed_resume_fails_after_its_row_changed(0);
}

/* Issue #697: an in-place write to a typed row (dsd_state_trunk_lcn_freq_write(), which keeps the list revision, as
   #672's contract says) makes the row another channel. A tune staged for its old frequency lands nothing, a late
   refusal of it is no refusal of the row now listed, and a landed row rewritten in place is no longer the row on air:
   the row heard stands in, as the untyped step's frequency check has it. */
static void
test_typed_row_rewritten_in_place_is_another_channel(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    typed_walk_fixture(opts, state);
    state->lcn_freq_roll = 1;
    assert(typed_walk_step(opts, state, 1, 1) == 1);
    assert(state->lcn_freq_roll == 2 && dsd_state_lcn_heard_row(state) == 1);

    tune_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    assert(typed_walk_step(opts, state, -1, 0) == 0);
    const uint64_t list_rev = state->lcn_list_rev;
    assert(dsd_state_trunk_lcn_freq_write(state, 0, 151500000L) == 0 && state->lcn_list_rev == list_rev);
    dsd_trunk_tuning_request_publish(request, DSD_TRUNK_TUNE_RESULT_OK);
    assert(dsd_engine_channel_scan_pending(opts, state) == 0 && !dsd_engine_channel_scan_waiting(state));
    assert(state->lcn_freq_roll == 2 && dsd_state_lcn_heard_row(state) == 1 && state->scan_row_index == 1);
    assert(dsd_engine_channel_scan_on_air_row(state) == 1 && strcmp(row_named(opts, state), "East") == 0);

    assert(dsd_state_trunk_lcn_freq_write(state, 0, k_walk_hz[0]) == 0);
    assert(typed_walk_step(opts, state, -1, 0) == 0);
    assert(dsd_state_trunk_lcn_freq_write(state, 0, 151500000L) == 0);
    dsd_trunk_tuning_request_publish(request, DSD_TRUNK_TUNE_RESULT_FAILED);
    assert(dsd_engine_channel_scan_pending(opts, state) == 0);
    assert(dsd_state_lcn_back_retry_row(state) == -1);
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    typed_walk_fixture_free(opts, state);

    /* A landed row owed a deferred restage is the row on air while the row heard is the one before, until it is
       rewritten in place. */
    opts = (dsd_opts*)calloc(1, sizeof(*opts));
    state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    typed_walk_fixture(opts, state);
    state->lcn_freq_roll = 3;
    assert(typed_walk_step(opts, state, 1, 3) == 1);
    tune_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    assert(typed_walk_step(opts, state, -1, 1) == 0);
    assert(dsd_scan_mode_suspend(opts, state));
    opts->inverted_dmr = !opts->inverted_dmr;
    (void)dsd_scan_mode_resume(opts, state);
    dsd_trunk_tuning_request_publish(request, DSD_TRUNK_TUNE_RESULT_OK);
    assert(dsd_engine_channel_scan_pending(opts, state) == 1); /* landed, owed a restage */
    tune_result = DSD_TRUNK_TUNE_RESULT_DEFERRED;
    assert(dsd_engine_channel_scan_pending(opts, state) == 0);
    assert(dsd_engine_channel_scan_on_air_row(state) == 1 && dsd_state_lcn_heard_row(state) == 3);
    assert(dsd_state_trunk_lcn_freq_write(state, 1, 152500000L) == 0);
    assert(dsd_engine_channel_scan_on_air_row(state) == 3);
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    typed_walk_fixture_free(opts, state);
}

/* Issue #666 (G4): a Previous whose row lands but is restaged (a setting it was prepared from changed while it was
   outstanding) stays that Previous's: the row on air (Avoid's) is the landed row, frames stay gated until a commit,
   and the row heard stays the one before. A restage the tuner defers leaves nothing outstanding, so the next Previous
   reselects the same row and commits it; one the tuner refuses keeps the cursor and leaves the row to retry, as a
   Previous's own refusal does. A Next in between starts from the cursor instead. */
static void
test_typed_previous_restaged(void) {
    for (int variant = 0; variant < 3; variant++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
        assert(opts && state);
        typed_walk_fixture(opts, state);
        state->lcn_freq_roll = 3;
        assert(typed_walk_step(opts, state, 1, 3) == 1);
        assert(state->lcn_freq_roll == 4 && dsd_state_lcn_heard_row(state) == 3);

        tune_result = DSD_TRUNK_TUNE_RESULT_PENDING;
        assert(typed_walk_step(opts, state, -1, 1) == 0);
        assert(dsd_scan_mode_suspend(opts, state));
        opts->inverted_dmr = !opts->inverted_dmr;
        (void)dsd_scan_mode_resume(opts, state);
        dsd_trunk_tuning_request_publish(request, DSD_TRUNK_TUNE_RESULT_OK);
        assert(dsd_engine_channel_scan_pending(opts, state) == 1); /* landed, owed a restage */
        tune_result = variant == 2 ? DSD_TRUNK_TUNE_RESULT_FAILED : DSD_TRUNK_TUNE_RESULT_DEFERRED;
        assert(dsd_engine_channel_scan_pending(opts, state) == 0);
        assert(!dsd_engine_channel_scan_waiting(state) && dsd_engine_channel_scan_on_air_row(state) == 1);
        assert(state->lcn_freq_roll == 4 && dsd_state_lcn_heard_row(state) == 3);
        assert(strcmp(row_named(opts, state), "West") == 0);
        state->synctype = DSD_SYNC_DMR_BS_DATA_POS;
        assert(dsd_engine_channel_scan_service_sync(opts, state) == 0 && state->synctype == DSD_SYNC_NONE);
        tune_result = DSD_TRUNK_TUNE_RESULT_OK;
        if (variant == 2) {
            /* Refused at the restage: the row is the one to retry, so the next Previous goes past it. */
            assert(dsd_state_lcn_back_retry_row(state) == 1);
            assert(typed_walk_step(opts, state, -1, 0) == 1);
            assert(state->lcn_freq_roll == 1 && dsd_state_lcn_heard_row(state) == 0);
        } else if (variant == 1) {
            /* Next instead: forward from the cursor. */
            assert(typed_walk_step(opts, state, 1, 4) == 1);
            assert(state->lcn_freq_roll == 5 && dsd_state_lcn_heard_row(state) == 4);
        } else {
            assert(dsd_state_lcn_back_retry_row(state) == -1);
            assert(typed_walk_step(opts, state, -1, 1) == 1);
            assert(state->lcn_freq_roll == 2 && dsd_state_lcn_heard_row(state) == 1);
            assert(strcmp(row_named(opts, state), "East") == 0);
        }
        assert(dsd_engine_channel_scan_service_sync(opts, state) == 1);
        typed_walk_fixture_free(opts, state);
    }
}

/* An untyped list resumes through the untyped step's entry (ENGINE_NO_CARRIER_RESET drives the real one): the first
   row from the kept cursor with a frequency, after the manual call ends; landed, pending or refused as it answers. */
static void
test_untyped_resume_results(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    opts->scanner_mode = 1;
    opts->audio_in_type = AUDIO_IN_WAV;
    state->lcn_freq_count = 3;
    *dsd_state_trunk_lcn_slot(state, 0) = *dsd_state_trunk_lcn_slot(state, 2) = 150000000;
    state->lcn_freq_roll = 1; /* row 1 is a placeholder: a resume skips it */
    (void)dsd_engine_channel_scan_pause(opts, state, 0);
    open_manual_call(state);
    g_untyped_enter_calls = 0;
    g_untyped_enter_result = DSD_UNTYPED_STEP_FAILED_MOVED;
    assert(dsd_engine_channel_scan_resume(opts, state) == DSD_SCAN_RESUME_REFUSED);
    assert(g_untyped_enter_row == 2 && g_untyped_enter_saw_open_call == 0 && state->lcn_scan_paused == 1);
    assert(state->lcn_scan_resume_pending == 0 && opts->scanner_mode == 0 && state->lcn_freq_roll == 1);
    g_untyped_enter_result = DSD_UNTYPED_STEP_PENDING;
    assert(dsd_engine_channel_scan_resume(opts, state) == DSD_SCAN_RESUME_PENDING);
    assert(state->lcn_scan_resume_pending == 1 && opts->scanner_mode == 0 && state->lcn_scan_paused == 1);
    assert(dsd_engine_channel_scan_resume(opts, state) == DSD_SCAN_RESUME_PENDING && g_untyped_enter_calls == 2);
    (void)dsd_engine_channel_scan_pause(opts, state, 0);
    g_untyped_enter_result = DSD_UNTYPED_STEP_OK;
    assert(dsd_engine_channel_scan_resume(opts, state) == DSD_SCAN_RESUME_LANDED);
    assert(opts->scanner_mode == 1 && state->lcn_scan_paused == 0 && state->operator_tuned == 0);
    assert(state->lcn_freq_roll == 3 && state->lcn_scan_resume_pending == 0);
    /* Not paused: nothing to resume. A running scan is left alone; a refusal says why. */
    assert(dsd_engine_channel_scan_resume(opts, state) == DSD_SCAN_RESUME_LANDED && g_untyped_enter_calls == 3);
    opts->scanner_mode = 0;
    state->ui_msg[0] = '\0';
    assert(dsd_engine_channel_scan_resume(opts, state) == DSD_SCAN_RESUME_REFUSED && g_untyped_enter_calls == 3);
    assert(strcmp(state->ui_msg, "Not scanning: no paused scan to resume") == 0);
    opts->trunk_scan_enabled = 1;
    state->ui_msg[0] = '\0';
    assert(dsd_engine_channel_scan_resume(opts, state) == DSD_SCAN_RESUME_REFUSED && g_untyped_enter_calls == 3);
    assert(strcmp(state->ui_msg, "Trunk scan active: conventional scanner unavailable") == 0);
    opts->trunk_scan_enabled = 0;
    dsd_state_trunk_lcn_free(state);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
}

/* The pause app-control installs, which records the return to the monitor (issue #578): called with what the engine
   asks, and pausing as the engine does. */
static int g_pause_hook_calls;
static int g_pause_hook_in_place = -1;
static int g_pause_hook_result;

static int
record_pause_hook(dsd_opts* opts, dsd_state* state, int in_place) {
    g_pause_hook_calls++;
    g_pause_hook_in_place = in_place;
    g_pause_hook_result = dsd_engine_channel_scan_pause(opts, state, in_place);
    return g_pause_hook_result;
}

/* A refused typed resume under an analog session on a radio input asks the front end back onto the configured analog
   monitor, as a leave does, and does it through the pause app-control installs, which records that request for the
   decoder (issue #578): at once, and when the row's tune fails late in the engine loop. */
static void
test_refused_resume_undoes_through_the_pause_hook(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    opts->audio_in_type = AUDIO_IN_RTL;
    state->samplesPerSymbol = 10;
    assert(dsd_apply_decode_mode_preset(DSDCFG_MODE_ANALOG, DSD_DECODE_PRESET_PROFILE_CLI, opts, state) == 0);
    opts->analog_nfm_bandwidth_hz = 12500;
    const dsd_rtl_stream_metrics_hooks hooks = {
        .output_rate_hz = output_rate,
        .apply_demod_profile = record_digital_restore,
        .apply_analog_profile = record_analog_restore,
    };
    dsd_rtl_stream_metrics_hooks_set(&hooks);
    dsd_channel_scan_pause_hook_set(record_pause_hook);
    state->lcn_freq_count = 1;
    *dsd_state_trunk_lcn_slot(state, 0) = 150000000;
    assert(dsd_channel_mode_set(state, 0, DSD_SCAN_MODE_DMR) == 0);
    expected_nxdn = 0;
    opts->scanner_mode = 1;
    (void)dsd_engine_channel_scan_pause(opts, state, 0);
    reset_frontend_records();
    g_pause_hook_calls = 0;
    tune_result = DSD_TRUNK_TUNE_RESULT_FAILED;
    assert(dsd_engine_channel_scan_resume(opts, state) == DSD_SCAN_RESUME_REFUSED);
    assert(g_pause_hook_calls == 1 && g_pause_hook_in_place == 0 && g_pause_hook_result == 1);
    assert(analog_restore_calls == 1 && analog_restore_family == DSD_RX_FAMILY_ANALOG
           && analog_restore_width_hz == 12500);
    assert(opts->analog_only == 1 && state->lcn_scan_paused == 1 && !dsd_scan_mode_configured_view(state));

    /* Late: the row's tune is outstanding, then fails; the engine loop's pass undoes it through the same hook. */
    reset_frontend_records();
    tune_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    assert(dsd_engine_channel_scan_resume(opts, state) == DSD_SCAN_RESUME_PENDING);
    assert(g_pause_hook_calls == 1 && state->lcn_scan_resume_pending == 1);
    dsd_trunk_tuning_request_publish(request, DSD_TRUNK_TUNE_RESULT_FAILED);
    assert(dsd_engine_channel_scan_pending(opts, state) == 0);
    assert(g_pause_hook_calls == 2 && g_pause_hook_in_place == 0 && g_pause_hook_result == 1);
    assert(analog_restore_calls == 1 && analog_restore_width_hz == 12500);
    assert(state->lcn_scan_paused == 1 && state->lcn_scan_resume_pending == 0 && !dsd_scan_mode_configured_view(state));
    dsd_channel_scan_pause_hook_set(NULL);
    dsd_rtl_stream_metrics_hooks_set(NULL);
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    dsd_state_trunk_lcn_free(state);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    tunes = reset_count = 0;
}

/* A typed resume lands only on a row a step can land on (channel_scan_row_reachable()). A row the running scan skips
   at every visit (here an nfm row whose own 20 kHz the 16 kHz DSP rate cannot filter) never blocks it: a resume that
   failed on it would keep its cursor and try it again at every resume. With no other row there is nowhere to resume. */
static void
test_resume_skips_a_row_every_visit_skips(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    opts->scanner_mode = 1;
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->wav_sample_rate = 48000;
    assert(dsd_apply_decode_mode_preset(DSDCFG_MODE_DMR, DSD_DECODE_PRESET_PROFILE_CLI, opts, state) == 0);
    state->samplesPerSymbol = 10;
    state->lcn_freq_count = 3;
    for (int row = 0; row < 3; row++) {
        *dsd_state_trunk_lcn_slot(state, row) = 150000000;
    }
    assert(dsd_channel_mode_set(state, 0, DSD_SCAN_MODE_DMR) == 0);
    assert(dsd_channel_mode_set(state, 1, DSD_SCAN_MODE_NFM) == 0);
    assert(dsd_channel_mode_set(state, 2, DSD_SCAN_MODE_DMR) == 0);
    (void)nfm_row_profile(state, 1, DSD_SCAN_OPT_BANDWIDTH, 20000, 0);
    const dsd_rtl_stream_metrics_hooks hooks = {.output_rate_hz = output_rate};
    dsd_rtl_stream_metrics_hooks_set(&hooks);
    g_scan_dsp_rate_hz = 16000;
    expected_nxdn = 0;
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    assert(dsd_engine_channel_scan_step(opts, state) == 1);
    assert(state->lcn_freq_roll == 1);
    (void)dsd_engine_channel_scan_pause(opts, state, 0);
    const int tunes_before = tunes;
    assert(dsd_engine_channel_scan_resume(opts, state) == DSD_SCAN_RESUME_LANDED);
    assert(tunes == tunes_before + 1 && state->lcn_freq_roll == 3 && state->scan_row_index == 2);

    (void)dsd_engine_channel_scan_pause(opts, state, 0);
    assert(dsd_state_trunk_lcn_avoid_set(state, 0, 1) == 0 && dsd_state_trunk_lcn_avoid_set(state, 2, 1) == 0);
    state->lcn_freq_roll = 1;
    assert(dsd_engine_channel_scan_resume(opts, state) == DSD_SCAN_RESUME_NO_ROW);
    assert(tunes == tunes_before + 1 && state->lcn_scan_paused == 1 && opts->scanner_mode == 0);
    assert(strcmp(state->ui_msg, "Scan stays paused: no scan channel to resume on") == 0);
    g_scan_dsp_rate_hz = 0;
    dsd_rtl_stream_metrics_hooks_set(NULL);
    dsd_engine_channel_scan_leave(opts, state);
    dsd_scan_keys_leave(state);
    dsd_state_trunk_lcn_free(state);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    tunes = reset_count = 0;
}

/* Issue #644: the typed list on distinct frequencies (typed_walk_fixture()), loaded by the user, running and landed on
   North (row 0). West (row 3) carries keys of its own, so its staging captures the session's keyring, which holds a
   key. */
static void
typed_goto_fixture(dsd_opts* opts, dsd_state* state) {
    typed_walk_fixture(opts, state);
    state->rkey_array[3] = 777;
    state->rkey_array_loaded[3] = 1;
    DSD_SNPRINTF(opts->chan_in_file, sizeof opts->chan_in_file, "%s", "channels.csv");
    dsd_key_set keys = {0};
    keys.present = 1;
    keys.scalars.R = keys.scalars.RR = 0x3333ULL;
    assert(dsd_state_trunk_lcn_keys_set(state, 3, &keys) == 0);
    state->lcn_freq_roll = 0;
    assert(typed_walk_step(opts, state, 1, 0) == 1);
    assert(dsd_engine_channel_scan_row_confirmed(state, 0) && state->lcn_scan_hold == 0);
}

/* A go-to of @p row (its frequency the one the next tune must ask for). */
static dsd_scan_goto_result
typed_goto(dsd_opts* opts, dsd_state* state, int row) {
    expected_tune_hz = k_walk_hz[row];
    return dsd_engine_channel_scan_goto_row(opts, state, row);
}

/* The scan holds row @p row, marked an entry hold, as the row committed. */
static int
typed_entry_held_on(const dsd_state* state, int row) {
    return state->lcn_scan_hold == 1U && state->lcn_scan_entry_hold == 1U && state->scan_row_index == row
           && state->lcn_freq_roll == row + 1 && dsd_state_lcn_heard_row(state) == row
           && !dsd_engine_channel_scan_entry_pending(state);
}

/* Whether the scan kept a failure of an entry to -Y row @p row coming to @p result, named as the row is (its label,
   else "row N"), for app-control to name once (dsd_engine_scan_entry_take_failure()); @p row -1 for none kept. Takes it
   either way. */
static int
entry_failure_taken(dsd_state* state, int row, dsd_scan_goto_result result) {
    dsd_scan_entry_failure_t failed;
    DSD_MEMSET(&failed, 0, sizeof failed);
    const int took = dsd_engine_scan_entry_take_failure(state, &failed);
    if (row < 0) {
        return !took;
    }
    const char* name = dsd_state_trunk_lcn_name_get(state, (size_t)row);
    char want[64];
    DSD_SNPRINTF(want, sizeof want, "%s", name && name[0] ? name : "");
    if (!want[0]) {
        DSD_SNPRINTF(want, sizeof want, "row %d", row + 1);
    }
    return took && failed.scanner == DSD_SCAN_ENTRY_CHANNEL && failed.row == row && failed.result == result
           && strcmp(failed.label, want) == 0 && !dsd_engine_scan_entry_take_failure(state, NULL);
}

/* Issue #644 D1: a frequency typed by hand that is a row of a running typed list sends the scan to that row (a step
   to it, after which the scan goes on from it) and holds it there, marked an entry hold, once its tune lands. A row
   already confirmed on air is only held; one whose landing was forgotten since (a step's refused tune) is tuned
   again, though the receiver is still on it. */
static void
test_typed_goto_lands_and_holds(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    typed_goto_fixture(opts, state);
    const int tunes_before = tunes;
    assert(typed_goto(opts, state, 3) == DSD_SCAN_GOTO_HOLDING);
    assert(tunes == tunes_before + 1 && typed_entry_held_on(state, 3));
    assert(strcmp(row_named(opts, state), "West") == 0 && dsd_engine_channel_scan_row_confirmed(state, 3));
    assert(dsd_engine_channel_scan_hold_keeps_row(state));

    /* On air already: the hold only. */
    dsd_engine_channel_scan_entry_release(opts, state);
    assert(state->lcn_scan_hold == 0U && state->lcn_scan_entry_hold == 0U);
    assert(typed_goto(opts, state, 3) == DSD_SCAN_GOTO_HOLDING);
    assert(tunes == tunes_before + 1 && typed_entry_held_on(state, 3));

    /* Next's tune refused: the receiver stays on West, whose landing it forgot, so a go-to tunes West again. */
    dsd_engine_channel_scan_entry_release(opts, state);
    tune_result = DSD_TRUNK_TUNE_RESULT_FAILED;
    assert(typed_walk_step(opts, state, 1, 4) == -1);
    assert(dsd_engine_channel_scan_on_air_row(state) == 3 && !dsd_engine_channel_scan_row_confirmed(state, 3));
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    assert(typed_goto(opts, state, 3) == DSD_SCAN_GOTO_HOLDING);
    assert(tunes == tunes_before + 3 && typed_entry_held_on(state, 3));
    typed_walk_fixture_free(opts, state);
}

/* Issue #644: a go-to refused or deferred before any backend moved leaves the receiver on the row landed, which stays
   confirmed on air; one refused after a leg moved does not. */
static void
test_typed_goto_refused_keeps_the_row_on_air(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    typed_goto_fixture(opts, state);
    tune_result = DSD_TRUNK_TUNE_RESULT_FAILED;
    assert(typed_goto(opts, state, 3) == DSD_SCAN_GOTO_REFUSED && dsd_engine_channel_scan_row_confirmed(state, 0));
    tune_result = DSD_TRUNK_TUNE_RESULT_DEFERRED;
    assert(typed_goto(opts, state, 3) == DSD_SCAN_GOTO_DEFERRED && dsd_engine_channel_scan_row_confirmed(state, 0));
    tune_result = DSD_TRUNK_TUNE_RESULT_FAILED;
    g_tune_moved = 1;
    assert(typed_goto(opts, state, 3) == DSD_SCAN_GOTO_REFUSED && !dsd_engine_channel_scan_row_confirmed(state, 0));
    g_tune_moved = 0;
    assert(state->lcn_scan_hold == 0U && state->lcn_scan_entry_hold == 0U);
    typed_walk_fixture_free(opts, state);
}

/* Issue #644: a go-to's row whose settings change while its tune is outstanding (a session edit of West's squelch)
   lands, restages under a new request, and is still the entry's row: its landing holds it. */
static void
test_typed_goto_restaged_landing_holds(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    typed_goto_fixture(opts, state);
    tune_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    assert(typed_goto(opts, state, 3) == DSD_SCAN_GOTO_PENDING);
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    dsd_scan_row_edit_value value;
    DSD_MEMSET(&value, 0, sizeof value);
    value.squelch_db = -45;
    assert(dsd_engine_channel_scan_edit_row(opts, state, state->scan_row_session, 3, DSD_SCAN_ROW_FIELD_SQUELCH,
                                            DSD_SCAN_ROW_EDIT_SET, &value, NULL)
           == DSD_SCAN_ROW_EDIT_STORED);
    const uint64_t first = request;
    dsd_trunk_tuning_request_publish(first, DSD_TRUNK_TUNE_RESULT_OK);
    assert(dsd_engine_channel_scan_pending(opts, state) == 1); /* landed, owed a restage */
    assert(state->lcn_scan_hold == 0U && dsd_engine_channel_scan_entry_pending(state));
    assert(dsd_engine_channel_scan_pending(opts, state) == 0 && request != first);
    assert(typed_entry_held_on(state, 3));
    typed_walk_fixture_free(opts, state);
}

/* Issue #644: a go-to of a row whose tune is already outstanding in this scan -- a second go-to while the first one's
   tune is in flight, or one over Next's tune of that row -- tunes nothing again: the entry waits on that tune, and its
   landing holds the row, as the trunk scan's go-to waits on a park in flight. */
static void
test_typed_goto_waits_on_the_tune_in_flight(void) {
    for (int over_next = 0; over_next <= 1; over_next++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
        assert(opts && state);
        typed_goto_fixture(opts, state);
        const int row = over_next ? 1 : 3;
        tune_result = DSD_TRUNK_TUNE_RESULT_PENDING;
        if (over_next) {
            assert(typed_walk_step(opts, state, 1, 1) == 0);
            assert(!dsd_engine_channel_scan_entry_pending(state));
        } else {
            assert(typed_goto(opts, state, row) == DSD_SCAN_GOTO_PENDING);
        }
        tune_result = DSD_TRUNK_TUNE_RESULT_OK;
        const int tunes_before = tunes;
        const uint64_t first = request;
        assert(typed_goto(opts, state, row) == DSD_SCAN_GOTO_PENDING);
        assert(typed_goto(opts, state, row) == DSD_SCAN_GOTO_PENDING);
        assert(tunes == tunes_before && request == first);
        assert(dsd_engine_channel_scan_entry_pending(state) && state->lcn_scan_hold == 0U);
        dsd_trunk_tuning_request_publish(first, DSD_TRUNK_TUNE_RESULT_OK);
        assert(dsd_engine_channel_scan_pending(opts, state) == 0);
        assert(tunes == tunes_before && typed_entry_held_on(state, row));
        typed_walk_fixture_free(opts, state);
    }
}

/* Issue #644: the typed list's own timed step to East still pending, then East typed: the entry waits on the step's
   attempt, with no second tune (here a second one would be deferred), and the step's landing holds East. */
static void
test_typed_goto_joins_the_pending_timed_step(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    typed_goto_fixture(opts, state);
    tune_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    expected_tune_hz = k_walk_hz[1];
    assert(dsd_engine_channel_scan_step(opts, state) == 0 && dsd_engine_channel_scan_waiting(state));
    const int tunes_before = tunes;
    const uint64_t step = request;
    tune_result = DSD_TRUNK_TUNE_RESULT_DEFERRED;
    assert(typed_goto(opts, state, 1) == DSD_SCAN_GOTO_PENDING);
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    assert(tunes == tunes_before && request == step && dsd_engine_channel_scan_entry_pending(state));
    /* The rotation's next pass while the step is still pending only services it: no second step cancels the entry. */
    assert(dsd_engine_channel_scan_step(opts, state) == 0);
    assert(tunes == tunes_before && request == step && dsd_engine_channel_scan_entry_pending(state));
    dsd_trunk_tuning_request_publish(step, DSD_TRUNK_TUNE_RESULT_OK);
    assert(dsd_engine_channel_scan_pending(opts, state) == 0);
    assert(typed_entry_held_on(state, 1));
    typed_walk_fixture_free(opts, state);
}

/* Issue #644: the timed step to East still pending when the stream restarts, the decoder not having taken the failure
   the stop gave its tune: that attempt is dead, so East typed before the next service never waits on it, but tunes
   East afresh, whose landing holds it. */
static void
test_typed_goto_never_joins_a_dead_attempt(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    typed_goto_fixture(opts, state);
    opts->rtlsdr_center_freq = (uint32_t)k_walk_hz[0];
    tune_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    expected_tune_hz = k_walk_hz[1];
    assert(dsd_engine_channel_scan_step(opts, state) == 0 && dsd_engine_channel_scan_waiting(state));
    const uint64_t step = request;
    dsd_engine_channel_scan_stream_stopping(opts, state);
    dsd_trunk_tuning_request_publish(step, DSD_TRUNK_TUNE_RESULT_FAILED); /* the stop fails the tune it queued */
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    const int tunes_before = tunes;
    assert(typed_goto(opts, state, 1) == DSD_SCAN_GOTO_HOLDING);
    assert(tunes == tunes_before + 1 && request != step && typed_entry_held_on(state, 1));
    assert(dsd_engine_channel_scan_pending(opts, state) == 0 && typed_entry_held_on(state, 1));
    assert(entry_failure_taken(state, -1, DSD_SCAN_GOTO_REFUSED));
    typed_walk_fixture_free(opts, state);
}

/* Issue #644: a running typed list with an entry waiting on West that names no attempt, or one no longer outstanding
   (set so directly): the next service ends it, its failure kept for the toast, so nothing is left waiting. */
static void
typed_entry_waiting_on_nothing_case(uint64_t intent_request) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    typed_goto_fixture(opts, state);
    (void)dsd_engine_scan_entry_take_failure(state, NULL);
    dsd_engine_scan_entry_intent_set(state, 3, intent_request);
    assert(dsd_engine_channel_scan_entry_pending(state));
    (void)dsd_engine_channel_scan_pending(opts, state);
    assert(!dsd_engine_channel_scan_entry_pending(state));
    assert(entry_failure_taken(state, 3, DSD_SCAN_GOTO_REFUSED));
    typed_walk_fixture_free(opts, state);
}

/* A restart (issue #644): the stream stops, the scan noting the attempt that may still land, and the stop fails the
   request @p queued it had queued (0 for none); the new stream then opens on the radio source the stopped one ran, its
   centre @p reopen_hz. */
static void
typed_restart(dsd_opts* opts, dsd_state* state, uint64_t queued, uint32_t reopen_hz) {
    opts->audio_in_type = AUDIO_IN_RTL;
    state->rtl_ctx = (struct RtlSdrContext*)(void*)state;
    state->carrier_source_key = 1U;
    dsd_engine_channel_scan_stream_stopping(opts, state);
    if (queued != 0U) {
        dsd_trunk_tuning_request_publish(queued, DSD_TRUNK_TUNE_RESULT_FAILED);
    }
    opts->rtlsdr_center_freq = reopen_hz;
    dsd_engine_channel_scan_stream_reopened(opts, state, 1);
    state->rtl_ctx = NULL;
    opts->audio_in_type = AUDIO_IN_WAV;
}

/* Issue #644: a restart while the timed step's tune of East is pending, its timeout having cached East's frequency as
   the centre: the new stream opens on East, so the receiver is there, and the next service tunes East again with its
   own profile (the new stream opened on what ran before the stop) and commits it, whatever the stop published. With
   @p elsewhere the new stream opens somewhere else (a centre set since): the stop's failure ends
   the step as before, and nothing puts any centre back. */
static void
typed_restart_over_a_pending_step_case(int elsewhere) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    typed_goto_fixture(opts, state);
    opts->rtlsdr_center_freq = (uint32_t)k_walk_hz[0];
    tune_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    expected_tune_hz = k_walk_hz[1];
    assert(dsd_engine_channel_scan_step(opts, state) == 0 && dsd_engine_channel_scan_waiting(state));
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    const uint32_t reopen_hz = elsewhere ? 870012500U : (uint32_t)k_walk_hz[1];
    const int tunes_before = tunes;
    typed_restart(opts, state, request, reopen_hz);
    (void)dsd_engine_channel_scan_pending(opts, state);
    assert(tunes == tunes_before + (elsewhere ? 0 : 1) && opts->rtlsdr_center_freq == reopen_hz);
    assert(dsd_engine_channel_scan_row_confirmed(state, 1) == !elsewhere);
    assert(!dsd_engine_channel_scan_waiting(state));
    if (!elsewhere) {
        assert(state->scan_row_index == 1 && state->lcn_freq_roll == 2);
    }
    typed_walk_fixture_free(opts, state);
}

/* Issue #644: a go-to of row 1 still pending, then a go-to of row 3 replacing it, before a restart whose new stream
   opens on row 3's frequency (the second timeout cached it): row 3's attempt landed there, and its entry holds it. */
static void
test_typed_restart_after_a_replacement(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    typed_goto_fixture(opts, state);
    opts->rtlsdr_center_freq = (uint32_t)k_walk_hz[0];
    tune_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    assert(typed_goto(opts, state, 1) == DSD_SCAN_GOTO_PENDING);
    assert(typed_goto(opts, state, 3) == DSD_SCAN_GOTO_PENDING);
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    typed_restart(opts, state, request, (uint32_t)k_walk_hz[3]);
    assert(dsd_engine_channel_scan_pending(opts, state) == 0);
    assert(typed_entry_held_on(state, 3) && entry_failure_taken(state, -1, DSD_SCAN_GOTO_REFUSED));
    typed_walk_fixture_free(opts, state);
}

/* Issue #644: a go-to of row 1 whose tune completed just before a restart, the decoder not having taken that yet, and
   the new stream opens on row 1: it landed there, and its entry holds it. With @p resume, a paused list's resume-at
   of row 1 the same way: the scan resumes there and holds it. */
static void
typed_restart_after_a_completion_case(int resume) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    typed_goto_fixture(opts, state);
    opts->rtlsdr_center_freq = (uint32_t)k_walk_hz[0];
    tune_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    expected_tune_hz = k_walk_hz[1];
    if (resume) {
        (void)dsd_engine_channel_scan_pause(opts, state, 0);
        opts->rtlsdr_center_freq = 870012500U; /* the operator's manual frequency */
        assert(dsd_engine_channel_scan_resume_at(opts, state, 1) == DSD_SCAN_GOTO_PENDING);
    } else {
        assert(typed_goto(opts, state, 1) == DSD_SCAN_GOTO_PENDING);
    }
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    dsd_trunk_tuning_request_publish(request, DSD_TRUNK_TUNE_RESULT_OK);
    typed_restart(opts, state, 0U, (uint32_t)k_walk_hz[1]);
    for (int i = 0; i < 3; i++) {
        (void)dsd_engine_channel_scan_pending(opts, state);
    }
    assert(typed_entry_held_on(state, 1) && dsd_engine_channel_scan_row_confirmed(state, 1));
    assert(state->lcn_scan_paused == 0U && state->lcn_scan_resume_pending == 0U && opts->scanner_mode == 1);
    assert(entry_failure_taken(state, -1, DSD_SCAN_GOTO_REFUSED));
    typed_walk_fixture_free(opts, state);
}

/* Issue #644: a paused list's resume of row 1 pending when a restart opens the new stream somewhere else (a centre set
   since): the stop's failure ends that resume at the next service. West (row 3) typed before that service resumes at
   West instead: West's landing resumes the scan and holds West, and nothing calls West's resume failed or
   interrupted. With @p refused, West's tune is refused with nothing moved: the resume of row 1 stands, and the service
   ends it with the stop's failure. */
static void
typed_resume_at_after_a_restart_case(int refused) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    typed_goto_fixture(opts, state);
    (void)dsd_engine_channel_scan_pause(opts, state, 0);
    opts->rtlsdr_center_freq = 870012500U; /* the operator's manual frequency */
    tune_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    expected_tune_hz = k_walk_hz[1];
    assert(dsd_engine_channel_scan_resume(opts, state) == DSD_SCAN_RESUME_PENDING);
    typed_restart(opts, state, request, 870012500U);
    assert(state->lcn_scan_resume_pending == 1U);
    expected_tune_hz = k_walk_hz[3];
    tune_result = refused ? DSD_TRUNK_TUNE_RESULT_FAILED : DSD_TRUNK_TUNE_RESULT_PENDING;
    assert(dsd_engine_channel_scan_resume_at(opts, state, 3)
           == (refused ? DSD_SCAN_GOTO_REFUSED : DSD_SCAN_GOTO_PENDING));
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    state->ui_msg[0] = '\0';
    if (!refused) {
        dsd_trunk_tuning_request_publish(request, DSD_TRUNK_TUNE_RESULT_OK);
    }
    for (int i = 0; i < 3; i++) {
        (void)dsd_engine_channel_scan_pending(opts, state);
    }
    if (refused) {
        assert(state->lcn_scan_paused == 1U && state->lcn_scan_resume_pending == 0U && opts->scanner_mode == 0);
        assert(strcmp(state->ui_msg, "Scan stays paused: tune to 152.000000 MHz failed") == 0);
    } else {
        assert(state->lcn_scan_paused == 0U && state->lcn_scan_resume_pending == 0U && opts->scanner_mode == 1);
        assert(typed_entry_held_on(state, 3) && state->ui_msg[0] == '\0');
    }
    assert(entry_failure_taken(state, -1, DSD_SCAN_GOTO_REFUSED));
    typed_walk_fixture_free(opts, state);
}

/* Issue #644: the typed list with East (row 1) on NXDN48 while North (row 0), landed, runs DMR. A step to East (with
   @p resume, a resume-at of East over the list paused on North) whose tune timed out, then a restart whose new stream
   opens on East: that stream opened on the settings in force before the stop, not East's, so the landing tunes East
   again, the same attempt, with East's whole receive profile (the stub sees NXDN48 at 20 samples a symbol), and only
   then commits it on NXDN48. */
static void
typed_restart_across_a_family_case(int resume) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    typed_walk_fixture(opts, state);
    assert(dsd_channel_mode_set(state, 1, DSD_SCAN_MODE_NXDN48) == 0);
    DSD_SNPRINTF(opts->chan_in_file, sizeof opts->chan_in_file, "%s", "channels.csv");
    state->lcn_freq_roll = 0;
    assert(typed_walk_step(opts, state, 1, 0) == 1);
    assert(opts->frame_dmr == 1 && opts->frame_nxdn48 == 0);
    opts->rtlsdr_center_freq = (uint32_t)k_walk_hz[0];
    tune_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    expected_tune_hz = k_walk_hz[1];
    expected_nxdn = 1;
    if (resume) {
        (void)dsd_engine_channel_scan_pause(opts, state, 0);
        assert(dsd_engine_channel_scan_resume_at(opts, state, 1) == DSD_SCAN_GOTO_PENDING);
    } else {
        assert(dsd_engine_channel_scan_step(opts, state) == 0 && dsd_engine_channel_scan_waiting(state));
    }
    /* What the restart opens on: the settings in force, not East's. */
    assert(opts->frame_nxdn48 == 0);
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    const int tunes_before = tunes;
    typed_restart(opts, state, request, (uint32_t)k_walk_hz[1]);
    for (int i = 0; i < 3; i++) {
        (void)dsd_engine_channel_scan_pending(opts, state);
    }
    if (tunes != tunes_before + 1) {
        DSD_FPRINTF(stderr, "the landing at the reopen tuned %d time(s), want 1\n", tunes - tunes_before);
    }
    assert(tunes == tunes_before + 1);
    assert(dsd_engine_channel_scan_row_confirmed(state, 1) && !dsd_engine_channel_scan_waiting(state));
    assert(opts->frame_nxdn48 == 1 && opts->frame_dmr == 0 && state->samplesPerSymbol == 20);
    if (resume) {
        assert(typed_entry_held_on(state, 1));
        assert(state->lcn_scan_paused == 0U && state->lcn_scan_resume_pending == 0U && opts->scanner_mode == 1);
    }
    expected_nxdn = 0;
    typed_walk_fixture_free(opts, state);
}

/* Issue #644: a row whose tune landed and then restages (a keyring change while it was outstanding): the receiver is
   confirmed on it, so a stream stop while the restage is pending changes nothing, and the restage lands the row. */
static void
test_typed_stream_stop_over_a_restage(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    typed_goto_fixture(opts, state);
    opts->rtlsdr_center_freq = (uint32_t)k_walk_hz[0];
    tune_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    expected_tune_hz = k_walk_hz[1];
    assert(dsd_engine_channel_scan_step(opts, state) == 0);
    opts->rtlsdr_center_freq = (uint32_t)k_walk_hz[1];
    dsd_enc_lockout_bump_key_epoch(state);
    dsd_trunk_tuning_request_publish(request, DSD_TRUNK_TUNE_RESULT_OK);
    assert(dsd_engine_channel_scan_pending(opts, state) == 1); /* landed, restages */
    assert(dsd_engine_channel_scan_pending(opts, state) == 1); /* the restage's tune is pending */
    dsd_engine_channel_scan_stream_stopping(opts, state);
    assert(opts->rtlsdr_center_freq == (uint32_t)k_walk_hz[1] && dsd_engine_channel_scan_waiting(state));
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    dsd_trunk_tuning_request_publish(request, DSD_TRUNK_TUNE_RESULT_OK);
    assert(dsd_engine_channel_scan_pending(opts, state) == 0 && dsd_engine_channel_scan_row_confirmed(state, 1));
    typed_walk_fixture_free(opts, state);
}

/* Issue #644: rows a go-to never takes, and scans it never acts on: nothing changes, nothing is tuned. */
static void
test_typed_goto_refuses_what_it_cannot_reach(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    typed_goto_fixture(opts, state);
    const int tunes_before = tunes;
    assert(dsd_engine_channel_scan_goto_row(opts, state, 2) == DSD_SCAN_GOTO_REFUSED); /* the placeholder */
    assert(dsd_engine_channel_scan_goto_row(opts, state, 5) == DSD_SCAN_GOTO_REFUSED);
    assert(dsd_engine_channel_scan_goto_row(opts, state, -1) == DSD_SCAN_GOTO_REFUSED);
    assert(dsd_state_trunk_lcn_avoid_set(state, 3, 1) == 0);
    assert(typed_goto(opts, state, 3) == DSD_SCAN_GOTO_REFUSED);
    assert(dsd_state_trunk_lcn_avoid_set(state, 3, 0) == 0);
    opts->trunk_scan_enabled = 1;
    assert(typed_goto(opts, state, 3) == DSD_SCAN_GOTO_REFUSED);
    opts->trunk_scan_enabled = 0;
    opts->chan_in_file[0] = '\0'; /* no list of the user's own */
    assert(typed_goto(opts, state, 3) == DSD_SCAN_GOTO_REFUSED);
    DSD_SNPRINTF(opts->chan_in_file, sizeof opts->chan_in_file, "%s", "channels.csv");
    (void)dsd_engine_channel_scan_pause(opts, state, 0); /* a paused scan resumes at a row instead */
    assert(typed_goto(opts, state, 3) == DSD_SCAN_GOTO_REFUSED);
    assert(dsd_engine_channel_scan_resume_at(opts, state, 2) == DSD_SCAN_GOTO_REFUSED);
    assert(tunes == tunes_before && state->lcn_scan_hold == 0U && state->lcn_scan_entry_hold == 0U);
    assert(state->lcn_scan_paused == 1U && state->lcn_scan_resume_pending == 0U);
    expected_tune_hz = k_walk_hz[1]; /* the plain resume, from the cursor */
    assert(dsd_engine_channel_scan_resume(opts, state) == DSD_SCAN_RESUME_LANDED);
    assert(dsd_engine_channel_scan_resume_at(opts, state, 3) == DSD_SCAN_GOTO_REFUSED); /* running: not paused */
    typed_walk_fixture_free(opts, state);
}

/* Issue #644: a running untyped list goes to the row through the untyped walk (engine.c), which a row confirmed on
   air does not need. */
static void
test_untyped_goto_walks_to_the_row(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    opts->scanner_mode = 1;
    opts->audio_in_type = AUDIO_IN_WAV;
    DSD_SNPRINTF(opts->chan_in_file, sizeof opts->chan_in_file, "%s", "channels.csv");
    state->lcn_freq_count = 3;
    for (int row = 0; row < 3; row++) {
        *dsd_state_trunk_lcn_slot(state, row) = 150000000 + row * 1000000;
    }
    g_untyped_goto_calls = 0;
    assert(dsd_engine_channel_scan_goto_row(opts, state, 2) == DSD_SCAN_GOTO_PENDING);
    assert(g_untyped_goto_calls == 1 && g_untyped_goto_row == 2 && tunes == 0);
    dsd_state_trunk_lcn_free(state);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
}

enum {
    GOTO_LANDS = 0,
    GOTO_FAILS_LATE,
    GOTO_NEXT_CANCELS,
    GOTO_Y_CANCELS,
    GOTO_PAUSE_CANCELS,
    GOTO_PENDING_CASES,
};

/* Issue #644: a go-to whose tune is outstanding holds nothing yet, and its landing holds the row. A late failure
   is the step's (the cursor past the row) and holds nothing. One cancelled meanwhile -- Next pressed while the tune is
   outstanding, which services it (issue #666); `Y`; a pause -- holds nothing when its tune lands after all. */
static void
test_typed_goto_pending_outcomes(void) {
    for (int variant = 0; variant < GOTO_PENDING_CASES; variant++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
        assert(opts && state);
        typed_goto_fixture(opts, state);
        tune_result = DSD_TRUNK_TUNE_RESULT_PENDING;
        assert(typed_goto(opts, state, 3) == DSD_SCAN_GOTO_PENDING);
        tune_result = DSD_TRUNK_TUNE_RESULT_OK;
        assert(state->lcn_scan_hold == 0U && state->lcn_scan_entry_hold == 0U);
        assert(dsd_engine_channel_scan_entry_pending(state) && dsd_engine_channel_scan_waiting(state));
        assert(state->scan_row_index == 0 && !dsd_engine_channel_scan_row_confirmed(state, 0));
        const int tunes_before = tunes;
        if (variant == GOTO_NEXT_CANCELS) {
            assert(dsd_engine_channel_scan_step_manual_dir(opts, state, 1) == 0 && tunes == tunes_before);
        } else if (variant == GOTO_Y_CANCELS) {
            dsd_engine_channel_scan_entry_cancel(state);
        } else if (variant == GOTO_PAUSE_CANCELS) {
            (void)dsd_engine_channel_scan_pause(opts, state, 0);
        }
        assert(dsd_engine_channel_scan_entry_pending(state) == (variant <= GOTO_FAILS_LATE));
        dsd_trunk_tuning_request_publish(request, variant == GOTO_FAILS_LATE ? DSD_TRUNK_TUNE_RESULT_FAILED
                                                                             : DSD_TRUNK_TUNE_RESULT_OK);
        assert(dsd_engine_channel_scan_pending(opts, state) == 0);
        assert(!dsd_engine_channel_scan_entry_pending(state));
        /* Only the entry's own late failure is kept for its toast; a cancel keeps none. */
        assert(entry_failure_taken(state, variant == GOTO_FAILS_LATE ? 3 : -1, DSD_SCAN_GOTO_REFUSED));
        if (variant == GOTO_LANDS) {
            assert(typed_entry_held_on(state, 3) && strcmp(row_named(opts, state), "West") == 0);
        } else if (variant == GOTO_FAILS_LATE) {
            assert(state->lcn_scan_hold == 0U && state->lcn_scan_entry_hold == 0U);
            assert(state->lcn_freq_roll == 4 && state->scan_row_index == 0 && dsd_state_lcn_heard_row(state) == 0);
        } else if (variant == GOTO_PAUSE_CANCELS) {
            /* The pause dropped the row in flight: nothing commits, and the resume holds nothing. */
            assert(state->lcn_scan_paused == 1U && state->scan_row_index == -1 && state->lcn_scan_hold == 0U);
            expected_tune_hz = k_walk_hz[1];
            assert(dsd_engine_channel_scan_resume(opts, state) == DSD_SCAN_RESUME_LANDED);
            assert(state->lcn_scan_hold == 0U && state->lcn_scan_entry_hold == 0U);
        } else {
            /* The row lands as the step's, unheld. */
            assert(state->scan_row_index == 3 && state->lcn_freq_roll == 4);
            assert(state->lcn_scan_hold == 0U && state->lcn_scan_entry_hold == 0U);
        }
        typed_walk_fixture_free(opts, state);
    }
}

/* Issue #644: a go-to replaces an entry hold. From a row an entry holds, the hold and its mark go once the go-to's tune
   is taken or a backend moved, and only the new row's confirmed landing sets them again, so a tune that fails late, or
   one refused after a backend moved, leaves the scan unheld. A go-to whose preparation fails, or whose tune is refused
   before anything moved, leaves the hold and mark as they were. An ordinary hold carries over, as Next carries it. */
static void
test_typed_goto_replaces_an_entry_hold(void) {
    for (int ordinary = 0; ordinary < 2; ordinary++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
        assert(opts && state);
        typed_goto_fixture(opts, state);
        if (ordinary) {
            state->lcn_scan_hold = 1U;
        } else {
            assert(typed_goto(opts, state, 1) == DSD_SCAN_GOTO_HOLDING && typed_entry_held_on(state, 1));
            tune_result = DSD_TRUNK_TUNE_RESULT_FAILED;
            assert(typed_goto(opts, state, 3) == DSD_SCAN_GOTO_REFUSED && typed_entry_held_on(state, 1));
            tune_result = DSD_TRUNK_TUNE_RESULT_OK;
            dsd_key_set_test_alloc_fail_after(0);
            assert(typed_goto(opts, state, 3) == DSD_SCAN_GOTO_SETUP_FAILED);
            dsd_key_set_test_alloc_fail_after(-1);
            assert(typed_entry_held_on(state, 1));
        }
        const uint8_t held = ordinary ? 1U : 0U;
        tune_result = DSD_TRUNK_TUNE_RESULT_PENDING;
        assert(typed_goto(opts, state, 3) == DSD_SCAN_GOTO_PENDING);
        tune_result = DSD_TRUNK_TUNE_RESULT_OK;
        assert(state->lcn_scan_hold == held && state->lcn_scan_entry_hold == 0U);
        dsd_trunk_tuning_request_publish(request, DSD_TRUNK_TUNE_RESULT_FAILED);
        assert(dsd_engine_channel_scan_pending(opts, state) == 0);
        assert(state->lcn_scan_hold == held && state->lcn_scan_entry_hold == 0U);
        assert(!dsd_engine_channel_scan_entry_pending(state));
        typed_walk_fixture_free(opts, state);
    }
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    typed_goto_fixture(opts, state);
    assert(typed_goto(opts, state, 1) == DSD_SCAN_GOTO_HOLDING && typed_entry_held_on(state, 1));
    tune_result = DSD_TRUNK_TUNE_RESULT_FAILED;
    g_tune_moved = 1;
    assert(typed_goto(opts, state, 3) == DSD_SCAN_GOTO_REFUSED);
    g_tune_moved = 0;
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    assert(state->lcn_scan_hold == 0U && state->lcn_scan_entry_hold == 0U);
    typed_walk_fixture_free(opts, state);
}

enum {
    OVER_PREP_FAILS = 0,
    OVER_REFUSED_UNMOVED,
    OVER_DEFERRED_UNMOVED,
    OVER_REFUSED_MOVED,
    OVER_PENDING_TAKEN,
    OVER_CASES,
};

/* The go-to's outcome over a row in flight, scripted by @p c (OVER_*). */
static dsd_scan_goto_result
typed_goto_scripted(dsd_opts* opts, dsd_state* state, int c, int row) {
    static const dsd_trunk_tune_result k_tune[] = {
        DSD_TRUNK_TUNE_RESULT_FAILED, DSD_TRUNK_TUNE_RESULT_FAILED,  DSD_TRUNK_TUNE_RESULT_DEFERRED,
        DSD_TRUNK_TUNE_RESULT_FAILED, DSD_TRUNK_TUNE_RESULT_PENDING,
    };
    tune_result = k_tune[c];
    g_tune_moved = c == OVER_REFUSED_MOVED;
    if (c == OVER_PREP_FAILS) {
        dsd_key_set_test_alloc_fail_after(0);
    }
    const int tunes_before = tunes;
    const dsd_scan_goto_result result = typed_goto(opts, state, row);
    dsd_key_set_test_alloc_fail_after(-1);
    g_tune_moved = 0;
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    static const dsd_scan_goto_result k_want[] = {
        DSD_SCAN_GOTO_SETUP_FAILED, DSD_SCAN_GOTO_REFUSED, DSD_SCAN_GOTO_DEFERRED,
        DSD_SCAN_GOTO_REFUSED,      DSD_SCAN_GOTO_PENDING,
    };
    if (result != k_want[c]) {
        DSD_FPRINTF(stderr, "go-to case %d: result %d, want %d\n", c, (int)result, (int)k_want[c]);
    }
    assert(result == k_want[c]);
    assert(tunes == tunes_before + (c == OVER_PREP_FAILS ? 0 : 1));
    return result;
}

/* Issue #644: a go-to stages its row apart from a row still in flight (here an earlier go-to's, East's).
   Its preparation failing, or its tune refused or deferred before any backend moved, leaves that one as it was: no
   call ends, East still lands, and holds for the earlier entry. Once its own tune is taken, or a backend moved, the
   earlier one is retired: its landing commits nothing, and a refusal is the step's (the calls end, the cursor passes
   the row, nothing is held). */
static void
test_typed_goto_over_a_row_in_flight(void) {
    for (int c = 0; c < OVER_CASES; c++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
        assert(opts && state);
        typed_goto_fixture(opts, state);
        tune_result = DSD_TRUNK_TUNE_RESULT_PENDING;
        assert(typed_goto(opts, state, 1) == DSD_SCAN_GOTO_PENDING);
        const uint64_t earlier = request;
        open_manual_call(state);
        (void)typed_goto_scripted(opts, state, c, 3);
        if (c <= OVER_DEFERRED_UNMOVED) {
            assert(dsd_engine_channel_scan_waiting(state) && dsd_engine_channel_scan_entry_pending(state));
            assert(slot0_call_open(state) && state->lcn_freq_roll == 1 && state->scan_row_index == 0);
            expected_tune_hz = k_walk_hz[1];
            dsd_trunk_tuning_request_publish(earlier, DSD_TRUNK_TUNE_RESULT_OK);
            assert(dsd_engine_channel_scan_pending(opts, state) == 0);
            assert(typed_entry_held_on(state, 1) && strcmp(row_named(opts, state), "East") == 0);
        } else if (c == OVER_REFUSED_MOVED) {
            assert(!dsd_engine_channel_scan_waiting(state) && !dsd_engine_channel_scan_entry_pending(state));
            assert(!slot0_call_open(state) && state->lcn_freq_roll == 4 && state->scan_row_index == 0);
            dsd_trunk_tuning_request_publish(earlier, DSD_TRUNK_TUNE_RESULT_OK);
            assert(dsd_engine_channel_scan_pending(opts, state) == 0);
            assert(state->scan_row_index == 0 && state->lcn_scan_hold == 0U && state->lcn_scan_entry_hold == 0U);
        } else {
            dsd_trunk_tuning_request_publish(earlier, DSD_TRUNK_TUNE_RESULT_OK);
            assert(dsd_engine_channel_scan_pending(opts, state) == 1 && state->scan_row_index == 0);
            dsd_trunk_tuning_request_publish(request, DSD_TRUNK_TUNE_RESULT_OK);
            assert(dsd_engine_channel_scan_pending(opts, state) == 0 && typed_entry_held_on(state, 3));
        }
        typed_walk_fixture_free(opts, state);
    }
}

/* Issue #644: an entry hold goes with the scan it holds (a pause, a stop) and with `y`'s release, which restarts
   the windows as `Y` off does; `Y`'s cancel takes the mark and leaves the hold to its caller. Next keeps it, mark and
   all. An ordinary hold is as before: a release leaves it, a stop keeps it. */
static void
test_typed_entry_hold_lifecycle(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    typed_goto_fixture(opts, state);
    assert(typed_goto(opts, state, 3) == DSD_SCAN_GOTO_HOLDING);
    assert(typed_walk_step(opts, state, 1, 4) == 1);
    assert(state->lcn_scan_hold == 1U && state->lcn_scan_entry_hold == 1U && state->scan_row_index == 4);
    /* `b`: the row avoided and stepped off; the hold and its mark go with the scan. */
    assert(dsd_state_trunk_lcn_avoid_set(state, 4, 1) == 0);
    assert(typed_walk_step(opts, state, 1, 0) == 1);
    assert(state->lcn_scan_hold == 1U && state->lcn_scan_entry_hold == 1U && state->scan_row_index == 0);
    assert(dsd_state_trunk_lcn_avoid_set(state, 4, 0) == 0);
    assert(typed_walk_step(opts, state, 1, 1) == 1);

    state->last_cc_sync_time = 1;
    state->last_cc_sync_time_m = 1.0;
    state->scan_visit_since_m = -1.0;
    state->scan_visit_roll_seen = 0;
    state->scan_visit_rearm_pending = 1U;
    dsd_engine_channel_scan_entry_release(opts, state);
    assert(state->lcn_scan_hold == 0U && state->lcn_scan_entry_hold == 0U && state->last_cc_sync_time != 1);
    assert(fabs(state->scan_visit_since_m - state->last_cc_sync_time_m) < 1e-9 && state->last_cc_sync_time_m > 1.5);
    assert(state->scan_visit_roll_seen == state->lcn_freq_roll && state->scan_visit_rearm_pending == 0U);
    state->lcn_scan_hold = 1U; /* `Y` */
    dsd_engine_channel_scan_entry_release(opts, state);
    assert(state->lcn_scan_hold == 1U);

    assert(typed_goto(opts, state, 3) == DSD_SCAN_GOTO_HOLDING && state->lcn_scan_entry_hold == 1U);
    dsd_engine_channel_scan_entry_cancel(state);
    assert(state->lcn_scan_hold == 1U && state->lcn_scan_entry_hold == 0U);

    state->lcn_scan_hold = 0U;
    assert(typed_goto(opts, state, 1) == DSD_SCAN_GOTO_HOLDING && state->lcn_scan_entry_hold == 1U);
    (void)dsd_engine_channel_scan_pause(opts, state, 0);
    assert(state->lcn_scan_hold == 0U && state->lcn_scan_entry_hold == 0U);
    expected_tune_hz = k_walk_hz[3];
    assert(dsd_engine_channel_scan_resume_at(opts, state, 3) == DSD_SCAN_GOTO_HOLDING);
    assert(state->lcn_scan_hold == 1U && state->lcn_scan_entry_hold == 1U);
    (void)dsd_engine_channel_scan_leave(opts, state);
    assert(state->lcn_scan_hold == 0U && state->lcn_scan_entry_hold == 0U);

    /* An ordinary hold outlives a stop, as it always has. */
    dsd_engine_channel_scan_start(opts, state);
    expected_tune_hz = k_walk_hz[3];
    assert(dsd_engine_channel_scan_step(opts, state) == 1);
    state->lcn_scan_hold = 1U;
    (void)dsd_engine_channel_scan_leave(opts, state);
    assert(state->lcn_scan_hold == 1U && state->lcn_scan_entry_hold == 0U);
    typed_walk_fixture_free(opts, state);
}

enum {
    RESUME_AT_LANDS = 0,
    RESUME_AT_PENDING_LANDS,
    RESUME_AT_REFUSED,
    RESUME_AT_FAILS_LATE,
    RESUME_AT_CASES,
};

/* Issue #644 D1: a paused typed list resumes at the row a typed frequency picked, not at its cursor, and holds it once
   it lands: at once, or when its pending tune lands. Refused, at once or late, it stays paused and holds nothing. */
static void
test_typed_resume_at(void) {
    for (int variant = 0; variant < RESUME_AT_CASES; variant++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
        assert(opts && state);
        typed_goto_fixture(opts, state);
        (void)dsd_engine_channel_scan_pause(opts, state, 0);
        static const dsd_trunk_tune_result k_tune[] = {
            DSD_TRUNK_TUNE_RESULT_OK,
            DSD_TRUNK_TUNE_RESULT_PENDING,
            DSD_TRUNK_TUNE_RESULT_FAILED,
            DSD_TRUNK_TUNE_RESULT_PENDING,
        };
        tune_result = k_tune[variant];
        expected_tune_hz = k_walk_hz[3];
        const dsd_scan_goto_result result = dsd_engine_channel_scan_resume_at(opts, state, 3);
        tune_result = DSD_TRUNK_TUNE_RESULT_OK;
        if (variant == RESUME_AT_PENDING_LANDS || variant == RESUME_AT_FAILS_LATE) {
            assert(result == DSD_SCAN_GOTO_PENDING && state->lcn_scan_resume_pending == 1U);
            assert(dsd_engine_channel_scan_entry_pending(state) && state->lcn_scan_hold == 0U);
            dsd_trunk_tuning_request_publish(request, variant == RESUME_AT_FAILS_LATE ? DSD_TRUNK_TUNE_RESULT_FAILED
                                                                                      : DSD_TRUNK_TUNE_RESULT_OK);
            assert(dsd_engine_channel_scan_pending(opts, state) == 0);
        } else {
            assert(result == (variant == RESUME_AT_LANDS ? DSD_SCAN_GOTO_HOLDING : DSD_SCAN_GOTO_REFUSED));
        }
        assert(!dsd_engine_channel_scan_entry_pending(state));
        /* A refusal at once or late is kept, both alike: the go-to's caller drops one its own call returned. */
        assert(entry_failure_taken(state, variant >= RESUME_AT_REFUSED ? 3 : -1, DSD_SCAN_GOTO_REFUSED));
        if (variant <= RESUME_AT_PENDING_LANDS) {
            assert(opts->scanner_mode == 1 && state->lcn_scan_paused == 0U && typed_entry_held_on(state, 3));
        } else {
            assert(opts->scanner_mode == 0 && state->lcn_scan_paused == 1U && state->lcn_scan_resume_pending == 0U);
            assert(state->lcn_scan_hold == 0U && state->lcn_scan_entry_hold == 0U);
            assert(strcmp(state->ui_msg, "Scan stays paused: tune to 154.000000 MHz failed") == 0);
        }
        typed_walk_fixture_free(opts, state);
    }
}

/* Issue #644: a resume-at over a resume still pending (East's) stages its row apart. Its preparation failing, or
   its tune refused before any backend moved, keeps that resume: East lands, the scan runs, unheld. Taken, it replaces
   that resume (whose landing commits nothing), and holds West once it lands. Refused after a backend moved, the scan
   stays paused with its cursor back where the first resume found it. */
static void
test_typed_resume_at_over_a_pending_resume(void) {
    static const int k_cases[] = {
        OVER_PREP_FAILS, OVER_REFUSED_UNMOVED, OVER_DEFERRED_UNMOVED, OVER_REFUSED_MOVED, OVER_PENDING_TAKEN,
    };
    for (size_t i = 0; i < sizeof k_cases / sizeof k_cases[0]; i++) {
        const int c = k_cases[i];
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
        assert(opts && state);
        typed_goto_fixture(opts, state);
        (void)dsd_engine_channel_scan_pause(opts, state, 0);
        tune_result = DSD_TRUNK_TUNE_RESULT_PENDING;
        expected_tune_hz = k_walk_hz[1];
        assert(dsd_engine_channel_scan_resume(opts, state) == DSD_SCAN_RESUME_PENDING);
        const uint64_t earlier = request;
        static const dsd_trunk_tune_result k_tune[] = {
            DSD_TRUNK_TUNE_RESULT_FAILED, DSD_TRUNK_TUNE_RESULT_FAILED,  DSD_TRUNK_TUNE_RESULT_DEFERRED,
            DSD_TRUNK_TUNE_RESULT_FAILED, DSD_TRUNK_TUNE_RESULT_PENDING,
        };
        tune_result = k_tune[c];
        g_tune_moved = c == OVER_REFUSED_MOVED;
        if (c == OVER_PREP_FAILS) {
            dsd_key_set_test_alloc_fail_after(0);
        }
        expected_tune_hz = k_walk_hz[3];
        const dsd_scan_goto_result result = dsd_engine_channel_scan_resume_at(opts, state, 3);
        dsd_key_set_test_alloc_fail_after(-1);
        g_tune_moved = 0;
        tune_result = DSD_TRUNK_TUNE_RESULT_OK;
        if (c == OVER_PREP_FAILS || c == OVER_REFUSED_UNMOVED || c == OVER_DEFERRED_UNMOVED) {
            static const dsd_scan_goto_result k_kept[] = {
                DSD_SCAN_GOTO_SETUP_FAILED,
                DSD_SCAN_GOTO_REFUSED,
                DSD_SCAN_GOTO_DEFERRED,
            };
            assert(result == k_kept[c]);
            assert(state->lcn_scan_resume_pending == 1U && opts->scanner_mode == 0);
            dsd_trunk_tuning_request_publish(earlier, DSD_TRUNK_TUNE_RESULT_OK);
            assert(dsd_engine_channel_scan_pending(opts, state) == 0);
            assert(opts->scanner_mode == 1 && state->lcn_scan_paused == 0U && state->scan_row_index == 1);
            assert(state->lcn_scan_hold == 0U && state->lcn_scan_entry_hold == 0U);
        } else if (c == OVER_REFUSED_MOVED) {
            assert(result == DSD_SCAN_GOTO_REFUSED && state->lcn_scan_paused == 1U);
            assert(state->lcn_scan_resume_pending == 0U && opts->scanner_mode == 0 && state->lcn_freq_roll == 1);
            dsd_trunk_tuning_request_publish(earlier, DSD_TRUNK_TUNE_RESULT_OK);
            assert(dsd_engine_channel_scan_pending(opts, state) == 0 && state->lcn_scan_paused == 1U);
            assert(state->lcn_scan_hold == 0U && !dsd_engine_channel_scan_entry_pending(state));
        } else {
            assert(result == DSD_SCAN_GOTO_PENDING && state->lcn_scan_resume_pending == 1U);
            dsd_trunk_tuning_request_publish(earlier, DSD_TRUNK_TUNE_RESULT_OK);
            assert(dsd_engine_channel_scan_pending(opts, state) == 1 && state->lcn_scan_resume_pending == 1U);
            dsd_trunk_tuning_request_publish(request, DSD_TRUNK_TUNE_RESULT_OK);
            assert(dsd_engine_channel_scan_pending(opts, state) == 0);
            assert(opts->scanner_mode == 1 && state->lcn_scan_paused == 0U && typed_entry_held_on(state, 3));
        }
        typed_walk_fixture_free(opts, state);
    }
}

/* Issue #644: `y` resuming a paused typed list at West, its tune still pending, then West typed: the entry waits on that
   resume's tune, with no second one (here a second one would be deferred), and the resume's landing holds West. */
static void
test_typed_resume_at_joins_the_pending_resume_of_its_row(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    typed_goto_fixture(opts, state);
    (void)dsd_engine_channel_scan_pause(opts, state, 0);
    state->lcn_freq_roll = 3; /* the cursor on West */
    tune_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    expected_tune_hz = k_walk_hz[3];
    assert(dsd_engine_channel_scan_resume(opts, state) == DSD_SCAN_RESUME_PENDING);
    const uint64_t resume_request = request;
    const int tunes_before = tunes;
    tune_result = DSD_TRUNK_TUNE_RESULT_DEFERRED;
    assert(dsd_engine_channel_scan_resume_at(opts, state, 3) == DSD_SCAN_GOTO_PENDING);
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    assert(tunes == tunes_before && request == resume_request);
    assert(state->lcn_scan_resume_pending == 1U && dsd_engine_channel_scan_entry_pending(state));
    dsd_trunk_tuning_request_publish(resume_request, DSD_TRUNK_TUNE_RESULT_OK);
    assert(dsd_engine_channel_scan_pending(opts, state) == 0);
    assert(opts->scanner_mode == 1 && state->lcn_scan_paused == 0U && typed_entry_held_on(state, 3));
    typed_walk_fixture_free(opts, state);
}

int
main(void) {
    dsd_neo_log_set_tap(count_squelch_warnings, NULL);
    test_leave_restores_configured_receive_family();
    test_leave_ends_the_nfm_call_before_its_row_commits();
    test_committed_row_names_its_services();
    test_leave_retimes_the_digital_landing();
    test_leave_lands_where_it_times_the_configured_decoder();
    test_leave_keeps_the_rows_recorded_landing();
    test_leave_family_switch_drops_partial_analog_block();
    test_option_commit_boundary();
    test_tetra_session_survives_a_failed_row();
    test_option_only_rows_and_policy_edits();
    test_row_max_visit_override_and_inherit();
    test_row_squelch_threshold_off_inherit();
    test_row_squelch_analog_default_rides_the_retune();
    test_digital_landing_after_analog_row_runs_the_session_gate();
    test_digital_landing_after_digital_row_runs_the_session_gate();
    test_digital_landing_after_digital_row_reopen_runs_the_session_gate();
    test_row_gate_follows_the_tune_that_can_land();
    test_row_gate_closed_while_a_commit_is_owed();
    test_row_gate_reopen_restage_fails();
    test_row_gate_held_scan_restage_fails();
    test_row_gate_pending_across_commands();
    test_row_gate_writes_wait_for_the_tune();
    test_row_leave_to_a_digital_session_writes_nothing_on_the_row();
    test_receiver_gate_stalled_family_requests();
    test_receiver_gate_idle_settle_is_free();
    test_row_squelch_warns_once_per_row_on_pcm_input();
    test_rx_tone_row_commit_and_step_clear();
    test_nfm_rows_switch_family_width_and_sink();
    test_nfm_row_restages_after_a_configured_width_edit();
    test_row_restages_only_for_the_width_its_kind_runs();
    test_row_restages_after_a_live_family_request();
    test_typed_row_restages_after_a_live_analog_request();
    test_leave_supersedes_familyless_retunes();
    test_digital_row_restages_after_the_row_left_was_republished(0);
    test_digital_row_restages_after_the_row_left_was_republished(1);
    test_row_commits_when_nothing_its_tune_carries_changed();
    test_nfm_row_warnings_once_per_row();
    test_nfm_row_warnings_once_per_list_not_per_learned_channel();
    test_nfm_row_warnings_follow_the_dsp_rate();
    test_nfm_row_warnings_for_the_configured_width();
    test_nfm_placeholder_rows_owe_nothing();
    test_nfm_row_warnings_under_the_channel_lpf_override();
    test_am_rows_switch_demodulator_width_and_sink();
    test_am_row_warnings_for_its_widths();
    test_row_widths_on_audio_input();
    test_row_session_edits();
    test_entry_match_reads_the_rows_effective_width();
    test_tetra_dmo_rows();
    test_tetra_dmo_rows_named_once_list_wide();
    test_receive_row_session_edits();
    test_pause_keeps_the_scan_and_drops_its_row();
    test_pause_in_place_forgets_the_carrier();
    test_untyped_leave_ends_the_running_lists_calls();
    test_start_gives_the_tuner_to_the_scan();
    test_resume_without_a_landing_stays_paused();
    test_resume_pending_waits_for_its_row();
    test_typed_unlanded_step_keeps_the_row_heard();
    test_typed_first_refusal_names_no_row();
    test_typed_previous_walks_back();
    test_typed_previous_refusal_keeps_the_cursor();
    test_typed_pending_row_outlives_a_learned_channel();
    test_typed_row_rewritten_in_place_is_another_channel();
    test_typed_resume_failure_names_the_frequency_tuned();
    test_typed_previous_restaged();
    test_untyped_resume_results();
    test_refused_resume_undoes_through_the_pause_hook();
    test_resume_skips_a_row_every_visit_skips();
    test_untyped_goto_walks_to_the_row();
    test_typed_goto_lands_and_holds();
    test_typed_goto_refuses_what_it_cannot_reach();
    test_typed_goto_refused_keeps_the_row_on_air();
    test_typed_goto_restaged_landing_holds();
    test_typed_goto_pending_outcomes();
    test_typed_goto_waits_on_the_tune_in_flight();
    test_typed_goto_joins_the_pending_timed_step();
    test_typed_goto_never_joins_a_dead_attempt();
    typed_entry_waiting_on_nothing_case(0U);
    typed_entry_waiting_on_nothing_case(UINT64_C(4444));
    typed_resume_at_after_a_restart_case(0);
    typed_resume_at_after_a_restart_case(1);
    typed_restart_over_a_pending_step_case(0);
    typed_restart_over_a_pending_step_case(1);
    test_typed_restart_after_a_replacement();
    typed_restart_after_a_completion_case(0);
    typed_restart_after_a_completion_case(1);
    typed_restart_across_a_family_case(0);
    typed_restart_across_a_family_case(1);
    test_typed_stream_stop_over_a_restage();
    test_typed_goto_replaces_an_entry_hold();
    test_typed_goto_over_a_row_in_flight();
    test_typed_entry_hold_lifecycle();
    test_typed_resume_at();
    test_typed_resume_at_over_a_pending_resume();
    test_typed_resume_at_joins_the_pending_resume_of_its_row();
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts && state);
    opts->audio_in_type = AUDIO_IN_WAV;
    opts->wav_sample_rate = 48000;
    opts->frame_dstar = 1;
    opts->scanner_mode = 1;
    state->samplesPerSymbol = 10;
    state->sps_hunt_idx = DSD_FRAME_SYNC_SPS_PROFILE_4800_2;
    state->lcn_freq_count = 4;
    for (int i = 0; i < 4; i++) {
        *dsd_state_trunk_lcn_slot(state, i) = i == 2 ? 0 : 150000000;
    }
    assert(dsd_channel_mode_set(state, 0, DSD_SCAN_MODE_NXDN48) == 0);
    assert(dsd_channel_mode_set(state, 1, DSD_SCAN_MODE_P25) == 0);
    assert(dsd_channel_mode_set(state, 2, DSD_SCAN_MODE_DMR) == 0);
    expected_nxdn = 1;
    tune_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    assert(dsd_engine_channel_scan_step(opts, state) == 0);
    assert(state->lcn_freq_roll == 0 && opts->frame_dstar == 1);
    assert(dsd_engine_channel_scan_pending(opts, state) == 1);
    state->synctype = DSD_SYNC_P25P1_POS;
    assert(!dsd_engine_channel_scan_service_sync(opts, state));
    assert(state->synctype == DSD_SYNC_NONE);
    const uint64_t old_generation = dsd_trunk_tuning_generation();
    assert(!dsd_trunk_tuning_frame_is_dispatchable(old_generation, 1));
    dsd_trunk_tuning_request_publish(request, DSD_TRUNK_TUNE_RESULT_OK);
    state->synctype = DSD_SYNC_P25P1_POS;
    assert(!dsd_engine_channel_scan_service_sync(opts, state));
    assert(state->lcn_freq_roll == 1 && opts->frame_nxdn48 == 1 && reset_count == 1);
    assert(!dsd_trunk_tuning_frame_is_dispatchable(old_generation, 1));
    expected_nxdn = 0;
    tune_result = DSD_TRUNK_TUNE_RESULT_FAILED;
    assert(dsd_engine_channel_scan_step(opts, state) == -1);
    assert(state->lcn_freq_roll == 2 && opts->frame_nxdn48 == 1);
    /* A temporary deferral retries its own row; a hard failure skips it. */
    state->lcn_freq_roll = 1;
    tune_result = DSD_TRUNK_TUNE_RESULT_DEFERRED;
    assert(dsd_engine_channel_scan_step(opts, state) == -1);
    assert(state->lcn_freq_roll == 1);
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    assert(dsd_engine_channel_scan_step(opts, state) == 1);
    assert(state->lcn_freq_roll == 2 && opts->frame_p25p1 && opts->frame_p25p2 && !opts->frame_dmr);
    const int before_zero = tunes;
    state->scan_visit_since_m = -1.0;
    assert(dsd_engine_channel_scan_step(opts, state) == 0);
    assert(tunes == before_zero && state->lcn_freq_roll == 3 && opts->frame_p25p1);
    /* A zero-frequency placeholder parks in place instead of retuning, and it is still a new
     * visit: the cap has to measure it from here (issue #507). */
    assert(state->scan_visit_since_m >= 0.0);
    assert(dsd_engine_channel_scan_step(opts, state) == 1);
    assert(state->lcn_freq_roll == 4 && opts->frame_dstar == 1 && !opts->frame_p25p1);
    state->lcn_freq_roll = 2;
    opts->trunk_is_tuned = 1;
    assert(dsd_recent_activity_publish(state, 0, NULL, "Outgoing row data", 1) == 1);
    tune_result = DSD_TRUNK_TUNE_RESULT_FAILED;
    assert(dsd_engine_channel_scan_step_manual(opts, state) == -1);
    assert(state->lcn_freq_roll == 4);
    state->lcn_freq_roll = 2;
    opts->trunk_is_tuned = 1;
    assert(dsd_recent_activity_publish(state, 0, NULL, "Outgoing row data", 1) == 1);
    tune_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    assert(dsd_engine_channel_scan_step_manual(opts, state) == 0);
    assert(state->lcn_freq_roll == 2);
    assert(dsd_scan_mode_suspend(opts, state));
    opts->inverted_dmr = !opts->inverted_dmr;
    (void)dsd_scan_mode_resume(opts, state);
    dsd_trunk_tuning_request_publish(request, DSD_TRUNK_TUNE_RESULT_OK);
    assert(dsd_engine_channel_scan_pending(opts, state) == 1 && state->lcn_freq_roll == 2);
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    assert(dsd_engine_channel_scan_pending(opts, state) == 0);
    assert(state->lcn_freq_roll == 4);
    dsd_recent_activity_snapshot recent;
    assert(dsd_recent_activity_copy_snapshot(state, &recent) == 1);
    assert(recent.entries[0].notice[0] == '\0' && opts->trunk_is_tuned == 0);
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    state->lcn_freq_roll = 2;
    assert(dsd_engine_channel_scan_step_manual(opts, state) == 1);
    assert(state->lcn_freq_roll == 4 && opts->frame_dstar);
    expected_nxdn = 1;
    tune_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    assert(dsd_engine_channel_scan_step(opts, state) == 0);
    dsd_trunk_tuning_request_publish(request, DSD_TRUNK_TUNE_RESULT_FAILED);
    assert(dsd_engine_channel_scan_pending(opts, state) == 0);
    assert(opts->frame_dstar && state->lcn_freq_roll == 1);
    state->lcn_freq_roll = 0;
    assert(dsd_engine_channel_scan_step(opts, state) == 0);
    dsd_state_trunk_lcn_replace_begin(state);
    dsd_trunk_tuning_request_publish(request, DSD_TRUNK_TUNE_RESULT_OK);
    assert(dsd_engine_channel_scan_pending(opts, state) == 0 && opts->frame_dstar);
    /* A tune changes live output timing; it is not a configuration edit and
     * must not recursively retune the same row. */
    reported_rate = 48000;
    opts->audio_in_type = AUDIO_IN_RTL;
    change_rate_on_tune = 1;
    expected_nxdn = 0;
    state->lcn_freq_roll = 1;
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    const dsd_rtl_stream_metrics_hooks rate_hooks = {.output_rate_hz = output_rate};
    dsd_rtl_stream_metrics_hooks_set(&rate_hooks);
    const int before_rate_change = tunes;
    assert(dsd_engine_channel_scan_step(opts, state) == 1);
    assert(tunes == before_rate_change + 1 && state->samplesPerSymbol == 20);
    change_rate_on_tune = 0;
    dsd_rtl_stream_metrics_hooks_set(NULL);
    opts->audio_in_type = AUDIO_IN_WAV;
    /* A real configuration edit during an outstanding request retries on the
     * next service pass, without dispatching samples from the old request. */
    state->lcn_freq_roll = 1;
    tune_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    assert(dsd_engine_channel_scan_step(opts, state) == 0);
    assert(dsd_scan_mode_suspend(opts, state));
    opts->inverted_dmr = !opts->inverted_dmr;
    (void)dsd_scan_mode_resume(opts, state);
    const int before_config_retry = tunes;
    dsd_trunk_tuning_request_publish(request, DSD_TRUNK_TUNE_RESULT_OK);
    assert(dsd_engine_channel_scan_pending(opts, state) == 1);
    assert(tunes == before_config_retry && state->lcn_freq_roll == 1);
    tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    assert(dsd_engine_channel_scan_pending(opts, state) == 0);
    assert(tunes == before_config_retry + 1 && state->lcn_freq_roll == 2);
    state->lcn_freq_roll = 0;
    expected_nxdn = 1;
    tune_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    assert(dsd_engine_channel_scan_step(opts, state) == 0);
    const dsd_rtl_stream_metrics_hooks hooks = {.apply_demod_profile = restore_frontend};
    dsd_rtl_stream_metrics_hooks_set(&hooks);
    opts->audio_in_type = AUDIO_IN_RTL;
    dsd_engine_channel_scan_leave(opts, state);
    assert(restored_frontend == 1 && last_forget_modulation == 1);
    dsd_rtl_stream_metrics_hooks_set(NULL);
    dsd_trunk_tuning_request_publish(request, DSD_TRUNK_TUNE_RESULT_OK);
    assert(dsd_engine_channel_scan_pending(opts, state) == 0 && opts->frame_dstar);
    /* Releasing a scope captured halfway through AUTO hunting restores its
     * frontend with the same 2400/4 clock as the saved 20-SPS decoder. */
    assert(dsd_apply_decode_mode_preset(DSDCFG_MODE_AUTO, DSD_DECODE_PRESET_PROFILE_CLI, opts, state) == 0);
    state->sps_hunt_idx = DSD_FRAME_SYNC_SPS_PROFILE_2400_4;
    state->samplesPerSymbol = 20;
    state->symbolCenter = 9;
    state->rf_mod = 2;
    expected_frontend_rate = 2400;
    expected_frontend_levels = 4;
    expected_frontend_sps = 20;
    dsd_rtl_stream_metrics_hooks_set(&hooks);
    assert(dsd_scan_mode_enter(opts, state, DSD_SCAN_MODE_P25) == 0);
    dsd_engine_channel_scan_leave(NULL, state);
    assert(dsd_scan_mode_active(state) == DSD_SCAN_MODE_P25);
    assert(!dsd_engine_channel_scan_pending(NULL, state));
    assert(!dsd_engine_channel_scan_pending(opts, NULL));
    dsd_engine_channel_scan_leave(opts, NULL);
    dsd_engine_channel_scan_leave(opts, state);
    assert(restored_frontend == 2 && state->samplesPerSymbol == 20);
    opts->trunk_scan_enabled = 1;
    assert(dsd_scan_mode_enter(opts, state, DSD_SCAN_MODE_P25) == 0);
    dsd_engine_channel_scan_leave(opts, state);
    assert(last_forget_modulation == 0);
    opts->trunk_scan_enabled = 0;
    dsd_rtl_stream_metrics_hooks_set(NULL);
    dsd_state_trunk_lcn_free(state);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return 0;
}

int
csvKeyImportHexPath(const char* path, int show, dsd_state* state, dsd_csv_validation* stats) {
    (void)stats;
    (void)show;
    (void)path;
    (void)state;
    return -1;
}

int
csvKeyImportDecPath(const char* path, int show, dsd_state* state, dsd_csv_validation* stats) {
    (void)stats;
    (void)show;
    (void)path;
    (void)state;
    return -1;
}

/* The live key import and a channel map preview's key files (key_set.c) read through this; this suite runs neither. */
int
csvKeyImportPathQuiet(const char* path, int hex, int silent, dsd_state* state, dsd_csv_validation* stats) {
    (void)path;
    (void)hex;
    (void)silent;
    (void)state;
    (void)stats;
    return -1;
}
