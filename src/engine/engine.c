// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <dsd-neo/core/audio.h>
#include <dsd-neo/core/audio_filters.h>
#include <dsd-neo/core/audio_input_switch.h>
#include <dsd-neo/core/audio_sink.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/channel_mode.h>
#include <dsd-neo/core/constants.h>
#include <dsd-neo/core/csv_import.h>
#include <dsd-neo/core/dibit.h>
#include <dsd-neo/core/edacs_session.h>
#include <dsd-neo/core/events.h>
#include <dsd-neo/core/file_io.h>
#include <dsd-neo/core/init.h>
#include <dsd-neo/core/input_level.h>
#include <dsd-neo/core/key_presence.h>
#include <dsd-neo/core/key_set.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/core/nxdn_channel_access.h>
#include <dsd-neo/core/nxdn_session.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/p25_patch.h>
#include <dsd-neo/core/p25p2_playout.h>
#include <dsd-neo/core/position.h>
#include <dsd-neo/core/power.h>
#include <dsd-neo/core/receive.h>
#include <dsd-neo/core/receive_types.h>
#include <dsd-neo/core/received_identity.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/source_alias.h>
#include <dsd-neo/core/staged_text.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/core/string_utils.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/core/talkgroup_policy.h>
#include <dsd-neo/core/time_format.h>
#include <dsd-neo/core/vocoder.h>
#include <dsd-neo/core/voice_chain.h>
#include <dsd-neo/core/wav_journal.h>
#include <dsd-neo/core/wav_recording.h>
#include <dsd-neo/dsp/analog_rx.h>
#include <dsd-neo/dsp/frame_sync.h>
#include <dsd-neo/dsp/sps_filters.h>
#include <dsd-neo/dsp/symbol.h>
#include <dsd-neo/engine/analog_call.h>
#include <dsd-neo/engine/channel_scan.h>
#include <dsd-neo/engine/engine.h>
#include <dsd-neo/engine/frame_processing.h>
#include <dsd-neo/engine/manual_tune.h>
#include <dsd-neo/engine/p25_bandplan_export.h>
#include <dsd-neo/engine/protocol_dispatch.h>
#include <dsd-neo/engine/scan_entry.h>
#include <dsd-neo/engine/scan_voice_gate.h>
#include <dsd-neo/engine/signal_search.h>
#include <dsd-neo/engine/slicer_thresholds.h>
#include <dsd-neo/engine/trunk_scan.h>
#include <dsd-neo/engine/trunk_tuning.h>
#include <dsd-neo/fec/block_codes.h>
#include <dsd-neo/io/control.h>
#include <dsd-neo/io/iq_net_spec.h>
#include <dsd-neo/io/iq_replay.h>
#include <dsd-neo/io/iq_replay_opts.h>
#include <dsd-neo/io/iq_types.h>
#include <dsd-neo/io/rigctl_client.h>
#include <dsd-neo/io/rtl_stream_c.h>
#include <dsd-neo/io/udp_input.h>
#include <dsd-neo/io/udp_socket_connect.h>
#include <dsd-neo/platform/atomic_compat.h>
#include <dsd-neo/platform/audio.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/input_backlog.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/platform/sockets.h>
#include <dsd-neo/platform/threading.h>
#include <dsd-neo/platform/timing.h>
#include <dsd-neo/protocol/dmr/dmr.h>
#include <dsd-neo/protocol/dmr/dmr_t3_channels.h>
#include <dsd-neo/protocol/dmr/dmr_trunk_sm.h>
#include <dsd-neo/protocol/dpmr/dpmr.h>
#include <dsd-neo/protocol/dstar/dstar.h>
#include <dsd-neo/protocol/edacs/edacs.h>
#include <dsd-neo/protocol/m17/m17.h>
#include <dsd-neo/protocol/nxdn/nxdn.h>
#include <dsd-neo/protocol/nxdn/nxdn_cc_hunt.h>
#include <dsd-neo/protocol/nxdn/nxdn_trunk_diag.h>
#include <dsd-neo/protocol/p25/p25_crypto.h>
#include <dsd-neo/protocol/p25/p25_sm_watchdog.h>
#include <dsd-neo/protocol/p25/p25_trunk_sm.h>
#include <dsd-neo/protocol/p25/p25p2_frame.h>
#include <dsd-neo/protocol/provoice/provoice.h>
#include <dsd-neo/protocol/tetra/tetra.h>
#include <dsd-neo/protocol/tetra/tetra_trunk_sm.h>
#include <dsd-neo/runtime/airspy_config.h>
#include <dsd-neo/runtime/analog_channel.h>
#include <dsd-neo/runtime/channel_scan_hooks.h>
#include <dsd-neo/runtime/cli.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/config_load_guard.h>
#include <dsd-neo/runtime/control_pump.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/exitflag.h>
#include <dsd-neo/runtime/fp_mode.h>
#include <dsd-neo/runtime/input_failure.h>
#include <dsd-neo/runtime/input_spec.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/m17_udp_hooks.h>
#include <dsd-neo/runtime/rdio_export.h>
#include <dsd-neo/runtime/rigctl_passband.h>
#include <dsd-neo/runtime/rtl_stream_metrics_hooks.h>
#include <dsd-neo/runtime/scan_mode.h>
#include <dsd-neo/runtime/shutdown.h>
#include <dsd-neo/runtime/signal_search_hooks.h>
#include <dsd-neo/runtime/spec_fields.h>
#include <dsd-neo/runtime/squelch.h>
#include <dsd-neo/runtime/telemetry.h>
#include <dsd-neo/runtime/trunk_cc_candidates.h>
#include <dsd-neo/runtime/trunk_scan_hooks.h>
#include <dsd-neo/runtime/trunk_tuning_hooks.h>
#include <dsd-neo/runtime/tuner_owner.h>
#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include "engine_hooks_install.h"
#include "engine_test_support.h"
#include "manual_tune_pending.h"
#include "scan_analog_internal.h"
#include "scan_landing.h"
#include "scan_owner.h"
#include "scan_quiet.h"
#include "scan_step_untyped.h"

struct CODEC2;
#ifdef USE_RADIO
#include <dsd-neo/runtime/scan_options.h>
#endif
#ifdef USE_RTLSDR
#include <dsd-neo/io/rtl_device.h>
#include <dsd-neo/io/rtl_device_select.h>
#endif

#ifdef USE_CODEC2
void codec2_destroy(struct CODEC2* codec2_state);
#endif

// Local caches to avoid redundant device I/O in hot paths. The rigctl frequency holds for one connection:
// dsd_engine_rigctl_tune_cache_forget() empties it once rigctl reconnects (issue #589). The legacy leg keeps no copy of
// the -B it sent: the client's record of the peer skips a repeat (SetModulationKind()), and every request that changes
// the peer's passband (a live width, a scan's restore, a manual tune; issue #621) updates that record, where a copy
// here would go stale.
static long int s_last_rigctl_freq = -1;
static uint64_t s_no_carrier_generic_recovery_request_id = 0U;
static uint64_t s_no_carrier_generic_recovery_expected_generation = 0U;
static const dsd_state* s_no_carrier_generic_recovery_state = NULL;
static long s_no_carrier_generic_recovery_cc = 0;
#ifdef USE_RADIO
static uint32_t s_last_rtl_freq = 0;
#endif
/* The newest correlated tune request when the caches above were last checked. A grant, a control-channel hunt or any
   other tune through the trunk tuning hooks moves the radio without writing them, so one issued since makes both
   stale: a direct return to a cached frequency must not be skipped while the radio sits on a voice channel. */
static uint64_t s_legacy_tune_cache_request = 0U;

static void
legacy_tune_caches_expire_if_stale(void) {
    const uint64_t newest = dsd_trunk_tuning_last_request();
    if (newest != s_legacy_tune_cache_request) {
        s_last_rigctl_freq = -1;
#ifdef USE_RADIO
        s_last_rtl_freq = 0;
#endif
        s_legacy_tune_cache_request = newest;
    }
}

static void
no_carrier_clear_generic_recovery_tracking(void) {
    s_no_carrier_generic_recovery_request_id = 0U;
    s_no_carrier_generic_recovery_expected_generation = 0U;
    s_no_carrier_generic_recovery_state = NULL;
    s_no_carrier_generic_recovery_cc = 0;
}

void
dsd_engine_rigctl_tune_cache_forget(void) {
    s_last_rigctl_freq = -1;
}

void
dsd_engine_rigctl_landing_forget(dsd_state* state) {
    dsd_engine_scan_landing_forget(state);
    /* So is the control channel the P25 machine's last rate-bearing tune landed on: a reconnect begins no correlated
       tune that would retire it. */
    if (state) {
        p25_sm_forget_cc_rate_binding(p25_sm_get_ctx());
    }
}

void
dsd_engine_legacy_tune_caches_forget(void) {
    s_last_rigctl_freq = -1;
#ifdef USE_RADIO
    s_last_rtl_freq = 0;
#endif
}

static void
reset_device_io_caches(void) {
    dsd_engine_legacy_tune_caches_forget();
    no_carrier_clear_generic_recovery_tracking();
    dsd_trunk_tuning_requests_reset();
}

static int
dsd_parse_int_arg(const char* token, int* out) {
    if (!token || !out || token[0] == '\0') {
        return -1;
    }

    errno = 0;
    char* end = NULL;
    long value = strtol(token, &end, 10);
    if (errno != 0 || end == token || value < INT_MIN || value > INT_MAX) {
        return -1;
    }
    *out = (int)value;
    return 0;
}

#ifdef USE_RADIO
/*
 * The RTL FSK modem handles normal timing reacquisition locally. This fallback
 * clears queued RTL output, so keep it as a last-resort watchdog for sustained
 * no-sync periods instead of firing inside short DMR call gaps.
 */
static const double RTL_FSK_NO_SYNC_REACQUIRE_GAP_S = 10.000;
static const double RTL_FSK_NO_SYNC_REACQUIRE_COOLDOWN_S = 0.750;

static time_t
max_time_t(time_t a, time_t b) {
    return (a > b) ? a : b;
}

static double
max_double(double a, double b) {
    return (a > b) ? a : b;
}

static int
rtl_fsk_reacquire_output_is_fsk(void) {
    int output_kind = dsd_rtl_stream_metrics_hook_output_kind();
    if (output_kind == 0) {
        output_kind = rtl_stream_get_output_kind();
    }
    return output_kind == RTL_STREAM_OUTPUT_FSK_DISCRIMINATOR;
}

static void
rtl_fsk_reacquire_mark_sync(dsd_state* state, time_t now, double nowm) {
    state->rtl_fsk_reacquire_last_sync_time = now;
    state->rtl_fsk_reacquire_last_sync_m = nowm;
    state->rtl_fsk_reacquire_gap_start_m = 0.0;
}

static int
rtl_fsk_reacquire_seed_if_needed(dsd_state* state, time_t latest_sync_time, double latest_sync_m, double nowm) {
    if (state->rtl_fsk_reacquire_last_sync_time != 0 || state->rtl_fsk_reacquire_last_sync_m > 0.0) {
        return 0;
    }
    state->rtl_fsk_reacquire_last_sync_time = latest_sync_time;
    state->rtl_fsk_reacquire_last_sync_m = (latest_sync_m > 0.0) ? latest_sync_m : nowm;
    state->rtl_fsk_reacquire_gap_start_m = nowm;
    return 1;
}

static int
rtl_fsk_reacquire_update_if_new_sync(dsd_state* state, time_t latest_sync_time, double latest_sync_m) {
    if (latest_sync_time <= state->rtl_fsk_reacquire_last_sync_time
        && latest_sync_m <= state->rtl_fsk_reacquire_last_sync_m) {
        return 0;
    }
    state->rtl_fsk_reacquire_last_sync_time = latest_sync_time;
    state->rtl_fsk_reacquire_last_sync_m = latest_sync_m;
    state->rtl_fsk_reacquire_gap_start_m = 0.0;
    return 1;
}

static int
rtl_fsk_reacquire_gap_ready(const dsd_state* state, double nowm, double gap_s, double cooldown_s) {
    if (state->rtl_fsk_reacquire_gap_start_m <= 0.0) {
        return 0;
    }
    if ((nowm - state->rtl_fsk_reacquire_gap_start_m) < gap_s) {
        return 0;
    }
    if (state->rtl_fsk_reacquire_last_request_m > 0.0
        && (nowm - state->rtl_fsk_reacquire_last_request_m) < cooldown_s) {
        return 0;
    }
    return 1;
}

static void
maybe_request_rtl_fsk_reacquire_on_no_sync(const dsd_opts* opts, dsd_state* state, time_t now) {
    if (!opts || !state || opts->audio_in_type != AUDIO_IN_RTL || !state->rtl_ctx) {
        return;
    }
    if (!rtl_fsk_reacquire_output_is_fsk()) {
        state->rtl_fsk_reacquire_gap_start_m = 0.0;
        return;
    }

    double nowm = dsd_decode_now_mono_s();
    time_t latest_sync_time = max_time_t(state->last_cc_sync_time, state->last_vc_sync_time);
    double latest_sync_m = max_double(state->last_cc_sync_time_m, state->last_vc_sync_time_m);

    if (state->lastsynctype != DSD_SYNC_NONE) {
        rtl_fsk_reacquire_mark_sync(state, now, nowm);
        return;
    }

    if (rtl_fsk_reacquire_seed_if_needed(state, latest_sync_time, latest_sync_m, nowm)) {
        return;
    }

    if (rtl_fsk_reacquire_update_if_new_sync(state, latest_sync_time, latest_sync_m)) {
        return;
    }

    if (state->rtl_fsk_reacquire_gap_start_m <= 0.0) {
        state->rtl_fsk_reacquire_gap_start_m = nowm;
        return;
    }
    if (!rtl_fsk_reacquire_gap_ready(state, nowm, RTL_FSK_NO_SYNC_REACQUIRE_GAP_S,
                                     RTL_FSK_NO_SYNC_REACQUIRE_COOLDOWN_S)) {
        return;
    }
    if (rtl_stream_request_fsk_reacquire() > 0) {
        state->rtl_fsk_reacquire_last_request_m = nowm;
    }
}
#endif

// Small helpers to efficiently set fixed-width strings
static inline void
set_spaces(char* buf, size_t count) {
    DSD_MEMSET(buf, ' ', count);
    buf[count] = '\0';
}

static inline void
set_underscores(char* buf, size_t count) {
    DSD_MEMSET(buf, '_', count);
    buf[count] = '\0';
}

/* The exit autosave (issue #1024): with @p run_processed 0 (a session that ended before it processed its input: a
   start that failed, a Stop during the start), while a config file load has not applied
   (dsd_config_load_guard_held()), or while an I/Q replay's kept [input] cannot carry the session's analog monitor
   (dsd_state::config_composition, issue #1027), it writes nothing and says so, so the file the session loaded, or the
   file a load refused, is left as it is. Each hold is its own: one lifting leaves the others. */
static void
autosave_user_config(const dsd_opts* opts, dsd_state* state, int run_processed) {
    if (!opts || !state) {
        return;
    }
    if (!state->config_autosave_enabled) {
        return;
    }

    const char* path = NULL;
    if (state->config_autosave_path[0] != '\0') {
        path = state->config_autosave_path;
    } else {
        path = dsd_user_config_default_path();
        if (!path || !*path) {
            return;
        }
    }
    if (!run_processed) {
        LOG_INFO("NOTICE: Configuration not autosaved: the session processed no input, so %s is left as it is.\n",
                 path);
        return;
    }
    if (dsd_config_load_guard_held()) {
        LOG_INFO("NOTICE: Configuration not autosaved: a config load did not apply, so %s is left as it is.\n", path);
        return;
    }
    if (state->config_composition == DSD_CONFIG_COMPOSITION_UNJUDGED) {
        /* A judgement that ran out of memory left it unjudged (issue #1027): judged now, before anything is written. */
        (void)dsd_config_composition_judge(opts, state, NULL, 0U);
    }
    if (state->config_composition == DSD_CONFIG_COMPOSITION_UNJUDGED) {
        LOG_WARN("WARNING: Configuration not autosaved: whether the config this session would save can be saved could "
                 "not be judged (out of memory), so %s is left as it is.\n",
                 path);
        return;
    }
    if (state->config_composition == DSD_CONFIG_COMPOSITION_HELD) {
        LOG_INFO("NOTICE: Configuration not autosaved: the [input] this replay saves cannot carry the session's analog "
                 "monitor (see the warning above), so %s is left as it is.\n",
                 path);
        return;
    }
    /* A path naming a DSD_NEO_ variable, however it was set (the start, a live load, Save As, the API, the default):
       the session's settings may have changed it to name another file (issue #947). */
    if (dsd_user_config_path_names_session_variable(path)) {
        LOG_WARN("WARNING: Configuration not autosaved: %s names a DSD_NEO_ variable, which the session's settings "
                 "may change.\n",
                 path);
        return;
    }

    dsdneoUserConfig cfg;
    dsd_snapshot_opts_to_user_config(opts, state, &cfg);
    if (dsd_user_config_save_atomic(path, &cfg) == 0) {
        LOG_DEBUG("Autosaved configuration to %s\n", path);
    } else {
        LOG_WARN("WARNING: Failed to save configuration to %s\n", path);
    }
}

static int
import_global_channel_map_if_needed(dsd_opts* opts, dsd_state* state) {
    const int trunk_or_scan = (opts->trunk_enable == 1) || (opts->scanner_mode == 1);
    if (opts->trunk_scan_enabled == 1 && opts->chan_in_file[0] != '\0') {
        LOG_ERROR("Trunk scan does not allow global channel maps; use per-target chan_csv values.\n");
        return -1;
    }

    if (trunk_or_scan && opts->trunk_scan_enabled != 1 && opts->chan_in_file[0] != '\0' && state->lcn_freq_count == 0) {
        if (csvChanImport(opts, state) != 0) {
            return -1;
        }
        LOG_INFO("NOTICE: Imported channel map from %s\n", opts->chan_in_file);
        dsd_scan_row_keys_warn_if_unused(state, opts->scanner_mode);
        dsd_scan_option_baseline configured;
        dsd_scan_option_baseline_configured(opts, state, &configured);
        csvChanWarnUnreachableNames(state, &configured);
        /* A config file's -Y list, or one the command line read no row from: the command line checked a list it
           imported rows from (issue #527). */
        if (opts->scanner_mode == 1) {
            (void)dsd_scan_mode_warn_tone_filter_unused(opts, state,
                                                        dsd_channel_modes_conventional_hear_tones(opts, state));
        }
    }
    return 0;
}

/* A user P25 band plan seeds the IDEN tables for any P25 decode, trunked or not, so this is not
 * gated on trunk_enable. A store that is already filled means the CLI flag applied the file
 * itself; only a path that arrived through the config file is still owed an import here. */
static int
import_global_p25_bandplan_if_needed(dsd_opts* opts, dsd_state* state) {
    if (opts->p25_bandplan_in_file[0] == '\0') {
        return 0;
    }
    if (opts->trunk_scan_enabled == 1) {
        LOG_ERROR("Trunk scan does not allow a global P25 band plan; use per-target p25_bandplan_csv values.\n");
        return -1;
    }
    if (state->p25_bandplan_row_count == 0) {
        if (csvP25BandplanImport(opts, state) != 0) {
            return -1;
        }
        LOG_INFO("NOTICE: Imported P25 band plan from %s\n", opts->p25_bandplan_in_file);
    }
    return 0;
}

/* Whether the run decodes frames (liveScanner()). MBE playback (-r), the M17 encoders and the M17 UDP/IP decoder (-fU)
 * run their own loop instead (dsd_engine_run_dispatch_frameless_mode()), whatever the decode mode says. */
static int
dsd_engine_run_decodes_frames(const dsd_opts* opts) {
    return opts->playfiles != 1 && opts->m17encoder != 1 && opts->m17encoderbrt != 1 && opts->m17encoderpkt != 1
           && opts->m17decoderip != 1;
}

/* The startup channel map's rows are the map file's (dmr_t3_chan_note_map_loaded()), as a live import makes them. The
 * DMR record is made here, before the first frame, so a checked grant for a mapped channel keeps its Tier III evidence
 * (the grant path never allocates the record). A state that already has the record (a host reusing it for another run)
 * keeps the origins it holds; without one, every row already reads as the file's. A trunk scan loads each target's map
 * itself. */
static void
note_startup_channel_map(const dsd_opts* opts, dsd_state* state) {
    if (opts->chan_in_file[0] != '\0' && opts->trunk_scan_enabled != 1 && !dmr_t3_chan_recorded(state)) {
        dmr_t3_chan_note_map_loaded(state);
    }
}

/* The user's Tier III channels (--dmr-chan-overrides, discussion #900 F3), which DMR's lookups read over the channel
 * map: applied here, before the first frame. Only a session that decodes DMR frames and runs no trunk scan takes them,
 * judged on the options as the config file (its [mode] decode), the profile and the command line left them: no Tier III
 * lookup runs in a session without DMR, nor in a run mode that decodes no frames, and a trunk scan keeps each target's
 * own channels. Any other session starts without the file, with one notice, and never opens it (the command line only
 * keeps the path), so a missing file stops nothing there. A session that takes it opens it here: a file that is
 * missing or cannot be read stops the start, as a channel map does; a bad row is skipped with a warning. */
static int
import_dmr_chan_overrides_if_needed(dsd_opts* opts, dsd_state* state) {
    if (opts->dmr_chan_overrides_file[0] == '\0') {
        return 0;
    }
    if (!dsd_engine_run_decodes_frames(opts)) {
        LOG_INFO("NOTICE: DMR Tier III channels in %s not applied: this run mode decodes no frames.\n",
                 opts->dmr_chan_overrides_file);
        return 0;
    }
    if (opts->frame_dmr != 1) {
        LOG_INFO("NOTICE: DMR Tier III channels in %s not applied: this session does not decode DMR.\n",
                 opts->dmr_chan_overrides_file);
        return 0;
    }
    if (opts->trunk_scan_enabled == 1) {
        LOG_INFO("NOTICE: DMR Tier III channels in %s not applied: a trunk scan uses each target's own channel map.\n",
                 opts->dmr_chan_overrides_file);
        return 0;
    }
    return dmr_t3_overlay_load_csv(opts, state, opts->dmr_chan_overrides_file) < 0 ? -1 : 0;
}

static const char*
group_import_failure_text(dsd_group_import_failure failure) {
    switch (failure) {
        case DSD_GROUP_IMPORT_NOT_FOUND: return "the file was not found";
        case DSD_GROUP_IMPORT_NO_MEMORY: return "out of memory";
        default: return "it could not be read";
    }
}

/* A configured group file is loaded whatever the trunking state, as -G loads it: conventional decoding names and
 * filters talkgroups by it too, and a list left empty would be saved over the file, from that empty table, at its
 * first edit. A store already filled means -G read it. One that does not load stops a trunking start, as before; with
 * trunking off, which never read it before, the start goes on without it, with one warning (the open is quiet, so no
 * error is logged for a start that carries on), and nothing can be written over the file: a missing file is the
 * list's zero-row baseline (a file appearing there later refuses the first save), and one that could not be read is
 * marked incomplete (never written back). */
static int
import_group_csv_if_needed(dsd_opts* opts, dsd_state* state) {
    // A list marked incomplete was already read, and logged, from this file: reading it again would not complete it.
    if (opts->group_in_file[0] == '\0' || dsd_tg_policy_has_entries(state) || dsd_tg_policy_incomplete(state)) {
        return 0;
    }
    const int trunking = opts->trunk_enable == 1 || opts->trunk_scan_enabled == 1;
    dsd_group_import_failure failure = DSD_GROUP_IMPORT_OK;
    if (csvGroupImportPathReported(opts->group_in_file, state, !trunking, &failure) == 0) {
        LOG_INFO("NOTICE: Imported group list from %s\n", opts->group_in_file);
        return 0;
    }
    if (trunking) {
        return -1;
    }
    LOG_WARN("WARNING: Group list '%s' not loaded: %s; continuing without it.\n", opts->group_in_file,
             group_import_failure_text(failure));
    return 0;
}

/* Source labels apply to conventional decode as well as trunking. */
static int
import_src_csv_if_needed(dsd_opts* opts, dsd_state* state) {
    if (opts->src_in_file[0] != '\0' && !dsd_source_alias_loaded(state)) {
        if (csvSrcImport(opts, state) != 0) {
            LOG_WARN("Unable to load source ID list '%s'; continuing without imported source aliases.\n",
                     opts->src_in_file);
            return 0;
        }
        LOG_INFO("NOTICE: Imported source ID list from %s\n", opts->src_in_file);
    }
    return 0;
}

static int
import_trunking_csvs_if_needed(dsd_opts* opts, dsd_state* state) {
    if (!opts || !state) {
        return 0;
    }
    if (import_global_channel_map_if_needed(opts, state) != 0) {
        return -1;
    }
    note_startup_channel_map(opts, state);
    if (import_global_p25_bandplan_if_needed(opts, state) != 0) {
        return -1;
    }
    if (import_dmr_chan_overrides_if_needed(opts, state) != 0) {
        return -1;
    }
    if (import_group_csv_if_needed(opts, state) != 0) {
        return -1;
    }
    return import_src_csv_if_needed(opts, state);
}

/* Whether the run opens its per-call WAVs at start (open_recording_outputs_if_needed()). */
static int
per_call_recording_opens_at_start(const dsd_opts* opts) {
    return opts->dmr_stereo_wav == 1 && opts->wav_out_f == NULL && opts->wav_out_fR == NULL;
}

/* The outputs a run's start could not open or create (issue #1023), for the one toast that names them: each opener
   has logged its own failure, so these are only counted, with the first one's name kept. */
typedef struct {
    int count;
    char first[128]; /* the first one's base name */
} engine_output_failures;

/* The last part of @p path: a file's name, or a folder's own name without the separators that end it. */
static void
engine_output_base_name(const char* path, char* out, size_t out_size) {
#ifdef _WIN32
#define ENGINE_PATH_SEPARATOR(c) ((c) == '/' || (c) == '\\')
#else
#define ENGINE_PATH_SEPARATOR(c) ((c) == '/')
#endif
    size_t end = strlen(path);
    while (end > 1U && ENGINE_PATH_SEPARATOR(path[end - 1U])) {
        end--;
    }
    size_t start = end;
    while (start > 0U && !ENGINE_PATH_SEPARATOR(path[start - 1U])) {
        start--;
    }
#undef ENGINE_PATH_SEPARATOR
    DSD_SNPRINTF(out, out_size, "%.*s", (int)(end - start), path + start);
}

static void
engine_output_failed(engine_output_failures* failures, const char* path) {
    if (failures->count++ == 0) {
        engine_output_base_name(path, failures->first, sizeof failures->first);
    }
}

/* The toast: the output that did not open, or how many did and the first; decoding goes on either way. It fits ui_msg
   whole: a name too long is cut (on a UTF-8 character's boundary), never the way to the log. */
static void
engine_toast_output_failures(dsd_state* state, const engine_output_failures* failures) {
    if (failures->count == 0) {
        return;
    }
    int name_len = (int)strlen(failures->first);
    for (;;) {
        const int n = failures->count == 1 ? DSD_SNPRINTF(state->ui_msg, sizeof state->ui_msg,
                                                          "Failed: Output open -> %.*s; decoding goes on without it "
                                                          "(see log)",
                                                          name_len, failures->first)
                                           : DSD_SNPRINTF(state->ui_msg, sizeof state->ui_msg,
                                                          "Failed: %d outputs did not open (first: %.*s); decoding "
                                                          "goes on without them (see log)",
                                                          failures->count, name_len, failures->first);
        if (n < 0 || (size_t)n < sizeof state->ui_msg || name_len == 0) {
            break;
        }
        name_len -= n - (int)(sizeof state->ui_msg - 1U);
        name_len = name_len > 0 ? name_len : 0;
        while (name_len > 0 && ((unsigned char)failures->first[name_len] & 0xC0U) == 0x80U) {
            name_len--;
        }
    }
    dsd_state_toast_publish(state, dsd_realtime_time() + 8);
}

/* One folder the run's start creates (engine_create_output_folders()). */
typedef struct {
    const char* path;
    const char* purpose; /* "to save ..." in its notice */
    int pending;         /* not created yet, nor found as a folder */
    int failed;          /* the name exists and is no folder */
    int error;           /* errno of the last mkdir that failed, 0 when the platform gave none */
    uint8_t* ready;      /* set to 1 once the folder is there; may be NULL */
} engine_output_folder;

/* One pass over the requests: each that is now a folder (found or created) is done. Returns how many it created. */
static int
engine_output_folders_pass(engine_output_folder* folders, int count) {
    int created = 0;
    for (int i = 0; i < count; i++) {
        engine_output_folder* f = &folders[i];
        if (!f->pending) {
            continue;
        }
        dsd_stat_t st;
        if (dsd_stat_path(f->path, &st) == 0) {
            f->pending = 0;
            f->failed = S_ISDIR(st.st_mode) ? 0 : 1;
        } else {
            errno = 0;
            if (dsd_mkdir(f->path, 0700) == 0) {
                LOG_INFO("NOTICE: Creating directory %s %s\n", f->path, f->purpose);
                f->pending = 0;
                created++;
            } else {
                f->error = errno;
            }
        }
        if (!f->pending && !f->failed && f->ready != NULL) {
            *f->ready = 1;
        }
    }
    return created;
}

/* Whether a request before @p i names the same folder, spelled the same: that one reports it. */
static int
engine_output_folder_named_before(const engine_output_folder* folders, int i) {
    for (int j = 0; j < i; j++) {
        if (strcmp(folders[j].path, folders[i].path) == 0) {
            return 1;
        }
    }
    return 0;
}

/* The folders the session's outputs go in, created when the run starts (issue #1023): the MBE folder (-d), ./DSP for
   -Q, and the per-call folder (-7) when per-call recording opens at start, ahead of the journal's open (a journal
   named inside a new folder, issue #708). Only the final requests: a repeated -d or -Q keeps its last value. One may be
   the parent of another, in either order and in any spelling (`-d "$PWD/rec" -P -7 rec/calls`): a request whose
   parent is missing is tried again while a pass creates something, so no path needs comparing. A request that is still
   missing after the last pass, or names something that is no folder, is reported once and counted in @p failures (once
   for requests that name it alike); its outputs then fail as they open, and decoding goes on. */
static void
engine_create_output_folders(dsd_opts* opts, engine_output_failures* failures) {
    engine_output_folder folders[3];
    int count = 0;
    opts->mbe_out_dir_ready = 0;
    if (opts->mbe_out_dir[0] != '\0') {
        folders[count++] = (engine_output_folder){opts->mbe_out_dir,       "to save mbe+ processed files", 1, 0, 0,
                                                  &opts->mbe_out_dir_ready};
    }
    if (opts->use_dsp_output == 1) {
        folders[count++] =
            (engine_output_folder){"./DSP", "to save DSP Structured or M17 Binary Stream files", 1, 0, 0, NULL};
    }
    if (per_call_recording_opens_at_start(opts) && opts->wav_out_dir[0] != '\0') {
        folders[count++] = (engine_output_folder){opts->wav_out_dir, "to save decoded wav files", 1, 0, 0, NULL};
    }
    for (int pass = 0; pass < count; pass++) {
        if (engine_output_folders_pass(folders, count) == 0) {
            break;
        }
    }
    for (int i = 0; i < count; i++) {
        const engine_output_folder* f = &folders[i];
        if (engine_output_folder_named_before(folders, i)) {
            continue;
        }
        if (f->failed) {
            LOG_ERROR("Error - could not create folder %s: a file of that name is in the way\n", f->path);
        } else if (f->pending && f->error != 0) {
            LOG_ERROR("Error - could not create folder %s: %s\n", f->path, strerror(f->error));
        } else if (f->pending) {
            LOG_ERROR("Error - could not create folder %s\n", f->path);
        }
        if (f->failed || f->pending) {
            engine_output_failed(failures, f->path);
        }
    }
}

/* The run's recordings, opened when it starts: the per-call slot files (-P), or the static WAV (-w, the config's
   static_wav), and the raw WAV (-6, the config's raw_wav). Each opener reports its own failure, counted in
   @p failures (the per-call recording once, by its folder); the notice follows only a file that opened. */
static void
open_recording_outputs_if_needed(dsd_opts* opts, dsd_state* state, engine_output_failures* failures) {
    if (!opts || !state) {
        return;
    }

    /* -P opens nothing while it is parsed: the per-call files open here, in the folder the whole command line and
       config name, after the decode clock has moved onto a replay's capture (issue #708). The folder is there by now
       (engine_create_output_folders()). */
    if (per_call_recording_opens_at_start(opts)) {
        opts->wav_out_f = open_wav_file(opts->wav_out_dir, opts->wav_out_file, sizeof opts->wav_out_file, 8000, 0);
        opts->wav_out_fR = open_wav_file(opts->wav_out_dir, opts->wav_out_fileR, sizeof opts->wav_out_fileR, 8000, 0);
        opts->wav_out_open_time = dsd_decode_time();
        opts->wav_out_open_timeR = opts->wav_out_open_time;
        // A slot that did not open tries again at its first call end (issue #708).
        opts->wav_out_reopen = (opts->wav_out_f == NULL ? 1 : 0) | (opts->wav_out_fR == NULL ? 2 : 0);
        if (opts->wav_out_reopen != 0) {
            engine_output_failed(failures, opts->wav_out_dir);
        }
    } else if (opts->static_wav_file == 1 && opts->wav_out_f == NULL && opts->wav_out_file[0] != '\0') {
        openWavOutFileLR(opts, state);
        if (opts->wav_out_f != NULL) {
            LOG_INFO("NOTICE: Static WAV output: %s\n", opts->wav_out_file);
        } else {
            engine_output_failed(failures, opts->wav_out_file);
        }
    }

    if (opts->wav_out_file_raw[0] != '\0' && opts->wav_out_raw == NULL) {
        openWavOutFileRaw(opts, state);
        if (opts->wav_out_raw != NULL) {
            LOG_INFO("NOTICE: Raw audio WAV output: %s\n", opts->wav_out_file_raw);
        } else {
            engine_output_failed(failures, opts->wav_out_file_raw);
        }
    }
}

/* The symbol capture -c asked for, opened once when the run starts; the opener reports a failure, counted in
   @p failures. */
static void
open_requested_symbol_capture(dsd_opts* opts, dsd_state* state, engine_output_failures* failures) {
    if (!opts->symbol_out_open_at_start) {
        return;
    }
    opts->symbol_out_open_at_start = 0;
    if (opts->symbol_out_file[0] == '\0') {
        return;
    }
    if (openSymbolOutFile(opts, state) == 0) {
        LOG_INFO("NOTICE: Saving symbol capture to %s\n", opts->symbol_out_file);
    } else {
        engine_output_failed(failures, opts->symbol_out_file);
    }
}

/* A run's own output state, dropped when the run ends or a session is given up (issue #1023): the -c request, the
   per-call slots' retry bits and the MBE folder's mark. A retry bit alone opens a slot at a call's end (dsd_events.c),
   so one left from an earlier run would create a file in a run that never started. */
static void
engine_forget_output_requests(dsd_opts* opts) {
    opts->symbol_out_open_at_start = 0;
    opts->wav_out_reopen = 0;
    opts->mbe_out_dir_ready = 0;
}

static int
analog_filter_rate_hz(const dsd_opts* opts, const dsd_state* state) {
#ifndef USE_RADIO
    UNUSED(state);
#endif
    if (!opts) {
        return 48000;
    }
#ifdef USE_RADIO
    if (opts->audio_in_type == AUDIO_IN_RTL && state && state->rtl_ctx) {
        uint32_t Fs = rtl_stream_output_rate(state->rtl_ctx);
        if (Fs > 0) {
            return (int)Fs;
        }
    }
#endif
    switch (opts->audio_in_type) {
        case AUDIO_IN_PULSE:
            if (opts->pulse_digi_rate_in > 0) {
                return opts->pulse_digi_rate_in;
            }
            break;
        case AUDIO_IN_STDIN:
        case AUDIO_IN_WAV:
        case AUDIO_IN_UDP:
        case AUDIO_IN_TCP:
            if (opts->wav_sample_rate > 0) {
                return dsd_opts_effective_input_rate(opts);
            }
            break;
        default: break;
    }
    if (opts->pulse_raw_rate_out > 0) {
        return opts->pulse_raw_rate_out;
    }
    return 48000;
}

/* Whether a signal was taken since the run boundary: 0 or 1, cleared when a run begins and when it ends
   (dsd_engine_run_with_lifecycle()), so a stop that ended one run never counts against the next. */
static atomic_int s_signal_stops;
/* 1 while a run that installs the engine's handlers runs: only then does a second signal end the process. Outside a
   run (a host that ran one and goes on), and in a run with the handlers turned off, the handlers an earlier run
   installed stay in place but only raise the exit flag. */
static atomic_int s_signal_run_owns;
#if DSD_PLATFORM_POSIX
/* A POSIX handler interrupts whatever the thread was doing, so the latch must never take a lock. The Windows C runtime
   runs SIGINT/SIGBREAK handlers on a console control thread of their own, where the atomics' cross-thread guarantee
   is what matters (MSVC's C11 atomics do not report ATOMIC_INT_LOCK_FREE as 2). */
_Static_assert(ATOMIC_INT_LOCK_FREE == 2, "the interrupt latch is exchanged in a signal handler");
#endif

/* The handler's raise of the exit flag: a sequentially consistent store, as the host's stop latch makes
   (shutdown.c), so it is ordered against the run's reset of the flag (engine_signal_restore_stop()).
   dsd_exitflag_store() is a release store. Async-signal-safe: one atomic store. */
static void
engine_signal_raise_exitflag(void) {
#if defined(__GNUC__) || defined(__clang__)
    __atomic_store_n(&exitflag, (uint8_t)1, __ATOMIC_SEQ_CST);
#elif defined(_MSC_VER)
    /* A locked exchange is a full barrier. */
    (void)_InterlockedExchange8((volatile char*)&exitflag, (char)1);
#else
    exitflag = 1;
#endif
}

/* A second interrupt ends the process now: the signal's default action, raised again. */
static void
dsd_engine_signal_end_process(int sgnl) {
    (void)signal(sgnl, SIG_DFL);
    (void)raise(sgnl);
}

static void (*s_signal_end)(int) = dsd_engine_signal_end_process;

/* The first SIGINT, SIGTERM or SIGHUP of a run asks it to stop, and its shutdown finalizes the recordings and logs. A
   second one, while that stop is pending and the run owns the handlers, ends the process at once and skips the normal
   shutdown: a step that does not read the exit flag (an open that waits, as a FIFO's does for its reader, issue #1023)
   cannot hold the process. The first one is taken by one atomic exchange, so of two that arrive together (on two
   threads, or one interrupting the other's handler) exactly one stops gracefully and the other ends the process. The
   flag is raised with a seq_cst store, ordered against the run's reset (engine_signal_restore_stop()). Only atomic
   operations, signal() and raise(): async-signal-safe. */
static void
dsd_engine_signal_handler(int sgnl) {
    if (atomic_exchange(&s_signal_stops, 1) != 0 && atomic_load(&s_signal_run_owns) != 0) {
        s_signal_end(sgnl);
        return;
    }
    engine_signal_raise_exitflag();
}

/* Whether the runtime config lets the engine install its signal handlers (dsd_engine_install_signal_handlers()). */
static int
engine_signal_handlers_enabled(void) {
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    return !(cfg && cfg->no_signal_handlers_enable);
}

/* A run begins: no signal taken yet, and the run owns the handlers when it installs them. */
static void
engine_signal_run_begin(void) {
    atomic_store(&s_signal_stops, 0);
    atomic_store(&s_signal_run_owns, engine_signal_handlers_enabled());
}

/* The run ended: a later signal only raises the exit flag. */
static void
engine_signal_run_end(void) {
    atomic_store(&s_signal_run_owns, 0);
    atomic_store(&s_signal_stops, 0);
}

/* Right after the run's reset of the exit flag (dsd_exitflag_reset_for_run()): a signal taken since the run boundary
   stops this run. The handler's exchange and flag store, the reset's clear and this load are all sequentially
   consistent: in their one total order either this load sees the latch and raises the flag again, or the handler's
   store comes after the clear. A stop that races the reset is never lost. */
static void
engine_signal_restore_stop(void) {
    if (atomic_load(&s_signal_stops) != 0) {
        engine_signal_raise_exitflag();
    }
}

void
dsd_engine_test_signal(int sgnl) {
    dsd_engine_signal_handler(sgnl);
}

void
dsd_engine_test_set_signal_end(void (*end)(int sgnl)) {
    s_signal_end = end != NULL ? end : dsd_engine_signal_end_process;
}

void
dsd_engine_test_signal_reset(int run_owns) {
    atomic_store(&s_signal_stops, 0);
    atomic_store(&s_signal_run_owns, run_owns != 0);
}

static int
dsd_engine_setup_parse_m17_udp_input(dsd_opts* opts) {
    if (!dsd_opts_audio_in_dev_is_m17udp_spec(opts->audio_in_dev)) {
        return 0;
    }
    if (dsd_endpoint_spec_read(opts->audio_in_dev, 1, opts->m17_hostname, sizeof opts->m17_hostname, &opts->m17_portno)
        != 0) {
        return -1;
    }
    LOG_INFO("NOTICE: M17 UDP IP Frame Input: %s:%d\n", opts->m17_hostname, opts->m17_portno);
    return 0;
}

static int
dsd_engine_setup_parse_udp_input(dsd_opts* opts) {
    if (!dsd_opts_audio_in_dev_is_udp_spec(opts->audio_in_dev)) {
        return 0;
    }
    /* Port 0 is the default 7355, as it always was for a UDP input. */
    if (dsd_endpoint_spec_read(opts->audio_in_dev, 0, opts->udp_in_bindaddr, sizeof opts->udp_in_bindaddr,
                               &opts->udp_in_portno)
        != 0) {
        return -1;
    }
    if (opts->udp_in_portno == 0) {
        opts->udp_in_portno = 7355;
    }
    if (opts->udp_in_bindaddr[0] == '\0') {
        DSD_SNPRINTF(opts->udp_in_bindaddr, sizeof(opts->udp_in_bindaddr), "%s", "127.0.0.1");
    }
    LOG_INFO("NOTICE: UDP Direct Input: %s:%d\n", opts->udp_in_bindaddr, opts->udp_in_portno);
    return 0;
}

/* The output -o (or a host, or a config) named, read the one way the CLI's value check reads it (issue #1037). */
static dsd_output_backend
dsd_engine_output_backend(const dsd_opts* opts) {
    dsd_output_backend backend = DSD_OUTPUT_BACKEND_NONE;
    (void)dsd_output_spec_classify(opts->audio_out_dev, &backend);
    return backend;
}

/* An output that is none refuses the start before any input opens (an unknown name never falls back to Pulse); one
   in another case is read as its lower-case scheme. -1 when refused. */
static int
dsd_engine_setup_check_output(dsd_opts* opts) {
    const dsd_output_spec_status st = dsd_output_spec_classify(opts->audio_out_dev, NULL);
    if (st == DSD_OUTPUT_SPEC_BAD_PORT) {
        /* Said as the endpoint reader always said it, naming the port and the spec (a host's own value: the command
           line's is refused before any start). */
        char host[sizeof opts->udp_hostname];
        int port = 0;
        host[0] = '\0';
        (void)dsd_endpoint_spec_read(opts->audio_out_dev, 1, host, sizeof host, &port);
        return -1;
    }
    if (st != DSD_OUTPUT_SPEC_OK) {
        LOG_ERROR("Invalid audio output (-o): %s\n", dsd_output_spec_refusal(st));
        return -1;
    }
    dsd_output_spec_normalize_scheme(opts->audio_out_dev);
    return 0;
}

static int
dsd_engine_setup_parse_m17_udp_output(dsd_opts* opts) {
    if (dsd_engine_output_backend(opts) != DSD_OUTPUT_BACKEND_M17UDP) {
        return 0;
    }
    if (dsd_endpoint_spec_read(opts->audio_out_dev, 1, opts->m17_hostname, sizeof opts->m17_hostname, &opts->m17_portno)
        != 0) {
        return -1;
    }
    LOG_INFO("NOTICE: M17 UDP IP Frame Output: %s:%d\n", opts->m17_hostname, opts->m17_portno);
    opts->m17_use_ip = 1;
    opts->audio_out_type = 9;
    return 0;
}

/* A stop ends the wait for a peer that answers nothing, which otherwise lasts the system's own connect timeout. */
static int
engine_connect_cancelled(void* context) {
    (void)context;
    return dsd_exitflag_load() == 1;
}

static int
dsd_engine_setup_parse_tcp_input(dsd_opts* opts, dsd_state* state) {
    if (!dsd_opts_audio_in_dev_is_tcp_spec(opts->audio_in_dev)) {
        return 0;
    }
    char host[sizeof opts->tcp_hostname];
    host[0] = '\0';
    if (dsd_endpoint_spec_read(opts->audio_in_dev, 1, host, sizeof host, &opts->tcp_portno) != 0) {
        return -1;
    }
    /* A host the spec names is rigctl's too; the default host leaves rigctl's as it is. */
    if (host[0] != '\0') {
        DSD_SNPRINTF(opts->tcp_hostname, sizeof opts->tcp_hostname, "%s", host);
        DSD_MEMCPY(opts->rigctlhostname, opts->tcp_hostname, sizeof(opts->rigctlhostname));
    }

    while (1) {
        if (dsd_exitflag_load() == 1) {
            dsd_request_shutdown(opts, state);
            return 1;
        }
        LOG_INFO("NOTICE: TCP Direct Link: %s:%d\n", opts->tcp_hostname, opts->tcp_portno);
        opts->tcp_sockfd = ConnectBounded(opts->tcp_hostname, opts->tcp_portno, 1, engine_connect_cancelled, NULL);
        if (opts->tcp_sockfd != DSD_INVALID_SOCKET) {
            /* The input's reconnect goes back to the address this connection went to (issue #634). */
            ConnectKeepTcpAudioAddress(opts->tcp_hostname, opts->tcp_portno);
            opts->audio_in_type = AUDIO_IN_TCP;
            LOG_INFO("NOTICE: TCP Connection Success!\n");
            return 0;
        }
        const int code = dsd_socket_get_error();
        if (dsd_exitflag_load() == 1) {
            continue; /* a stop ended the wait: no failure, and no second try */
        }
        /* An M17-only session (-fz) waits for its server; under Auto, as in any other mode, a refused connect is an
           error. */
        if (dsd_m17_only_session(opts)) {
            dsd_neo_log_capture_forget(); /* tried again: not what a later failure is about */
            dsd_sleep_ms(1000);
            continue;
        }
        dsd_input_failure_report_open(code == 0 ? DSD_INPUT_FAILURE_RESOLVE : dsd_input_failure_classify_socket(code),
                                      code);
        LOG_ERROR("TCP Connection Failure.\n");
        return -1;
    }
}

static void
dsd_engine_setup_connect_rigctl_if_enabled(dsd_opts* opts) {
    if (opts->use_rigctl != 1) {
        return;
    }
    opts->rigctl_sockfd = ConnectBounded(opts->rigctlhostname, opts->rigctlportno, 1, engine_connect_cancelled, NULL);
    if (opts->rigctl_sockfd != DSD_INVALID_SOCKET) {
        /* Issue #589: the peer record names the connection before the lifecycle starts the P25 watchdog, whose retunes
           use it; a first request made there would otherwise reset the record while a TCP audio reconnect's Connect()
           reads it on this thread. */
        RigctlRebindPeer(DSD_INVALID_SOCKET, opts->rigctl_sockfd, 0);
        opts->use_rigctl = 1;
        return;
    }
    LOG_ERROR("RIGCTL Connection Failure - RIGCTL Features Disabled\n");
    dsd_neo_log_capture_forget(); /* the session goes on without it: not what a later failure is about */
    opts->use_rigctl = 0;
}

static void
dsd_engine_setup_enable_iq_replay_if_selected(dsd_opts* opts) {
    if (!dsd_opts_audio_in_dev_is_iqreplay_spec(opts->audio_in_dev)) {
        return;
    }
    const char* replay_path = opts->audio_in_dev;
    const char* colon = strchr(opts->audio_in_dev, ':');
    if (colon && colon[1] != '\0') {
        replay_path = colon + 1;
    }
    LOG_INFO("NOTICE: IQ Replay Input: %s\n", replay_path);
    opts->rtltcp_enabled = 0;
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->iq_replay_active = 1;
}

static int
dsd_engine_setup_parse_rtltcp_input(dsd_opts* opts) {
    if (!dsd_opts_audio_in_dev_is_rtltcp_spec(opts->audio_in_dev)) {
        return 0;
    }
    if (dsd_rtl_input_spec_apply(opts) < 0) {
        return -1;
    }

    if (opts->rtltcp_portno == 0) {
        opts->rtltcp_portno = 1234;
    }
    LOG_INFO("NOTICE: RTL_TCP Input: %s:%d%s\n", opts->rtltcp_hostname, opts->rtltcp_portno,
             opts->rtl_bias_tee ? " (bias=on)" : "");
    opts->rtltcp_enabled = 1;
    opts->audio_in_type = AUDIO_IN_RTL;
    return 0;
}

#ifdef USE_RADIO
/* The lowest stream rate each decode family is known to decode from (issue #743): TETRA's 25 kHz channel needs 25 kHz
   from a sending program that centres it exactly (36 kHz when its centring is approximate), a 12.5 kHz channel's modes
   16 kHz, and the 6.25 kHz ones (NXDN48, dPMR) 12 kHz. The widest family the session decodes sets it, named as the
   session runs it: an analog session by its FM or AM channel, which takes the 12.5 kHz rate. */
static uint32_t
iq_stream_min_rate_hz(const dsd_opts* opts, const char** out_family) {
    if (opts->frame_tetra == 1) {
        *out_family = "TETRA";
        return 25000U;
    }
    if (dsd_opts_is_analog_family(opts)) {
        *out_family = opts->analog_demod == DSD_ANALOG_DEMOD_AM ? "an analog AM channel" : "an analog FM channel";
        return 16000U;
    }
    if (dsd_opts_decodes_narrow_only(opts)) {
        *out_family = "NXDN48 or dPMR";
        return 12000U;
    }
    *out_family = "a 12.5 kHz digital channel";
    return 16000U;
}

/* The rate notes a stream start says, each once per start (issue #743): whether the start in hand said them before it
   opened (the startup's spec check, dsd_engine_setup_parse_iq_stream_input(); every later start says them once it
   runs, note_iq_stream_started()), and whether the start in force said them under TETRA, which a switch to TETRA that
   restarts nothing says then (dsd_engine_note_iq_stream_tetra()). Decoder thread. */
static int s_iq_stream_notes_said_before_open = 0;
static int s_iq_stream_tetra_notes_said = 0;

/* A rate under what the mode decodes from, and under TETRA a stream without FREQ, whose trunked calls cannot be tied
   to their allocations. */
static void
iq_stream_rate_notes(const dsd_opts* opts, const dsd_iq_net_spec* spec) {
    s_iq_stream_tetra_notes_said = opts->frame_tetra == 1;
    const char* family = "";
    const uint32_t min_hz = iq_stream_min_rate_hz(opts, &family);
    if (spec->rate_hz < min_hz) {
        LOG_WARN("WARNING: I/Q stream: %u samples/s is below the %u that %s needs%s; decoding may fail. Raise the "
                 "sample rate in the sending program.\n",
                 spec->rate_hz, min_hz, family,
                 opts->frame_tetra == 1 ? " (36000 when the sending program does not centre the channel exactly)" : "");
    }
    if (opts->frame_tetra == 1 && spec->freq_hz == 0U) {
        LOG_INFO(
            "NOTICE: I/Q stream: no receiver frequency (FREQ) was given, so TETRA decodes signalling and speech "
            "but cannot tie trunked calls to the channels their allocations name. Add the sending program's centre "
            "frequency as the spec's last field (%s:...:FORMAT:FREQ).\n",
            spec->kind == DSD_IQ_NET_KIND_TCP ? "iqtcp" : "iqudp");
    }
}

/* What a start on the stream @p spec says before it opens: where a TCP stream connects (a UDP one says where it
   receives once it is bound, note_iq_stream_started()), and its rate notes. */
static void
iq_stream_startup_notes(const dsd_opts* opts, const dsd_iq_net_spec* spec) {
    if (spec->kind == DSD_IQ_NET_KIND_TCP) {
        LOG_INFO("NOTICE: I/Q stream: connecting to %s:%d (%s, %u samples/s)\n", spec->host, spec->port,
                 dsd_iq_net_format_name(spec->format), spec->rate_hz);
    }
    iq_stream_rate_notes(opts, spec);
    s_iq_stream_notes_said_before_open = 1;
}
#endif

/* A raw I/Q stream spec (`-i iqtcp:` / `-i iqudp:` or an [input] that builds one, issue #743) read before anything
   opens: refused with the field it names, or with no radio support in the build; otherwise written back in its
   canonical form (the key every later comparison of the input reads), the receiver centred on FREQ (0 when not given,
   never the 850 MHz default or a replay's centre), and a rate no plan takes to the mode's target refused with the
   planner's reason. -1 when refused. */
static int
dsd_engine_setup_parse_iq_stream_input(dsd_opts* opts) {
#ifdef USE_RADIO
    s_iq_stream_notes_said_before_open = 0;
#endif
    if (!dsd_opts_audio_in_dev_is_iq_stream_spec(opts->audio_in_dev)) {
        return 0;
    }
    char why[DSD_IQ_NET_SPEC_TEXT_MAX + 128];
    dsd_iq_net_spec spec;
    if (dsd_iq_net_spec_parse(opts->audio_in_dev, &spec, why, sizeof why) != 0) {
        LOG_ERROR("Invalid I/Q stream input: %s\n", why);
        return -1;
    }
    char canonical[DSD_IQ_NET_SPEC_TEXT_MAX];
    if (dsd_iq_net_spec_format(&spec, canonical, sizeof canonical) < 0) {
        LOG_ERROR("Invalid I/Q stream input: %s\n", opts->audio_in_dev);
        return -1;
    }
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", canonical);
#ifndef USE_RADIO
    LOG_ERROR("The I/Q stream input (%s:) requires a build with radio pipeline support\n",
              spec.kind == DSD_IQ_NET_KIND_TCP ? "iqtcp" : "iqudp");
    return -1;
#else
    if (dsd_input_dsp_stream_plan_check(opts->audio_in_dev, opts->rtl_dsp_bw_khz, opts->frame_tetra == 1, NULL, why,
                                        sizeof why)
        != 0) {
        LOG_ERROR("I/Q stream: %s.\n", why);
        return -1;
    }
    iq_stream_startup_notes(opts, &spec);
    opts->rtltcp_enabled = 0;
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->rtlsdr_center_freq = spec.freq_hz;
    dsd_opts_forget_iq_replay_center(opts);
    return 0;
#endif
}

/* A receiver's IF audio input (`ifaudio`, issue #947), read before anything opens as the I/Q stream's spec is: in its
   canonical form, the input a radio one from here (so the startup squelch checks and notices see the input the decoder
   runs, not the PCM default), on the receiver's FREQ. -1 when the spec is refused. The CLI and the config refused it
   already in a build without the radio pipeline or with an audio backend that cannot open it. */
static int
dsd_engine_setup_parse_if_audio_input(dsd_opts* opts) {
    if (!dsd_opts_audio_in_dev_is_if_audio_spec(opts->audio_in_dev)) {
        return 0;
    }
    char why[DSD_IF_AUDIO_SPEC_TEXT_MAX + 128];
    why[0] = '\0';
    dsd_if_audio_spec spec;
    char canonical[DSD_IF_AUDIO_SPEC_TEXT_MAX];
    if (dsd_if_audio_spec_parse(opts->audio_in_dev, &spec, why, sizeof why) != 0
        || dsd_if_audio_spec_format(&spec, canonical, sizeof canonical) < 0) {
        LOG_ERROR("Invalid IF audio input: %s\n", why[0] ? why : opts->audio_in_dev);
        return -1;
    }
#ifndef USE_RADIO
    LOG_ERROR("The IF audio input (ifaudio) requires a build with radio pipeline support\n");
    return -1;
#else
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", canonical);
    opts->rtltcp_enabled = 0;
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->rtlsdr_center_freq = spec.freq_hz;
    dsd_opts_forget_iq_replay_center(opts);
    return 0;
#endif
}

/* The squelch for a startup notice: a level as dsd_squelch_format() writes it, or auto+NdB, noise+NdB, marked
   `(default)` while the analog default runs it, as the live readout marks it (issue #899). */
static void
dsd_engine_squelch_notice_text(const dsd_opts* opts, char* out, size_t out_size) {
    const char* mark = opts->squelch_default_state == DSD_SQUELCH_DEFAULT_APPLIED ? " (default)" : "";
    if (dsd_squelch_mode_is_dynamic(opts->rtl_squelch_mode)) {
        DSD_SNPRINTF(out, out_size, "%s+%ddB%s", opts->rtl_squelch_mode == DSD_SQUELCH_MODE_NOISE ? "noise" : "auto",
                     opts->rtl_squelch_margin_db, mark);
        return;
    }
    char level[24];
    (void)dsd_squelch_format(opts->rtl_squelch_level, "dB", level, sizeof level);
    DSD_SNPRINTF(out, out_size, "%s%s", level, mark);
}

/* A radio input's tuning notice, printed once the squelch the receiver opens with is resolved
   (dsd_engine_setup_io()): a spec read earlier says which one it owes. */
typedef enum {
    ENGINE_TUNING_NOTICE_NONE = 0,
    ENGINE_TUNING_NOTICE_SOAPY,
    ENGINE_TUNING_NOTICE_RTL,
} engine_tuning_notice;

static engine_tuning_notice s_tuning_notice_owed;

static void
dsd_engine_setup_print_tuning_notice(const dsd_opts* opts) {
    const engine_tuning_notice owed = s_tuning_notice_owed;
    s_tuning_notice_owed = ENGINE_TUNING_NOTICE_NONE;
    if (owed == ENGINE_TUNING_NOTICE_NONE) {
        return;
    }
    char sql[40];
    dsd_engine_squelch_notice_text(opts, sql, sizeof sql);
    if (owed == ENGINE_TUNING_NOTICE_SOAPY) {
        LOG_INFO("NOTICE: SoapySDR tuning: Freq=%u Gain=%d PPM=%d DSP-BW=%dkHz SQ=%s VOL=%d\n",
                 opts->rtlsdr_center_freq, opts->rtl_gain_value, opts->rtlsdr_ppm_error, opts->rtl_dsp_bw_khz, sql,
                 opts->rtl_volume_multiplier);
        return;
    }
    char sn[DSD_RTL_SERIAL_MAX + 8];
    sn[0] = '\0';
    if (opts->rtl_dev_serial[0] != '\0') {
        DSD_SNPRINTF(sn, sizeof sn, " (SN %s)", opts->rtl_dev_serial);
    }
    LOG_INFO("NOTICE: RTL #%d%s: Freq=%d Gain=%d PPM=%d DSP-BW=%dkHz SQ=%s VOL=%d%s\n", opts->rtl_dev_index, sn,
             opts->rtlsdr_center_freq, opts->rtl_gain_value, opts->rtlsdr_ppm_error, opts->rtl_dsp_bw_khz, sql,
             opts->rtl_volume_multiplier, opts->rtl_bias_tee ? " BIAS=on" : "");
}

static int
dsd_engine_setup_parse_soapy_input(dsd_opts* opts) {
    if (!dsd_opts_audio_in_dev_is_soapy_spec(opts->audio_in_dev)) {
        return 0;
    }
    int tuning_applied = 0;
    if (dsd_normalize_soapy_input_spec(opts, &tuning_applied) != 0) {
        return -1;
    }
    const char* soapy_args = "";
    if (strncmp(opts->audio_in_dev, "soapy:", 6) == 0) {
        soapy_args = opts->audio_in_dev + 6;
    }
    LOG_INFO("NOTICE: SoapySDR Input: %s\n", soapy_args[0] != '\0' ? soapy_args : "default device args");
    if (tuning_applied) {
        s_tuning_notice_owed = ENGINE_TUNING_NOTICE_SOAPY;
    }
    opts->rtltcp_enabled = 0;
    opts->audio_in_type = AUDIO_IN_RTL;
    return 0;
}

#ifdef USE_RTLSDR
/* The devices librtlsdr enumerates, as many as the startup listing shows. */
#define ENGINE_RTL_LIST_MAX 32

/* Log the devices in @p list (@p shown of @p total), and which one the index selects. */
static void
dsd_engine_setup_log_rtl_devices(const dsd_opts* opts, const struct rtl_device_entry* list, int shown, int total) {
    LOG_INFO("NOTICE: RTL Input: Found %d device(s):\n", total);
    for (int i = 0; i < shown; i++) {
        char line[RTL_DEVICE_LINE_SIZE];
        rtl_device_entry_describe(&list[i], line, sizeof line);
        LOG_INFO("NOTICE:   %d:  %s\n", list[i].index, line);
    }
    if (total > shown) {
        LOG_INFO("NOTICE:   ... and %d more (dsd-neo --rtl-list lists them all)\n", total - shown);
    }
    if (opts->rtl_dev_serial[0] == '\0' && opts->rtl_dev_index >= 0 && opts->rtl_dev_index < shown) {
        const struct rtl_device_entry* e = &list[opts->rtl_dev_index];
        if (e->readable) {
            /* The serial as the device reported it, shown escaped as the listing shows it. */
            char sn[RTL_DEVICE_SHOWN_SIZE];
            rtl_device_string_shown(e->serial, sn, sizeof sn);
            LOG_INFO("NOTICE: Selected Device #%d with Serial Number: %s \n", e->index, sn);
        } else if (e->strings_read) {
            /* Its strings read, but it reports no serial (the listing's `SN: (none)`): no read failed. */
            LOG_INFO("NOTICE: Selected Device #%d (reports no serial)\n", e->index);
        } else {
            LOG_INFO("NOTICE: Selected Device #%d with Serial Number: %s \n", e->index, RTL_DEVICE_UNREADABLE_TEXT);
        }
    }
}

/* The dongle an rtl: spec names by serial, looked up: its index into opts, or the startup refused (-1) with why. */
static int
dsd_engine_setup_select_rtl_serial(dsd_opts* opts) {
    const char* serial = opts->rtl_dev_serial;
    struct rtl_device_find_report rep;
    const rtl_device_find_result found = rtl_device_find_serial(serial, &rep);
    if (found == RTL_DEVICE_FIND_FOUND) {
        opts->rtl_dev_index = rep.index;
        LOG_INFO("NOTICE: Selected Device #%d with Serial Number: %s \n", rep.index, serial);
        return 0;
    }
    if (found == RTL_DEVICE_FIND_DUPLICATE) {
        LOG_ERROR(
            "%d RTL-SDR devices have serial \"%s\", so it cannot tell them apart. Give each dongle its own serial "
            "with rtl_eeprom -s <serial> (with only that dongle plugged in).\n",
            rep.matches, serial);
        return -1;
    }
    if (found == RTL_DEVICE_FIND_FAILED) {
        LOG_ERROR("Could not look up the RTL-SDR with serial \"%s\": device enumeration failed.\n", serial);
        return -1;
    }
    LOG_ERROR("No RTL-SDR with serial \"%s\" found.\n", serial);
    if (rep.unreadable > 0) {
        LOG_ERROR("%d device(s) could not be read (in use by another program, or no permission); a device in use "
                  "cannot be matched.\n",
                  rep.unreadable);
    }
    if (rep.no_serial > 0) {
        LOG_ERROR("%d device(s) report no serial: they can be opened by index only.\n", rep.no_serial);
    }
    LOG_ERROR("Run dsd-neo --rtl-list to see the serials of the connected devices.\n");
    return -1;
}

/* An index past the devices found: refused (-1) when its digits are a readable device's serial (the user meant that
   serial: rtl:serial=<n> names it) or the serials cannot be read to tell, else today's fallback to device 0 with the
   spec saying so. */
static int
dsd_engine_setup_rtl_index_out_of_range(dsd_opts* opts, int device_count) {
    const int requested = opts->rtl_dev_index;
    if (requested >= 0) {
        char digits[16];
        DSD_SNPRINTF(digits, sizeof digits, "%d", requested);
        struct rtl_device_find_report rep;
        const rtl_device_find_result found = rtl_device_find_serial(digits, &rep);
        if (found != RTL_DEVICE_FIND_NOT_FOUND && rep.matches == 0) {
            /* Only an enumeration that listed the devices and found no readable one with these digits says no dongle
               has them as its serial. A failed one, or one that lists no device at all where the listing just found
               some (librtlsdr counts 0 when libusb cannot start), leaves it unknown: refused, never device 0
               instead. */
            LOG_ERROR("RTL device index %d is out of range (found %d device(s)), and the devices could not be listed "
                      "again to check their serials.\n",
                      requested, device_count);
            return -1;
        }
        if (rep.matches > 0) {
            LOG_ERROR("RTL device index %d is out of range (found %d device(s)), but a device has serial \"%s\". To "
                      "select it by its serial, use rtl:serial=%s.\n",
                      requested, device_count, digits, digits);
            return -1;
        }
    }
    LOG_WARN("WARNING: Requested RTL device index %d out of range (found %d device(s)); using 0\n", requested,
             device_count);
    opts->rtl_dev_index = 0;
    (void)dsd_rtl_spec_set_device(opts->audio_in_dev, sizeof opts->audio_in_dev, 0, NULL);
    return 0;
}

/* List the devices and settle which one the spec selects: 1 when one is (opts->rtl_dev_index), 0 when there is none
   (the run cannot start), -1 when the selection is refused. */
static int
dsd_engine_setup_select_rtl_device(dsd_opts* opts) {
    if (rtl_device_preopened_fd_is_set()) {
        /* The device was chosen in the app, which handed down an open descriptor; USB discovery is disabled in that
         * mode, so librtlsdr would enumerate no device. A serial is checked on the descriptor's device at its open;
         * an index names the one device the descriptor is, 0. */
        LOG_INFO("NOTICE: RTL Input: Using a pre-opened USB descriptor; skipping device enumeration.\n");
        if (opts->rtl_dev_serial[0] == '\0' && opts->rtl_dev_index != 0) {
            LOG_WARN("WARNING: Requested RTL device index %d out of range (found 1 device(s)); using 0\n",
                     opts->rtl_dev_index);
            opts->rtl_dev_index = 0;
            (void)dsd_rtl_spec_set_device(opts->audio_in_dev, sizeof opts->audio_in_dev, 0, NULL);
        }
        return 1;
    }
    struct rtl_device_entry* list = (struct rtl_device_entry*)calloc(ENGINE_RTL_LIST_MAX, sizeof *list);
    if (!list) {
        LOG_ERROR("RTL Input: out of memory listing the devices.\n");
        return -1;
    }
    int total = 0;
    const int shown = rtl_device_list(list, ENGINE_RTL_LIST_MAX, &total);
    if (shown < 0 || total == 0) {
        LOG_ERROR(shown < 0 ? "RTL-SDR device enumeration failed.\n" : "No supported devices found.\n");
        free(list);
        dsd_exitflag_store(1);
        return 0;
    }
    dsd_engine_setup_log_rtl_devices(opts, list, shown, total);
    free(list);
    if (opts->rtl_dev_serial[0] != '\0') {
        return dsd_engine_setup_select_rtl_serial(opts) == 0 ? 1 : -1;
    }
    if (opts->rtl_dev_index < 0 || opts->rtl_dev_index >= total) {
        return dsd_engine_setup_rtl_index_out_of_range(opts, total) == 0 ? 1 : -1;
    }
    return 1;
}
#endif

static int
dsd_engine_setup_configure_local_rtl(dsd_opts* opts, dsd_state* state) {
    UNUSED(state);
#ifdef USE_RTLSDR
    if (dsd_rtl_input_spec_apply(opts) < 0) {
        return -1;
    }
    const int selected = dsd_engine_setup_select_rtl_device(opts);
    if (selected != 1) {
        return selected;
    }

    opts->rtl_volume_multiplier = dsd_opts_rtl_volume_multiplier_or_default(opts->rtl_volume_multiplier);
    s_tuning_notice_owed = ENGINE_TUNING_NOTICE_RTL;
    opts->audio_in_type = AUDIO_IN_RTL;
    return 1;
#else
    UNUSED(opts);
    return 0;
#endif
}

static int
dsd_engine_setup_parse_rtl_input(dsd_opts* opts, dsd_state* state) {
    if (!dsd_opts_audio_in_dev_is_rtl_spec(opts->audio_in_dev)) {
        return 0;
    }

    int rtl_ok = dsd_engine_setup_configure_local_rtl(opts, state);
#ifdef USE_RTLSDR
    if (rtl_ok != 1) {
        LOG_ERROR("RTL-SDR input is unavailable.\n");
        return -1;
    }
    return 0;
#else
    UNUSED(rtl_ok);
    LOG_ERROR("RTL-SDR input requires a build with RTL-SDR support.\n");
    return -1;
#endif
}

static int
dsd_engine_setup_parse_pulse_input(dsd_opts* opts) {
    if (!dsd_opts_audio_in_dev_is_pulse_spec(opts->audio_in_dev)) {
        return 0;
    }
    opts->audio_in_type = AUDIO_IN_PULSE;
    return parse_audio_input_string(opts, opts->audio_in_dev + 5);
}

static int
dsd_engine_setup_parse_udp_output(dsd_opts* opts, dsd_state* state) {
    if (dsd_engine_output_backend(opts) != DSD_OUTPUT_BACKEND_UDP) {
        return 0;
    }
    if (dsd_endpoint_spec_read(opts->audio_out_dev, 1, opts->udp_hostname, sizeof opts->udp_hostname, &opts->udp_portno)
        != 0) {
        return -1;
    }

    LOG_INFO("NOTICE: UDP Blaster Output: %s:%d\n", opts->udp_hostname, opts->udp_portno);
    int err = udp_socket_connect(opts, state);
    if (err < 0) {
        LOG_ERROR("Error Configuring UDP Socket for UDP Blaster Audio :( \n");
        return -1;
    }

    opts->audio_out_type = 8;
    /* Port + 2 carries the -8 monitor and an EDACS session's analog voice; Auto merely enabling ProVoice writes
       none. */
    if (opts->monitor_input_audio != 1 && !dsd_edacs_session(opts, state)) {
        return 0;
    }

    err = udp_socket_connectA(opts, state);
    if (err < 0) {
        LOG_ERROR("Error Configuring UDP Socket for UDP Blaster Audio Analog :( \n");
        opts->udp_sockfdA = DSD_INVALID_SOCKET;
        opts->monitor_input_audio = 0;
    } else {
        LOG_INFO("NOTICE: UDP Blaster Output (Analog): %s:%d\n", opts->udp_hostname, opts->udp_portno + 2);
    }
    (void)dsd_edacs_session_trunked_monitor_off(opts, state);
    return 0;
}

static int
dsd_engine_setup_parse_simple_outputs(dsd_opts* opts) {
    const dsd_output_backend backend = dsd_engine_output_backend(opts);
    if (backend == DSD_OUTPUT_BACKEND_PULSE) {
        opts->audio_out_type = 0;
        if (parse_audio_output_string(opts, opts->audio_out_dev + 5) != 0) {
            return -1;
        }
    }
    if (backend == DSD_OUTPUT_BACKEND_NULL) {
        opts->audio_out_type = 9;
        opts->audio_out = 0;
    }
    if (backend == DSD_OUTPUT_BACKEND_STDOUT) {
        const int fd = dsd_fileno(stdout);
        if (fflush(stdout) != 0 || dsd_set_binary_mode(fd) != 0) {
            LOG_ERROR("Unable to configure stdout for binary audio output\n");
            return -1;
        }
        opts->audio_out_fd = fd;
        opts->audio_out_type = 1;
        dsd_audio_sink_fd_reset();
        LOG_INFO("NOTICE: Audio Out Device: -\n");
        /* The analog monitor writes stdout only in the analog-only modes (dsd_audio_sink_monitor_takes_fd()); the M17
           encoders' -8 baseband is a stdout writer of its own. */
        if (opts->monitor_input_audio == 1 && !dsd_audio_sink_monitor_takes_fd(opts) && opts->m17encoder != 1
            && opts->m17encoderbrt != 1 && opts->m17encoderpkt != 1) {
            LOG_WARN("WARNING: -8 source monitoring is not written to stdout (-o -) while decoding digital modes; its "
                     "48 kHz audio would interleave with the decoded voice. Use -o udp (port + 2) or a sound device "
                     "for it.\n");
        }
    }
    return 0;
}

static int
dsd_engine_setup_open_audio_paths(dsd_opts* opts, dsd_state* state) {
    opts->playoffset = 0;
    opts->playoffsetR = 0;
    opts->delay = 0;

    if (opts->playfiles == 1) {
        opts->split = 1;
        opts->pulse_digi_rate_out = 8000;
        opts->pulse_digi_out_channels = 1;
        if (opts->audio_out_type == 0 && openAudioOutput(opts, state) != 0) {
            return -1;
        }
        return 0;
    }

    opts->split = (strcmp(opts->audio_in_dev, opts->audio_out_dev) != 0) ? 1 : 0;
    if (openAudioInDevice(opts, state) != 0) {
        return -1;
    }
    /* A symbol capture whose header the reader cannot use, or that cannot be read, refuses the start here, before the
       run starts anything (issue #1023); the reader's first read takes the result kept for this stream. */
    if (opts->audio_in_type == AUDIO_IN_SYMBOL_BIN && dsd_symbol_replay_check_header(opts, state) != 0) {
        return -1;
    }
    return 0;
}

/* The DSP bandwidth the RTL-SDR spec in @p opts ("rtl:dev:freq:gain:ppm:bw:...") sets, read the way
 * dsd_rtl_input_spec_apply() reads its sixth field, but without looking for a device; the bandwidth the options already
 * hold when the spec leaves the field out or empty. */
static int
dsd_engine_setup_rtl_spec_bw_khz(const dsd_opts* opts) {
    char buf[sizeof opts->audio_in_dev];
    char* fields[6];
    const int count = dsd_spec_split_fields(opts->audio_in_dev, buf, sizeof buf, fields, 6);
    return (count >= 6 && fields[5][0] != '\0') ? dsd_rtl_spec_bw_khz_or_default(fields[5]) : opts->rtl_dsp_bw_khz;
}

/*
 * An analog channel width the analog preset filters at has to fit the DSP rate the stream will run at: an explicit
 * width, from --nfm-bandwidth-hz, --am-bandwidth-hz or [analog], or the AM default (issue #524), which is held to the
 * rate like an explicit one (the unset NFM default keeps its legacy rule and is never refused for its rate). Every live
 * radio runs at its DSP bandwidth (dsd_input_dsp_rate_policy(): an RTL-SDR's cascade lands on it, a SoapySDR or Airspy
 * device's capture rate is stepped to it, issue #806), which the input spec (or [input] rtl_bw_khz) sets and which is
 * known here, so a width it cannot filter is refused before the device opens, with the validator's actionable text:
 * `-fM -i rtl:0:118.1M:22:0:16 --am-bandwidth-hz 20000` stops here. It runs before an RTL-SDR input looks for its
 * device, so the refusal does not depend on a dongle being plugged in (or on radio support in the build): the spec
 * alone decides it. An rtl_tcp, SoapySDR or Airspy spec has set rtl_dsp_bw_khz already. A raw I/Q stream runs at the
 * target its spec's RATE is planned to (DSD_ANALOG_RATE_PLANNED, issue #743), known here too. An I/Q replay, whose
 * sidecar sets the rate, is checked where the rate is final, at stream start (rtl_demod_finalize_analog_channel()), as
 * is whether a SoapySDR device can deliver a rate stepped to the bandwidth at all.
 */
static int
dsd_engine_setup_check_analog_width(const dsd_opts* opts) {
    const int explicit_hz = dsd_opts_analog_width_hz(opts);
    const int width_hz = opts->analog_demod == DSD_ANALOG_DEMOD_AM
                             ? dsd_analog_width_effective_hz(DSD_ANALOG_DEMOD_AM, explicit_hz)
                             : explicit_hz;
    if (!dsd_opts_is_analog_family(opts) || width_hz <= 0) {
        return 0;
    }
    const int rtl_spec = dsd_opts_audio_in_dev_is_rtl_spec(opts->audio_in_dev);
    const int bw_khz = rtl_spec ? dsd_engine_setup_rtl_spec_bw_khz(opts) : opts->rtl_dsp_bw_khz;
    const int live_radio = rtl_spec || dsd_opts_audio_in_dev_is_rtltcp_spec(opts->audio_in_dev)
                           || dsd_opts_audio_in_dev_is_soapy_spec(opts->audio_in_dev)
                           || dsd_opts_audio_in_dev_is_airspy_spec(opts->audio_in_dev)
                           || dsd_opts_audio_in_dev_is_fixed_stream_spec(opts->audio_in_dev);
    const dsd_input_dsp_rate rate =
        dsd_input_dsp_rate_for(opts->audio_in_dev, opts->audio_in_type, dsd_opts_input_is_iq_replay(opts), bw_khz);
    if (!live_radio || rate.rate_hz <= 0) {
        return 0;
    }
    char err[DSD_ANALOG_ERROR_TEXT_MAX];
    if (dsd_analog_width_check_at(opts->analog_demod, width_hz, rate.rate_hz, rate.source, err, sizeof err) == 0) {
        return 0;
    }
    LOG_ERROR("%s.\n", err);
    return -1;
}

/*
 * The auto squelch needs a radio input: elsewhere it is off, and says so. The noise squelch runs on audio input too
 * (issue #628), where the PCM noise squelch says so itself if the input has no room or no band above voice. It needs
 * FM: on the AM monitor (-fM, no scan) of a radio input a noise setting runs as auto with the same N and says so,
 * whatever set it (issue #899 D4: a --squelch noise there stopped the start, so a saved Noise choice refused AM), and
 * the configured setting stays noise for a switch back to FM. A scan's AM rows inherit a noise default as auto without
 * a word: each row resolves its own. EDACS analog voice runs either setting as auto on a radio input and neither on
 * audio input (issue #625); the M17 encoder's VOX says its own once its user data is read
 * (dsd_engine_note_m17_encoder_squelch()).
 */
static void
dsd_engine_setup_note_noise_squelch(const dsd_opts* opts, const dsd_state* state) {
    const int mode = opts->rtl_squelch_mode;
    if (!dsd_squelch_mode_is_dynamic(mode)) {
        return;
    }
    if (dsd_squelch_edacs_analog_voice(opts, state)) {
        if (!dsd_opts_input_is_radio(opts)) {
            LOG_INFO("NOTICE: --squelch %s runs on a radio input only: on this input an EDACS analog call ends on its "
                     "release marker or the fallback watchdog.\n",
                     mode == DSD_SQUELCH_MODE_NOISE ? "noise" : "auto");
        } else if (mode == DSD_SQUELCH_MODE_NOISE) {
            LOG_INFO("NOTICE: EDACS analog voice runs the noise squelch as auto+%ddB.\n", opts->rtl_squelch_margin_db);
        }
        return;
    }
    if (!dsd_opts_input_is_radio(opts) && mode == DSD_SQUELCH_MODE_AUTO && !dsd_opts_runs_m17_encoder(opts)) {
        LOG_WARN("WARNING: --squelch auto needs a radio input (rtl:, rtltcp:, soapy:, airspy or --iq-replay); the "
                 "squelch is off on this input. On audio input use --squelch noise[+N] or a level.\n");
    }
    /* The AM monitor's notice is dsd_squelch_analog_default_sync()'s, which says it at each start of noise as auto. */
}

/* The UDP specs, read before anything opens: an M17 frame input, a PCM input, an M17 frame output. -1 when one is
   refused. */
static int
dsd_engine_setup_parse_udp_specs(dsd_opts* opts) {
    if (dsd_engine_setup_parse_m17_udp_input(opts) != 0 || dsd_engine_setup_parse_udp_input(opts) != 0) {
        return -1;
    }
    return dsd_engine_setup_parse_m17_udp_output(opts);
}

/* An rtl_tcp, SoapySDR, I/Q stream or Airspy spec read into the options it sets. -1 when one is refused. */
static int
dsd_engine_setup_parse_radio_specs(dsd_opts* opts) {
    if (dsd_engine_setup_parse_rtltcp_input(opts) != 0 || dsd_engine_setup_parse_soapy_input(opts) != 0
        || dsd_engine_setup_parse_iq_stream_input(opts) != 0 || dsd_engine_setup_parse_if_audio_input(opts) != 0) {
        return -1;
    }
    return dsd_normalize_airspy_input_spec(opts) != 0 ? -1 : 0;
}

/* What setup refuses before any input opens: an output that is none (dsd_engine_setup_check_output()) and an
   iqreplay: input no --iq-replay asked for. -1 when refused. */
static int
dsd_engine_setup_check_specs(dsd_opts* opts) {
    if (dsd_engine_setup_check_output(opts) != 0) {
        return -1;
    }
    if (dsd_opts_audio_in_dev_is_iqreplay_spec(opts->audio_in_dev) && !opts->iq_replay_requested) {
        LOG_ERROR("Direct -i iqreplay:... is not supported. Use --iq-replay <path>.\n");
        return -1;
    }
    opts->iq_replay_active = dsd_opts_audio_in_dev_is_iqreplay_spec(opts->audio_in_dev) ? 1 : 0;
    return 0;
}

static int
dsd_engine_setup_io(dsd_opts* opts, dsd_state* state) {
    if (!opts || !state) {
        return -1;
    }
    s_tuning_notice_owed = ENGINE_TUNING_NOTICE_NONE;
    if (dsd_engine_setup_check_specs(opts) != 0) {
        return -1;
    }
    if (dsd_engine_setup_parse_udp_specs(opts) != 0) {
        return -1;
    }
    const int tcp_setup_result = dsd_engine_setup_parse_tcp_input(opts, state);
    if (tcp_setup_result < 0) {
        return -1;
    }
    if (tcp_setup_result > 0) {
        return 0;
    }
    dsd_engine_setup_connect_rigctl_if_enabled(opts);
    dsd_engine_setup_enable_iq_replay_if_selected(opts);
    if (dsd_engine_setup_parse_radio_specs(opts) != 0) {
        return -1;
    }
    if (dsd_engine_setup_check_analog_width(opts) != 0) {
        return -1;
    }
    if (dsd_engine_setup_parse_rtl_input(opts, state) != 0) {
        return -1;
    }
    if (dsd_engine_setup_parse_pulse_input(opts) != 0) {
        return -1;
    }
    /* The squelch the receiver opens with: the analog default on an analog channel of a radio input while no squelch
       was set (issue #899), from the decoder the CLI and a config left; and the AM monitor's notice. */
    (void)dsd_squelch_analog_default_sync(opts, state);
    dsd_engine_setup_print_tuning_notice(opts);
    dsd_engine_setup_note_noise_squelch(opts, state);
    if (dsd_engine_setup_parse_udp_output(opts, state) != 0) {
        return -1;
    }
    if (dsd_engine_setup_parse_simple_outputs(opts) != 0) {
        return -1;
    }
    return dsd_engine_setup_open_audio_paths(opts, state);
}

static void
m17_uppercase_inplace(char* s) {
    if (!s) {
        return;
    }
    for (int i = 0; s[i] != '\0'; i++) {
        if (s[i] >= 'a' && s[i] <= 'z') {
            s[i] = (char)(s[i] - 32);
        }
    }
}

static void
m17_parse_userdata_fields(dsd_state* state) {
    /* Split a copy: the terminal menu shows and edits m17dat after startup, so it stays whole. */
    char fields[sizeof state->m17dat];
    DSD_SNPRINTF(fields, sizeof fields, "%s", state->m17dat);
    char* saveptr = NULL;
    const char* curr = dsd_strtok_r(fields, ":", &saveptr);
    if (curr == NULL) {
        return;
    }

    curr = dsd_strtok_r(NULL, ":", &saveptr);
    if (curr != NULL) {
        int parsed = 0;
        if (dsd_parse_int_arg(curr, &parsed) == 0) {
            state->m17_can_en = parsed;
        }
    }

    curr = dsd_strtok_r(NULL, ":", &saveptr);
    if (curr != NULL) {
        DSD_STRNCPY(state->str50c, curr, 9);
        state->str50c[9] = '\0';
    }

    curr = dsd_strtok_r(NULL, ":", &saveptr);
    if (curr != NULL) {
        DSD_STRNCPY(state->str50b, curr, 9);
        state->str50b[9] = '\0';
    }

    curr = dsd_strtok_r(NULL, ":", &saveptr);
    if (curr != NULL) {
        int parsed = 0;
        if (dsd_parse_int_arg(curr, &parsed) == 0) {
            state->m17_rate = parsed;
        }
    }

    curr = dsd_strtok_r(NULL, ":", &saveptr);
    if (curr != NULL) {
        int parsed = 0;
        if (dsd_parse_int_arg(curr, &parsed) == 0) {
            state->m17_vox = parsed;
        }
    }
}

static void
m17_finalize_userdata_log(dsd_state* state) {
    if (state->m17_can_en > 15) {
        state->m17_can_en = 15;
    }
    if (state->m17_vox > 1) {
        state->m17_vox = 1;
    }
    /* The stream encoder keeps one input sample in INPUT_RATE / 8000: a rate below 8000 kept none and hung reading
       nothing, and one between the multiples fed codec2 audio at the wrong rate. */
    if (state->m17_rate < 8000 || state->m17_rate > 48000 || (state->m17_rate % 8000) != 0) {
        LOG_WARN("M17: INPUT_RATE %d is not a multiple of 8000 up to 48000; using 48000\n", state->m17_rate);
        state->m17_rate = 48000;
    }
    /* One line, after the fields are read (issue #743 B10). */
    LOG_INFO("NOTICE: M17 User Data: M17:%d:%s:%s:%d;%s\n", state->m17_can_en, state->str50c, state->str50b,
             state->m17_rate, state->m17_vox == 1 ? "VOX;" : "");
}

static void
dsd_engine_parse_m17_userdata(dsd_opts* opts, dsd_state* state) {
    UNUSED(opts);

    /* Any case: -M accepts m17:..., and the terminal menu passes the string as typed. */
    if (dsd_strncasecmp(state->m17dat, "M17", 3) != 0) {
        return;
    }

    m17_uppercase_inplace(state->m17dat);
    m17_parse_userdata_fields(state);
    m17_finalize_userdata_log(state);
}

/* The M17 stream encoder reads its own input: on a radio input its VOX keys on the dynamic squelch's gate, but on
   audio input none runs for it (the PCM noise squelch serves the FM monitor), so an AUTO or NOISE setting leaves the
   VOX keyed (issue #625). Said once VOX is known, after the user data. */
static void
dsd_engine_note_m17_encoder_squelch(const dsd_opts* opts, const dsd_state* state) {
    if (!dsd_opts_runs_m17_encoder(opts) || !dsd_squelch_mode_is_dynamic(opts->rtl_squelch_mode)
        || dsd_opts_input_is_radio(opts)) {
        return;
    }
    const char* setting = opts->rtl_squelch_mode == DSD_SQUELCH_MODE_NOISE ? "noise" : "auto";
    if (state->m17_vox == 1) {
        LOG_WARN("WARNING: M17 VOX: --squelch %s runs on a radio input only (rtl:, rtltcp:, soapy:, airspy or "
                 "--iq-replay); on this input VOX has no squelch and stays keyed. Use a level (--squelch <dB>).\n",
                 setting);
    } else {
        LOG_INFO("NOTICE: M17 encoder: --squelch %s runs on a radio input only; the encoder has no squelch on this "
                 "input.\n",
                 setting);
    }
}

static void
no_carrier_rotate_symbol_output_if_needed(dsd_opts* opts, dsd_state* state) {
    if (opts->symbol_out_f && opts->symbol_out_file_is_auto == 1) {
        rotate_symbol_out_file(opts, state);
    }
}

static void
no_carrier_reset_nxdn_scan_markers(dsd_state* state) {
    state->nxdn_last_ran = -1;
}

/* Whether the legacy rigctl leg has a peer to tune: rigctl is on and the input's tuning is not fixed. Beside an I/Q
 * replay or stream the peer moves a radio the session does not hear, so it is no front end there (issue #743 B12). */
static int
legacy_rigctl_leg_present(const dsd_opts* opts) {
    return opts->use_rigctl == 1 && !dsd_opts_input_has_fixed_tuning(opts);
}

/* The legacy rigctl leg: the untyped -Y step and the direct control-channel return. On audio input a rigctl peer
 * demodulates (issue #621) it asks for the passband the analog monitor runs -- the configured width, the AM default, or
 * -B standing in for an unset NFM width -- or for the -B a digital mode is heard through, through the capturing call,
 * so a later return to the peer's own sends the passband read, and that reading is the session's, which such a return
 * retires (the list has no leave restore to reset it). A refusal fails the step, as a refused -B always has here.
 * Anywhere else -B is asked for as it always was, strictly, and the client's record of the peer skips a repeat. Where
 * the session runs the peer's own passband (-B 0, or the FM monitor with neither a width nor -B) it asks for FM at 0,
 * best-effort: that undoes a passband this client set (a session width before a switch to a digital mode, say) with
 * the passband read before it, and is a no-op for a peer back on its own or never asked. The frequency the peer is on
 * afterwards is the one last sent (dsd_opts::rigctl_sent_freq_hz). A frequency the peer confirmed starts a new symbol
 * timeline and drops the input's queued samples (dsd_engine_note_rigctl_retune()) unless @p rtl_leg_follows: an RTL
 * leg that retunes the stream after this one flushes it (issue #834). */
static dsd_trunk_tune_result
no_carrier_tune_rigctl_if_needed(dsd_opts* opts, dsd_state* state, long int freq, int rtl_leg_follows) {
    if (!legacy_rigctl_leg_present(opts)) {
        return DSD_TRUNK_TUNE_RESULT_FAILED;
    }
    const dsd_rigctl_passband passband = dsd_rigctl_passband_of(opts, NULL);
    if (dsd_rigctl_passband_captures(opts, &passband)) {
        const bool ok = SetScanRowModulation(opts->rigctl_sockfd, passband.kind, passband.bandwidth_hz);
        /* The untyped -Y list holds no scan scope and has no leave restore: every row asks for the session's passband,
           so the reading taken for it is the session's too. The direct control-channel return is told as every rigctl
           leg tells it (dsd_channel_modes_rigctl_request_is_session()): a typed -Y list configured before its first
           row's scope is entered makes it a scan's. */
        if (dsd_channel_modes_rigctl_request_is_session(opts, state)) {
            RigctlMarkSessionPassband(opts->rigctl_sockfd, passband.kind);
        }
        if (!ok) {
            return DSD_TRUNK_TUNE_RESULT_FAILED;
        }
    } else if (opts->setmod_bw != 0) {
        if (!SetModulation(opts->rigctl_sockfd, opts->setmod_bw)) {
            return DSD_TRUNK_TUNE_RESULT_FAILED;
        }
    } else {
        (void)SetModulationKind(opts->rigctl_sockfd, DSD_ANALOG_DEMOD_FM, 0);
    }
    legacy_tune_caches_expire_if_stale();
    /* The frequency this leg sent last is skipped only while the peer still confirms it (RigctlConfirmedFreq()): a
       request another leg made (a manual tune) moved the peer, or left where it is unknown when its reply could not be
       read. */
    if (freq != s_last_rigctl_freq || freq <= 0
        || (unsigned long)freq != (unsigned long)RigctlConfirmedFreq(opts->rigctl_sockfd)) {
        const uint32_t sent_before_hz = dsd_engine_rigctl_peer_before_tune(opts);
        /* Immediately before the frequency is sent: the peer may move and send new audio before it answers, and was on
           the old frequency while it answered the passband request above. */
        dsd_input_cut mark;
        dsd_input_backlog_mark(&mark);
        if (!SetFreq(opts->rigctl_sockfd, freq)) {
            /* Unknown (0) when the peer may have moved: the next tune goes out and counts as a move. */
            s_last_rigctl_freq = -1;
            opts->rigctl_sent_freq_hz = RigctlConfirmedFreq(opts->rigctl_sockfd);
            return DSD_TRUNK_TUNE_RESULT_FAILED;
        }
        s_last_rigctl_freq = freq;
        opts->rigctl_sent_freq_hz = (uint32_t)freq;
        if (!rtl_leg_follows) {
            /* Nothing flushes the stream after this leg (issue #834): the untyped step's RTL leg, where one follows,
               retunes the stream, which flushes it; the direct control-channel return has none. */
            dsd_engine_note_rigctl_retune(opts, state, sent_before_hz, freq, &mark);
        }
    }
    opts->rigctl_sent_freq_hz = (uint32_t)freq;
    return DSD_TRUNK_TUNE_RESULT_OK;
}

#ifdef USE_RADIO
/* The legacy RTL leg: the untyped -Y step and the direct control-channel return. It tunes as a manual tune does
 * (io_control_set_rtl_freq_tagged()), so the cached centre follows the outcome: the centre applied, a timed-out target,
 * or the centre the receiver stayed on after a failure. A timed-out tune hands its ID back through @p out_pending_id
 * when the caller follows it (the step notes it); otherwise any tune that reached the controller supersedes a noted
 * manual tune, since it now decides where the receiver goes (issue #671). */
static dsd_trunk_tune_result
no_carrier_tune_rtl_if_needed(dsd_opts* opts, dsd_state* state, uint32_t rf, uint64_t* out_pending_id,
                              int nothing_moved) {
    if (out_pending_id) {
        *out_pending_id = 0U;
    }
    if (opts->audio_in_type != AUDIO_IN_RTL || !state->rtl_ctx) {
        return DSD_TRUNK_TUNE_RESULT_FAILED;
    }
    legacy_tune_caches_expire_if_stale();
    if (rf == s_last_rtl_freq) {
        return DSD_TRUNK_TUNE_RESULT_OK;
    }
    uint64_t pending_id = 0U;
    const int tune_result = io_control_set_rtl_freq_tagged(opts, state, rf, &pending_id);
    const int refused = tune_result == RTL_STREAM_TUNE_FAILED || tune_result == RTL_STREAM_TUNE_DEFERRED;
    if (tune_result == RTL_STREAM_TUNE_TIMEOUT && out_pending_id) {
        *out_pending_id = pending_id;
    } else if (!refused || !nothing_moved) {
        /* A scan step's or a control-channel return's: its owner's own, which continues a RadioReference import that
           turned it on (issue #803). A refusal or deferral with no other leg having moved the receiver
           (@p nothing_moved) decides nothing about where it goes, so a tune still pending stands (issue #644): the
           controller may still land it, or already did, and its outcome settles what it was for. Once another leg
           moved, it no longer does. */
        dsd_engine_manual_tune_owner_takes_over();
        dsd_engine_manual_tune_supersede(state);
    }
    if (tune_result == RTL_STREAM_TUNE_DEFERRED) {
        return DSD_TRUNK_TUNE_RESULT_DEFERRED;
    }
    if (tune_result != RTL_STREAM_TUNE_OK) {
        /* The receiver may land the request later, or stayed wherever it was: the cache vouches for neither. */
        s_last_rtl_freq = 0;
        return tune_result == RTL_STREAM_TUNE_TIMEOUT ? DSD_TRUNK_TUNE_RESULT_TIMEOUT : DSD_TRUNK_TUNE_RESULT_FAILED;
    }
    s_last_rtl_freq = opts->rtlsdr_center_freq; /* what the controller applied, a coalescing newer target included */
    return DSD_TRUNK_TUNE_RESULT_OK;
}
#endif

/* The RTL leg of untyped_tune_row(): DSD_UNTYPED_STEP_OK, DSD_UNTYPED_STEP_PENDING for a tune that timed out (noted
 * against the row, the scan session and the map), DSD_UNTYPED_STEP_DEFERRED for one deferred behind another owner's
 * (issue #666), or a failure, _FAILED_MOVED when the rigctl leg @p moved the receiver. Without RTL support every tune
 * fails. */
static int
untyped_tune_row_rtl(dsd_opts* opts, dsd_state* state, int row, long int freq, int moved) {
    const int failed = moved ? DSD_UNTYPED_STEP_FAILED_MOVED : DSD_UNTYPED_STEP_FAILED;
#ifdef USE_RADIO
    const uint32_t prior_hz = opts->rtlsdr_center_freq;
    uint64_t pending_id = 0U;
    const dsd_trunk_tune_result result =
        no_carrier_tune_rtl_if_needed(opts, state, (uint32_t)freq, &pending_id, !moved);
    if (result == DSD_TRUNK_TUNE_RESULT_TIMEOUT) {
        dsd_engine_manual_tune_note_pending(state, DSD_MANUAL_TUNE_UNTYPED_STEP, pending_id, (uint32_t)freq, prior_hz,
                                            row, state->lcn_scan_session, state->lcn_list_rev);
        return DSD_UNTYPED_STEP_PENDING;
    }
    if (result == DSD_TRUNK_TUNE_RESULT_DEFERRED) {
        return DSD_UNTYPED_STEP_DEFERRED;
    }
    return (result == DSD_TRUNK_TUNE_RESULT_OK) ? DSD_UNTYPED_STEP_OK : failed;
#else
    UNUSED4(opts, state, row, freq);
    return failed;
#endif
}

/* The RTL leg of a Next or Previous walk the -Y scan owns (issue #644): the operator's own tune, so it reaches the
 * front end whatever the legacy leg last sent. Any answer but a deferral leaves the legacy caches vouching for nothing,
 * as the step's leg treats them, and one the controller took decides where the receiver goes, so it supersedes a noted
 * manual tune; a refusal or a deferral supersedes it only after the rigctl leg @p moved the receiver (issue #644). One
 * that timed out is noted as the walk's (DSD_MANUAL_TUNE_LCN_CYCLE), with its row and direction @p dir. Results as
 * untyped_tune_row_rtl()'s. Without RTL support io_control refuses every tune. */
static int
walk_tune_row_rtl(dsd_opts* opts, dsd_state* state, int row, int dir, uint32_t hz, int moved) {
    const uint32_t prior_hz = opts->rtlsdr_center_freq;
    uint64_t pending_id = 0U;
    const int result = io_control_set_rtl_freq_tagged(opts, state, hz, &pending_id);
    /* A deferral or refusal after the rigctl leg moved the receiver leaves a pending tune deciding nothing. */
    if (result == RTL_STREAM_TUNE_OK || result == RTL_STREAM_TUNE_TIMEOUT || moved) {
        dsd_engine_manual_tune_supersede(state);
    }
    if (result == RTL_STREAM_TUNE_DEFERRED) {
        return DSD_UNTYPED_STEP_DEFERRED;
    }
    dsd_engine_legacy_tune_caches_forget();
    if (result == RTL_STREAM_TUNE_TIMEOUT) {
        dsd_engine_manual_tune_note_lcn_cycle(state, pending_id, hz, prior_hz, row, dir, 1);
        return DSD_UNTYPED_STEP_PENDING;
    }
    if (result == RTL_STREAM_TUNE_OK) {
        return DSD_UNTYPED_STEP_OK;
    }
    return moved ? DSD_UNTYPED_STEP_FAILED_MOVED : DSD_UNTYPED_STEP_FAILED;
}

/* A front end the untyped list can tune: a rigctl peer (legacy_rigctl_leg_present()) or a radio DSD-neo tunes. An I/Q
   replay or stream is neither, rigctl or not (issue #743). */
static int
untyped_front_end_present(const dsd_opts* opts) {
    return legacy_rigctl_leg_present(opts) || dsd_opts_radio_can_tune(opts);
}

/* Puts every configured front end on @p freq for @p row of the untyped list, the rigctl leg first. @p moved is set once
 * a leg has physically retuned the receiver, so a later leg failing still reports the move the caller can no longer
 * take back. An RTL tune that timed out is noted against the row, the scan session and the map
 * (dsd_engine_manual_tune_note_pending()), so its completion can commit the row (dsd_engine_scan_untyped_poll()).
 * @p walk_dir is 0 for the scan's own step (the legacy RTL leg, an UNTYPED_STEP record), 1 or -1 for a Next or
 * Previous walk (walk_tune_row_rtl(), an LCN_CYCLE record; issue #644). Returns a DSD_UNTYPED_STEP_* result; it
 * commits nothing. */
static int
untyped_tune_row(dsd_opts* opts, dsd_state* state, int row, long int freq, int walk_dir, int* moved) {
    *moved = 0;
    if (!untyped_front_end_present(opts)) {
        return DSD_UNTYPED_STEP_FAILED;
    }
    /* The output generation before any leg moves: only a newer capture can be the row's (issue #834). */
    dsd_engine_scan_landing_note_tune(state);
    if (legacy_rigctl_leg_present(opts)) {
        if (no_carrier_tune_rigctl_if_needed(opts, state, freq, opts->audio_in_type == AUDIO_IN_RTL)
            != DSD_TRUNK_TUNE_RESULT_OK) {
            return DSD_UNTYPED_STEP_FAILED;
        }
        *moved = 1;
    }
    if (opts->audio_in_type != AUDIO_IN_RTL) {
        return DSD_UNTYPED_STEP_OK;
    }
    if (walk_dir != 0) {
        return walk_tune_row_rtl(opts, state, row, walk_dir, (uint32_t)freq, *moved);
    }
    return untyped_tune_row_rtl(opts, state, row, freq, *moved);
}

/* Commit @p row of the untyped list as the row on air: the cursor past it, the row recorded as the one heard (issue
 * #666), the tuner the scan's (operator_tuned 0, issue #644), its keys, the received tone cleared (the untyped step
 * never runs the acquisition reset the typed rows do, so a new channel must not inherit the old one's, issue #522), the
 * frequency an analog call on audio input is heard on (issue #667 D9), and fresh scan clocks. A placeholder (0 Hz) row
 * parks where the receiver is: only the cursor and the clocks, so the row heard stays the one the receiver is still
 * on. An entry waiting on the row's tune @p request (0: a landing within its caller's own call, which names none) holds
 * the row there (issue #644). A landed row's quiet check is published at once (issue #834). Runs after the carrier
 * boundary has ended the calls of the row left, under its keys and its name. */
static void
untyped_install_row(const dsd_opts* opts, dsd_state* state, int row, time_t now, uint64_t request) {
    state->lcn_freq_roll = row + 1;
    const long int freq = *dsd_state_trunk_lcn_slot(state, row);
    if (freq != 0) {
        dsd_state_lcn_on_air_note(state, row);
        dsd_scan_row_keys_apply(state, row);
        dsd_analog_rx_reset(state);
        dsd_engine_scan_landing_note_row(state, row, freq, request);
        dsd_engine_scan_entry_landed(state, row, request);
        /* The scan has the tuner on a row of its own (issue #644): the operator's calls ended at the boundary, so a
           start that found no list, or turned the scanner on over a manual tune, stops filing its calls as the
           operator's here, whichever way the list arrived. */
        state->operator_tuned = 0U;
    }
    state->last_cc_sync_time = now;
    state->last_cc_sync_time_m = dsd_decode_now_mono_s();
    dsd_scan_voice_gate_note_retune(state, state->last_cc_sync_time_m);
    if (freq != 0) {
        dsd_engine_scan_quiet_publish_row(opts, state);
    }
}

static int no_carrier_scan_tune_awaited(const dsd_state* state);

/* The facts of the -Y row @p row for a scan quiet check (issue #834): a typed row's mode, or the decoder set in force
   for an untyped row or a typed one inheriting it; an analog row's kind at the width the stream runs it (its own width,
   else the configured one). A typed digital row's decoder runs with the -8 analog monitor beside it when the session
   has one, judged in its class too. */
static void
no_carrier_quiet_row_classes(const dsd_opts* opts, const dsd_state* state, int row, scan_quiet_eligibility* e) {
    const dsd_scan_mode mode =
        dsd_channel_modes_present(state) ? dsd_channel_mode_get(state, (size_t)row) : DSD_SCAN_MODE_INHERIT;
    const int kind = dsd_scan_mode_analog_kind(mode);
    if (mode == DSD_SCAN_MODE_INHERIT) {
        e->classes = scan_quiet_decoder_classes(opts, &e->analog_kind, &e->analog_width_hz);
    } else if (kind < 0) {
        e->classes =
            scan_quiet_monitor_classes(opts, scan_quiet_mode_classes(mode), &e->analog_kind, &e->analog_width_hz);
    } else {
        e->classes = scan_quiet_mode_classes(mode);
        dsd_scan_option_values scratch;
        scan_quiet_analog_facts(opts, state, kind, dsd_engine_channel_scan_row_values(state, row, &scratch), e);
    }
    /* Whether the row can carry a single DMR radio: a shortened reading keeps the DMR floor on it. */
    e->dmr = scan_quiet_visit_dmr(opts, mode);
    /* Why these facts give the row no check, if they give none (issue #834 R6). */
    e->reason = scan_quiet_facts_reason(opts, e, mode);
}

/* The -Y scan's conditions for checking the landed row @p row: the row on air from a landing in this
   session, no operator hold, not avoided, no step, walk or entry waiting on a tune, no analog carrier heard (whatever
   the tone verdict), and another row a step can land on. */
static int
no_carrier_quiet_row_eligible(const dsd_opts* opts, const dsd_state* state, int row) {
    return dsd_engine_scan_landing_is_row(state, row) && dsd_engine_channel_scan_on_air_row(state) == row
           && !state->lcn_scan_hold && !dsd_engine_channel_scan_on_departing_row(state)
           && !dsd_engine_channel_scan_waiting(state) && !no_carrier_scan_tune_awaited(state)
           && dsd_scan_analog_tone_gate(opts, state) == DSD_ANALOG_TONE_GATE_OFF
           && !dsd_scan_analog_carrier_open(opts, state) && dsd_engine_channel_scan_has_other_row(opts, state);
}

/* The facts engine service publishes for the -Y row on air, and the skip decision compares with what was measured. */
static void
no_carrier_quiet_facts(const dsd_opts* opts, const dsd_state* state, scan_quiet_eligibility* e) {
    DSD_MEMSET(e, 0, sizeof *e);
    e->key.owner = SCAN_QUIET_OWNER_Y;
    e->key.index = -1;
    const dsd_engine_scan_landing* landing = dsd_engine_scan_landing_get(state);
    if (!landing || landing->by != DSD_ENGINE_SCAN_LANDING_ROW) {
        return;
    }
    const int row = landing->index;
    e->key.index = row;
    e->key.session = landing->session;
    e->key.epoch = landing->epoch;
    e->key.tune_request = landing->tune_request;
    e->frequency_hz = landing->hz;
    const int rate_hz = dsd_engine_scan_dsp_rate_hz(opts, state);
    e->dsp_rate_hz = rate_hz > 0 ? (uint32_t)rate_hz : 0U;
    if (row >= 0 && row < state->lcn_freq_count) {
        no_carrier_quiet_row_classes(opts, state, row, e);
    }
    scan_quiet_revisions_read(opts, state, &e->revisions);
    e->eligible = no_carrier_quiet_row_eligible(opts, state, row);
}

/* Publish the -Y row on air for its quiet check (issue #834), unless its visit's check is DONE already. */
static void
no_carrier_quiet_publish(const dsd_opts* opts, dsd_state* state) {
    if (scan_quiet_wants_eligibility(opts, state, SCAN_QUIET_OWNER_Y)) {
        scan_quiet_eligibility e;
        no_carrier_quiet_facts(opts, state, &e);
        scan_quiet_publish_eligibility(opts, state, SCAN_QUIET_OWNER_Y, &e);
    }
}

void
dsd_engine_scan_quiet_publish_row(const dsd_opts* opts, dsd_state* state) {
    if (!opts || !state || !opts->scan_skip_silent || opts->scanner_mode != 1 || opts->trunk_scan_enabled == 1
        || state->lcn_scan_resume_pending) {
        return;
    }
    const dsd_engine_scan_landing* landing = dsd_engine_scan_landing_get(state);
    if (landing && landing->by == DSD_ENGINE_SCAN_LANDING_ROW) {
        no_carrier_quiet_publish(opts, state);
    }
}

/* Whether the -Y row on air steps for its quiet result: asked only where no rule that beats a skip
   keeps the row, so a result consumed here always steps (the operator hold, an awaited tune and an avoided row are in
   the row's conditions). RF power is no activity: nothing here touches the hangtime anchor or the voice gate. */
static int
no_carrier_quiet_skip(const dsd_opts* opts, dsd_state* state) {
    if (!opts->scan_skip_silent || scan_quiet_phase_get(state) != SCAN_QUIET_READY) {
        return 0;
    }
    scan_quiet_eligibility facts;
    no_carrier_quiet_facts(opts, state, &facts);
    if (!facts.eligible || !scan_quiet_apply(opts, state, SCAN_QUIET_OWNER_Y, &facts)) {
        return 0;
    }
    scan_quiet_log_skip(state, NULL, facts.key.index);
    return 1;
}

/* The leaves of the timed -Y step that outrank every reason to stay. Returns 1 when one decides the
   pass, with its answer in @p due. */
static int
no_carrier_step_forced(const dsd_opts* opts, dsd_state* state, int tone_gate, int* due) {
    /* The per-visit cap (issue #507) outranks every reason to stay, because every reason to stay
     * can outlast it: sync refreshes the hangtime anchor for as long as a repeater transmits, and
     * the voice gate holds for as long as media keeps arriving. Opt-in, so with the cap off this
     * is a no-op and the rules below decide alone. So does a row the operator avoided, when the scan has somewhere to
     * go and its paced departure is due (issue #644): the frame loop yielded for it while the carrier held sync. */
    /* A commit owed with nothing in flight (issue #899) is recovered on a pace of its own: the row it is owed for
     * keeps no frame, yet its sync keeps refreshing the hangtime anchor. One clock sample serves every rule here. */
    const double now_m = dsd_decode_now_mono_s();
    if (dsd_engine_scan_visit_expired(opts, state, now_m)
        || dsd_engine_channel_scan_departure_due(opts, state, now_m)) {
        *due = 1;
        return 1;
    }
    /* Armed, that recovery governs every timed step below these: none before its deadline, the hangtime rule's
     * included, so the scan steps when the countdown it publishes ends, not on every pass once sync stops. */
    const int owed = dsd_engine_channel_scan_owed_recovery_due(state, now_m);
    if (owed >= 0) {
        *due = owed;
        return 1;
    }
    /* Analog traffic the tone policy rejected (issue #527) does not hold the row: it neither stamps the hangtime anchor
     * nor waits it out, but moves on at this pass. The caller still lets an operator hold keep the row, muted. A list
     * with nowhere else to go (no other row a step can land on: the others avoided, or skipped at every visit for the
     * width of their own demodulator, which the front end refuses, or as am rows nothing demodulates) keeps it muted
     * where it is, as a fixed frequency does: a step would land on the same row, end the reception and judge the same
     * traffic again, and so would the hangtime rule below. A receive-policy leave is answered the same way. */
    if ((!dsd_engine_channel_scan_hold_keeps_row(state)
         && dsd_scan_receive_should_leave(opts, state, state->scan_voice_gate_arrive_m, now_m))
        || tone_gate == DSD_ANALOG_TONE_GATE_REJECTED) {
        *due = dsd_engine_channel_scan_has_other_row(opts, state);
        return 1;
    }
    /* Rejected traffic that ended before this pass came -- its carrier's hangover ran out, or its input paused, between
     * two passes -- holds nothing either: -t since the row landed, or since traffic the policy passed (this traffic
     * before a blocked or unlisted value was confirmed included), is not waited out. With nowhere else to go the rules
     * below decide, as after any carrier. */
    if (dsd_scan_analog_tone_rejection_ended(opts, state) && dsd_engine_channel_scan_has_other_row(opts, state)) {
        *due = 1;
        return 1;
    }
    return 0;
}

/* Whether the -t hangtime has run out on the row on air: since the hangtime anchor (the landing, or the last traffic),
   and, when the input came back from the landing's retune mute after that anchor, since the input came back too
   (dsd_engine_scan_input_listening_since_m()): a HackRF's backlog mute is over half a second at its lowest rates, and
   a row must not be left before the decoder has heard any of it. Not run out while the input is still muted. */
static int
no_carrier_hangtime_ran_out(const dsd_opts* opts, const dsd_state* state, time_t now) {
    if ((now - state->last_cc_sync_time) <= opts->trunk_hangtime) {
        return 0;
    }
    const double listening_m = dsd_engine_scan_input_listening_since_m(opts, state);
    if (listening_m < 0.0) {
        return 0;
    }
    return listening_m <= state->last_cc_sync_time_m
           || (dsd_decode_now_mono_s() - listening_m) > (double)opts->trunk_hangtime;
}

/* The timed -Y step's decision: the forced leaves, then the stays, then the voice gate, then the hangtime
   rule, with a quiet result (issue #834) stepping a row the voice gate still qualifies, or one the hangtime rule
   decides, before its time. Heard voice is the voice gate's alone. */
/* Whether what the -Y row's frames said still holds it (issue #834; docs/trunk-scan.md), one rule for the frame
   boundary and noCarrier(), beside the hangtime anchor each checks itself: -t has not passed since the last checked
   content or the last frame of a protocol with no content check (X2-TDMA, ProVoice, whose frames hold the row while
   they keep coming), or the latest open verdict's hold has not ended, a deadline of its own
   (SCAN_QUIET_PENDING_MAX_MS at most) that adds no -t. */
static int
live_scanner_y_frames_hold_row(const dsd_opts* opts, const dsd_state* state, double now_m) {
    const double last_m =
        state->scan_y_content_m > state->scan_y_unchecked_m ? state->scan_y_content_m : state->scan_y_unchecked_m;
    return now_m - last_m <= (double)opts->trunk_hangtime || now_m < state->scan_y_partial_until_m;
}

static int
no_carrier_scanner_step_is_due(const dsd_opts* opts, dsd_state* state, time_t now) {
    const int tone_gate = dsd_scan_analog_tone_gate(opts, state);
    int due = 0;
    if (no_carrier_step_forced(opts, state, tone_gate, &due)) {
        return due;
    }
    /* A carrier on air under a tone policy holds the row by its verdict, whatever the hangtime anchor says, while the
     * policy is still checking it or once it has allowed it. The check is no activity, so the monitor stamps no anchor
     * for it (dsd_symbol.c), and it stamps allowed traffic only as a block ends, while the tap publishes the carrier
     * and its verdict at each read, part-way through a block (960 samples are 384 ms at 2500 Hz, and span two reads at
     * 22050 Hz): a verdict just turned ALLOWED meets an anchor from before the check. The check is bounded by the
     * policy's window. A check whose carrier ends before a verdict leaves the anchor where it was, so it adds no -t
     * tail, and short bursts the policy never passes cannot park the scanner: the rule below steps once -t has run out
     * since the row landed or since the last block of traffic the policy passed. With no policy in force the verdict
     * is OFF and the carrier holds through its stamps alone, as before the policy existed. */
    if (tone_gate == DSD_ANALOG_TONE_GATE_PENDING || tone_gate == DSD_ANALOG_TONE_GATE_ALLOWED) {
        return 0;
    }
    if (dsd_scan_voice_gate_owns_step(opts, state)) {
        return dsd_scan_voice_gate_should_step(opts, state, dsd_decode_now_mono_s())
               || (opts->scan_skip_silent && dsd_scan_voice_gate_qualifying(opts, state)
                   && no_carrier_quiet_skip(opts, state));
    }
    return (no_carrier_hangtime_ran_out(opts, state, now)
            && !live_scanner_y_frames_hold_row(opts, state, dsd_decode_now_mono_s()))
           || no_carrier_quiet_skip(opts, state);
}

/* The -Y step evaluation with the scan quiet check's engine service around it (issue #834): the row on air is
   published first, so a result its service step collects can be applied at once, and a READY result the decision saw
   and did not apply is declined after it. One load with skip-silent off. */
static int
no_carrier_scanner_step_decided(const dsd_opts* opts, dsd_state* state, time_t now) {
    dsd_engine_channel_scan_note_opening_stay(opts, state);
    if (!opts->scan_skip_silent) {
        return no_carrier_scanner_step_is_due(opts, state, now);
    }
    no_carrier_quiet_publish(opts, state);
    const int due = no_carrier_scanner_step_is_due(opts, state, now);
    scan_quiet_reconcile_declined(opts, state, SCAN_QUIET_OWNER_Y, 0);
    return due;
}

static void
no_carrier_rearm_abandoned_scan(const dsd_opts* opts, dsd_state* state) {
    if (opts->scan_max_visit_ms < 1000 && opts->scan_voice_only != 1) {
        return;
    }
    /* The receiver stayed on this row. An expired cap or voice gate would keep unwinding
     * every decoded frame until a tune succeeds. Reopen its windows so decoding can resume
     * and another attempt waits an interval, including when no tuner is available. From now, not from the pass's
     * start: a peer can take seconds to refuse a tune. */
    state->last_cc_sync_time = dsd_decode_time();
    state->last_cc_sync_time_m = dsd_decode_now_mono_s();
    dsd_scan_voice_gate_note_retune(state, state->last_cc_sync_time_m);
}

/* Whether a step's @p result is a front end refusing its row (issue #666): the timed step, and a late failure of its
   tune, move the cursor past that row, so a row the tuner never takes (a rigctl peer answering RPRT -1 out of its band)
   cannot hold the scan on it for good. A deferred or pending tune is not a refusal, and a step with no front end to ask
   refused no row. */
static int
untyped_step_refused_row(const dsd_opts* opts, int result) {
    return (result == DSD_UNTYPED_STEP_FAILED || result == DSD_UNTYPED_STEP_FAILED_MOVED)
           && untyped_front_end_present(opts);
}

/* The step moved nothing to land on (failed, deferred or pending): the receiver may have moved under a leg that did
   land, so the tone heard on the old frequency no longer describes it (issue #522), and the scan's windows reopen. */
static void
untyped_note_unlanded(const dsd_opts* opts, dsd_state* state, int moved) {
    if (moved) {
        dsd_analog_rx_reset(state);
    }
    no_carrier_rearm_abandoned_scan(opts, state);
}

/* Tune @p row (not a placeholder) as untyped_tune_row() does for @p walk_dir, and commit it if it landed: the
   SCAN_STEP boundary for any move, then the install with clocks from @p now. A row that did not land after a leg moved
   the receiver still clears the tone heard on the row left (issue #522). Returns the DSD_UNTYPED_STEP_* result, and
   in @p moved_out (optional) whether a leg moved the receiver. */
static int
untyped_enter_tuned_row(dsd_opts* opts, dsd_state* state, int row, int walk_dir, time_t now, int* moved_out) {
    int moved = 0;
    const int result = untyped_tune_row(opts, state, row, *dsd_state_trunk_lcn_slot(state, row), walk_dir, &moved);
    if (moved_out) {
        *moved_out = moved;
    }
    if (result == DSD_UNTYPED_STEP_OK || moved) {
        dsd_engine_carrier_boundary(opts, state, DSD_CARRIER_BOUNDARY_SCAN_STEP, 0);
    }
    if (result == DSD_UNTYPED_STEP_OK) {
        untyped_install_row(opts, state, row, now, 0U);
    } else if (moved) {
        dsd_analog_rx_reset(state);
    }
    if (result == DSD_UNTYPED_STEP_PENDING) {
        /* An entry waiting on the row is the noted tune's, whatever its completion already said (issue #644). */
        dsd_engine_scan_entry_intent_bind(state, row, dsd_engine_manual_tune_noted_id());
    }
    return result;
}

int
dsd_engine_scan_untyped_enter_row(dsd_opts* opts, dsd_state* state, int row, double now) {
    if (!opts || !state || row < 0 || row >= state->lcn_freq_count) {
        return DSD_UNTYPED_STEP_FAILED;
    }
    const time_t now_s = (time_t)now;
    /* The row landed last is no longer known to be on air, whatever this step comes to: a placeholder tunes nothing,
       and a tune that fails or is still pending lands nothing (issue #667 D9). */
    dsd_engine_scan_landing_forget(state);
    if (*dsd_state_trunk_lcn_slot(state, row) == 0) {
        untyped_install_row(opts, state, row, now_s, 0U);
        return DSD_UNTYPED_STEP_OK;
    }
    const int result = untyped_enter_tuned_row(opts, state, row, 0, now_s, NULL);
    if (result != DSD_UNTYPED_STEP_OK) {
        /* An abandoned step: the windows reopen, as untyped_note_unlanded() reopens them. */
        no_carrier_rearm_abandoned_scan(opts, state);
    }
    return result;
}

dsd_scan_walk_result
dsd_engine_channel_scan_walk_row(dsd_opts* opts, dsd_state* state, int row, int dir) {
    if (!opts || !state || row < 0 || row >= state->lcn_freq_count || *dsd_state_trunk_lcn_slot(state, row) == 0) {
        return DSD_SCAN_WALK_REFUSED;
    }
    const int walk_dir = dir < 0 ? -1 : 1;
    /* The row landed last is no longer known to be on air, whatever this walk comes to (issue #667 D9), and an entry
       waiting on a landing is no longer the operator's last word (issue #644). */
    dsd_engine_scan_landing_forget(state);
    dsd_engine_scan_entry_intent_cancel(state);
    const int result = untyped_enter_tuned_row(opts, state, row, walk_dir, dsd_decode_time(), NULL);
    switch (result) {
        case DSD_UNTYPED_STEP_OK: return DSD_SCAN_WALK_LANDED;
        case DSD_UNTYPED_STEP_PENDING: return DSD_SCAN_WALK_PENDING;
        case DSD_UNTYPED_STEP_DEFERRED: return DSD_SCAN_WALK_DEFERRED;
        default: break;
    }
    dsd_engine_channel_walk_note_outcome(state, row, walk_dir, 0);
    return DSD_SCAN_WALK_REFUSED;
}

/* The untyped go-to over a resume still pending: the step's tune of @p row, as a resume tunes it. Taken, it replaces
   that resume: landed, the scan runs, held; pending, the scan session moves and the tune just noted is rebound to it,
   so the earlier resume's tune, displaced or late, is no longer the scan's. Nothing moved, nothing changes: the
   earlier resume stands. A leg that moved before a refusal or deferral leaves the scan paused. */
static dsd_scan_goto_result
untyped_goto_over_a_pending_resume(dsd_opts* opts, dsd_state* state, int row) {
    dsd_engine_manual_tune_pending_view pending;
    dsd_engine_manual_tune_pending_read(state, &pending);
    if (pending.joinable && pending.step && pending.row == row) {
        /* That resume's own tune is for this row already: the entry waits on it, with no second one, and the resume's
           landing holds the row. */
        dsd_engine_scan_entry_intent_set(state, row, pending.id);
        return DSD_SCAN_GOTO_PENDING;
    }
    const long int freq = *dsd_state_trunk_lcn_slot(state, row);
    const time_t now = dsd_decode_time();
    int moved = 0;
    const int result = untyped_enter_tuned_row(opts, state, row, 0, now, &moved);
    if (result == DSD_UNTYPED_STEP_OK) {
        dsd_engine_channel_scan_resume_landed(opts, state);
        dsd_engine_scan_entry_hold_now(state);
        return DSD_SCAN_GOTO_HOLDING;
    }
    no_carrier_rearm_abandoned_scan(opts, state);
    if (result == DSD_UNTYPED_STEP_PENDING) {
        /* The tune just noted, even one whose failure came before its wait returned: its outcome is the resume's. */
        const uint64_t id = dsd_engine_manual_tune_noted_id();
        state->lcn_scan_session++;
        dsd_engine_manual_tune_rebind_session(id, state->lcn_scan_session);
        dsd_engine_scan_entry_intent_set(state, row, id);
        return DSD_SCAN_GOTO_PENDING;
    }
    const int deferred = result == DSD_UNTYPED_STEP_DEFERRED;
    if (moved) {
        dsd_engine_channel_scan_resume_failed(opts, state, freq,
                                              deferred ? DSD_SCAN_RESUME_FAILED_DEFERRED : DSD_SCAN_RESUME_FAILED_TUNE);
    }
    return deferred ? DSD_SCAN_GOTO_DEFERRED : DSD_SCAN_GOTO_REFUSED;
}

/* The running untyped go-to: the walk's tune of @p row. A walk of the scan's to @p row still in flight in this session
   (an earlier go-to's, or Next's) is that tune: the entry waits on it, with no second tune, as the trunk scan's go-to
   waits on a park in flight, and an entry hold on the row left goes as at any go-to. */
static dsd_scan_goto_result
untyped_goto_running(dsd_opts* opts, dsd_state* state, int row) {
    dsd_engine_manual_tune_pending_view pending;
    dsd_engine_manual_tune_pending_read(state, &pending);
    /* The scan's own tune of the row, a walk's or the timed step's, still in flight: the entry waits on it, named from
       the same read that found it joinable. */
    if (pending.joinable && pending.row == row && (pending.scan_walk || pending.step)) {
        dsd_engine_scan_entry_hold_replaced(state);
        dsd_engine_scan_entry_intent_set(state, row, pending.id);
        return DSD_SCAN_GOTO_PENDING;
    }
    int moved = 0;
    const int result = untyped_enter_tuned_row(opts, state, row, 1, dsd_decode_time(), &moved);
    if (result == DSD_UNTYPED_STEP_OK) {
        dsd_engine_scan_entry_hold_now(state);
        return DSD_SCAN_GOTO_HOLDING;
    }
    const int deferred = result == DSD_UNTYPED_STEP_DEFERRED;
    if (result != DSD_UNTYPED_STEP_PENDING && !moved) {
        /* Nothing moved: the scan, the entry before this one and the row confirmed on air stand. */
        return deferred ? DSD_SCAN_GOTO_DEFERRED : DSD_SCAN_GOTO_REFUSED;
    }
    /* The receiver left the row landed, or will (issue #667 D9), and an entry hold on it goes with it (issue #644). */
    dsd_engine_scan_landing_forget(state);
    dsd_engine_scan_entry_hold_replaced(state);
    if (result == DSD_UNTYPED_STEP_PENDING) {
        dsd_engine_scan_entry_intent_set(state, row, dsd_engine_manual_tune_noted_id());
        return DSD_SCAN_GOTO_PENDING;
    }
    /* A leg moved: the entry before this one goes with the movement, and a refusal is Next's. */
    dsd_engine_scan_entry_intent_cancel(state);
    if (deferred) {
        return DSD_SCAN_GOTO_DEFERRED;
    }
    dsd_engine_channel_walk_note_outcome(state, row, 1, 0);
    return DSD_SCAN_GOTO_REFUSED;
}

dsd_scan_goto_result
dsd_engine_scan_untyped_goto_row(dsd_opts* opts, dsd_state* state, int row) {
    if (!opts || !state || row < 0 || row >= state->lcn_freq_count || *dsd_state_trunk_lcn_slot(state, row) == 0) {
        return DSD_SCAN_GOTO_REFUSED;
    }
    return state->lcn_scan_resume_pending ? untyped_goto_over_a_pending_resume(opts, state, row)
                                          : untyped_goto_running(opts, state, row);
}

void
dsd_engine_channel_walk_note_outcome(dsd_state* state, int row, int dir, int landed) {
    if (!state || row < 0 || row >= state->lcn_freq_count) {
        return;
    }
    if (landed) {
        state->lcn_freq_roll = row + 1;
        dsd_state_lcn_on_air_note(state, row);
        return;
    }
    dsd_state_lcn_on_air_note_refused(state);
    if (dir < 0) {
        dsd_state_lcn_back_retry_note(state, row);
        return;
    }
    const int seen = state->lcn_freq_roll;
    state->lcn_freq_roll = row + 1;
    if (state->scan_voice_gate_roll_seen == seen) {
        state->scan_voice_gate_roll_seen = state->lcn_freq_roll;
    }
    if (state->scan_visit_roll_seen == seen) {
        state->scan_visit_roll_seen = state->lcn_freq_roll;
    }
}

/* Whether a settled untyped step's row is still the current scan's to commit (dsd_engine_scan_untyped_poll()). */
static int
untyped_settled_row_is_current(const dsd_opts* opts, const dsd_state* state, const dsd_manual_tune_settled* settled) {
    return dsd_channel_scan_owns_tuner(opts, state) && opts->trunk_scan_enabled != 1
           && !dsd_channel_modes_present(state) && settled->scan_session == state->lcn_scan_session
           && settled->list_rev == state->lcn_list_rev && settled->row >= 0 && settled->row < state->lcn_freq_count
           && *dsd_state_trunk_lcn_slot_const(state, settled->row) == (long int)settled->requested_hz;
}

/* A settled step whose row is no longer the current scan's (dsd_engine_scan_untyped_poll()). A landing still moved the
   receiver, to a carrier no row or pause boundary has seen (a pause in place forgot only the carrier it left): the
   boundary runs for the move, so nothing decoded on the old carrier carries over. It is a tune's boundary, under the
   P25 SM tick guard: the scan left the tuner, which trunking may have taken since (`t`), its recovery ticks running.
   A resume whose own row it was (issue #671: its session, its list) can no longer land, so the scan goes back to
   paused. The engine loop's poll holds no guard. */
static void
untyped_settle_stale_row(dsd_opts* opts, dsd_state* state, const dsd_manual_tune_settled* settled, int polled) {
    if (polled == DSD_MANUAL_TUNE_LANDED) {
        dsd_engine_carrier_boundary(opts, state, DSD_CARRIER_BOUNDARY_TUNE, 0);
    }
    if (state->lcn_scan_resume_pending && !dsd_channel_modes_present(state)
        && settled->scan_session == state->lcn_scan_session) {
        dsd_engine_channel_scan_resume_failed(opts, state, (long int)settled->requested_hz,
                                              polled == DSD_MANUAL_TUNE_DROPPED ? DSD_SCAN_RESUME_INTERRUPTED
                                                                                : DSD_SCAN_RESUME_FAILED_TUNE);
    }
}

/* A walk's tune that timed out has settled (issue #644): a drop changes nothing, since what dropped it decides the
   receiver. A walk off any scan is app-control's to settle (the hook it installs,
   <dsd-neo/runtime/channel_scan_hooks.h>). One the -Y scan owns commits its row as the scan's step does, or passes it
   by the walk's refusal rules, while the scan is still that one; otherwise a landing only moved the receiver, so the
   boundary runs for the move. */
static void
untyped_settle_walk(dsd_opts* opts, dsd_state* state, const dsd_manual_tune_settled* settled, int polled) {
    const int landed = polled == DSD_MANUAL_TUNE_LANDED;
    if (!landed && settled->scan_owned) {
        /* An entry waiting on the tune holds nothing: it will not land (issue #644). A tune that failed keeps the
           entry's failure for its toast; one dropped, because something else took the tuner, is no failure of it. */
        if (polled == DSD_MANUAL_TUNE_DROPPED) {
            dsd_engine_scan_entry_intent_drop_request(state, settled->id);
        } else {
            dsd_engine_scan_entry_intent_fail_request(state, settled->id, DSD_SCAN_GOTO_REFUSED, NULL);
        }
    }
    if (polled == DSD_MANUAL_TUNE_DROPPED) {
        return;
    }
    if (!settled->scan_owned) {
        const dsd_channel_walk_settle_fn settle = dsd_channel_walk_settle_hook_get();
        if (settle) {
            settle(opts, state, settled->row, settled->dir, settled->requested_hz, settled->list_rev, landed,
                   settled->move_judge, settled->move_from_hz);
        }
        return;
    }
    if (!untyped_settled_row_is_current(opts, state, settled)) {
        if (landed) {
            dsd_engine_carrier_boundary(opts, state, DSD_CARRIER_BOUNDARY_TUNE, 0);
        }
        return;
    }
    if (landed) {
        dsd_engine_carrier_boundary(opts, state, DSD_CARRIER_BOUNDARY_SCAN_STEP, 0);
        untyped_install_row(opts, state, settled->row, dsd_decode_time(), settled->id);
        return;
    }
    dsd_engine_channel_walk_note_outcome(state, settled->row, settled->dir, 0);
}

/* An untyped list's resume waits on its row tune's record (issue #644). With none noted, nothing will ever settle it:
   it ends here as interrupted, the scan paused as before it, so nothing says it is still resuming and `y` resumes
   again. The toast names the row the resume would take from the kept cursor. */
static void
untyped_end_resume_waiting_on_nothing(dsd_opts* opts, dsd_state* state) {
    if (!state->lcn_scan_resume_pending || dsd_channel_modes_present(state) || dsd_engine_manual_tune_noted()) {
        return;
    }
    const int row = dsd_engine_scan_untyped_find_row(state, state->lcn_freq_roll, 1);
    const long int freq = row >= 0 ? *dsd_state_trunk_lcn_slot_const(state, row) : 0L;
    dsd_engine_channel_scan_resume_failed(opts, state, freq, DSD_SCAN_RESUME_INTERRUPTED);
}

/* An entry on an untyped list's row waits on the tune noted for it (issue #644). One naming no tune, or one no longer
   noted, would wait for good: it fails here, kept for its toast, as its tune's failure would have failed it. */
static void
untyped_end_entry_waiting_on_nothing(dsd_state* state) {
    const dsd_engine_scan_entry_intent intent = dsd_engine_scan_entry_intent_get(state);
    if (!intent.active || intent.by != DSD_ENGINE_SCAN_LANDING_ROW || dsd_channel_modes_present(state)
        || (intent.request != 0U && intent.request == dsd_engine_manual_tune_noted_id())) {
        return;
    }
    dsd_engine_scan_entry_intent_fail(state, DSD_SCAN_GOTO_REFUSED);
}

int
dsd_engine_scan_untyped_poll(dsd_opts* opts, dsd_state* state) {
    const int polled = dsd_engine_manual_tune_poll(opts, state);
    if (polled == DSD_MANUAL_TUNE_NONE && opts && state) {
        untyped_end_resume_waiting_on_nothing(opts, state);
        untyped_end_entry_waiting_on_nothing(state);
    }
    if (polled == DSD_MANUAL_TUNE_NONE || !opts || !state) {
        return polled;
    }
    dsd_manual_tune_settled settled;
    dsd_engine_manual_tune_last_settled(&settled);
    if (settled.kind == DSD_MANUAL_TUNE_LCN_CYCLE) {
        untyped_settle_walk(opts, state, &settled, polled);
        /* A walk off any scan owned the tuner through its settling: the state machines' recovery may run again. */
        dsd_engine_manual_tune_walk_settled();
        return polled;
    }
    if (settled.kind != DSD_MANUAL_TUNE_UNTYPED_STEP) {
        return polled;
    }
    if (!untyped_settled_row_is_current(opts, state, &settled)) {
        untyped_settle_stale_row(opts, state, &settled, polled);
        return polled;
    }
    const time_t now = dsd_decode_time();
    if (polled == DSD_MANUAL_TUNE_LANDED) {
        /* A resume's landing ends the manual session's calls under no row's name, then publishes the scan (issue
           #671). */
        dsd_engine_carrier_boundary(opts, state, DSD_CARRIER_BOUNDARY_SCAN_STEP, 0);
        untyped_install_row(opts, state, settled.row, now, settled.id);
        dsd_engine_channel_scan_resume_landed(opts, state);
    } else if (state->lcn_scan_resume_pending) {
        /* Failed, or dropped (a newer tune, a stream reopen): the row never lands, so the resume never does. */
        dsd_engine_channel_scan_resume_failed(opts, state, (long int)settled.requested_hz,
                                              polled == DSD_MANUAL_TUNE_DROPPED ? DSD_SCAN_RESUME_INTERRUPTED
                                                                                : DSD_SCAN_RESUME_FAILED_TUNE);
    } else if (polled == DSD_MANUAL_TUNE_FAILED) {
        /* The front end refused the row late: the cursor moves past it, as at a refusal in the step (issue #666), and
           an entry waiting on the step's tune failed with it (issue #644). */
        state->lcn_freq_roll = settled.row + 1;
        dsd_state_lcn_on_air_note_refused(state);
        no_carrier_rearm_abandoned_scan(opts, state);
        dsd_engine_scan_entry_intent_fail_request(state, settled.id, DSD_SCAN_GOTO_REFUSED, NULL);
    } else {
        /* A step dropped while the scan runs (a newer tune, a stream reopen) failed nothing: what replaced it decides
           the receiver, and the scan's windows stay as they are, as they did before a drop was reported. An entry
           waiting on it holds nothing. */
        dsd_engine_scan_entry_intent_drop_request(state, settled.id);
    }
    return polled;
}

/* Whether a tune of the -Y scan's that the rotation waits for still waits on its outcome (issue #644): a Next or
   Previous walk the scan owns, which commits the row or applies the walk's own refusal rules, so the timed step never
   supersedes it (a Previous would turn into a forward step); or the timed step's own tune that an entry joined, so a
   step taken again (the dwell is still expired) never cancels the entry. The landing restarts the clocks; a late
   failure or a drop leaves them, so the rotation goes on at its own time. */
static int
no_carrier_scan_tune_awaited(const dsd_state* state) {
    dsd_engine_manual_tune_pending_view pending;
    dsd_engine_manual_tune_pending_read(state, &pending);
    if (!pending.joinable || pending.row < 0) {
        return 0;
    }
    if (pending.scan_walk) {
        return 1;
    }
    const dsd_engine_scan_entry_intent intent = dsd_engine_scan_entry_intent_get(state);
    return pending.step && dsd_engine_scan_entry_intent_is(state, pending.row) && intent.request != 0U
           && intent.request == pending.id;
}

int
dsd_engine_channel_scan_departure_due(const dsd_opts* opts, dsd_state* state, double now_m) {
    /* A tetra-dmo row on air is judged again at every pass that asks (issue #890 D5). */
    dsd_engine_channel_scan_tetra_judge(opts, state);
    if (!opts || !state || opts->scanner_mode != 1 || opts->trunk_scan_enabled == 1 || now_m < state->lcn_avoid_depart_m
        || !dsd_engine_channel_scan_on_departing_row(state) || !dsd_state_trunk_lcn_user_list_present(opts, state)) {
        return 0;
    }
    /* A tune of the scan's still in flight decides first: its landing leaves the row, its failure paces the retry. */
    if (dsd_engine_channel_scan_waiting(state) || dsd_engine_manual_tune_pending_row(state, NULL) >= 0) {
        return 0;
    }
    /* The avoided row on air is no row a step lands on, so any counted is somewhere else to go; a tetra-dmo row whose
       chain cannot run on air may still count as one, so it needs another row. With none, the next look waits the step
       cadence, as after a step: the row walk runs once a cadence, not on every frame. */
    if (dsd_engine_channel_scan_on_avoided_row(state) ? dsd_engine_channel_scan_reachable_rows(opts, state) > 0
                                                      : dsd_engine_channel_scan_has_other_row(opts, state)) {
        return 1;
    }
    dsd_engine_channel_scan_departure_note(opts, state, now_m);
    return 0;
}

void
dsd_engine_channel_scan_departure_note(const dsd_opts* opts, dsd_state* state, double now_m) {
    if (!opts || !state) {
        return;
    }
    const double span_s = opts->trunk_hangtime >= 1.0f ? (double)opts->trunk_hangtime : 1.0;
    state->lcn_avoid_depart_m = now_m + span_s;
}

/* Whether the timed -Y step stays where it is this pass, though due: the operator hold keeps the row on air, unless the
   operator avoided it (dsd_engine_channel_scan_hold_keeps_row(), issue #644: the hold then keeps the row the step lands
   on), or a walk the scan owns, or the step's own tune an entry joined, still waits on its tune. A step off an avoided
   row paces the next departure, and none is taken before it (dsd_state::lcn_avoid_depart_m): with no carrier the dwell
   stays expired, so a refused step would otherwise be retried on every pass. */
static int
no_carrier_step_stays(const dsd_opts* opts, dsd_state* state) {
    if (dsd_engine_channel_scan_hold_keeps_row(state) || no_carrier_scan_tune_awaited(state)) {
        return 1;
    }
    if (dsd_engine_channel_scan_on_departing_row(state)) {
        const double now_m = dsd_decode_now_mono_s();
        if (now_m < state->lcn_avoid_depart_m) {
            return 1;
        }
        dsd_engine_channel_scan_departure_note(opts, state, now_m);
    }
    return 0;
}

/* The timed -Y step. Returns non-zero when the receiver moved to another frequency, so the caller runs the carrier
   boundary (ending any call still open as an explicit release rather than a sync loss) before it commits the row the
   step landed on, which @p install_row names (-1: none). */
static int
no_carrier_step_scanner_mode_if_needed(dsd_opts* opts, dsd_state* state, time_t now, int* install_row) {
    *install_row = -1;
    /* Channels learned over the air (a DMR site's broadcasts) are no list to scan: a -Y session without one of the
       user's stays where it is until one is imported. */
    if (opts->scanner_mode != 1 || opts->trunk_scan_enabled == 1 || !dsd_state_trunk_lcn_user_list_present(opts, state)
        || !no_carrier_scanner_step_decided(opts, state, now)) {
        return 0;
    }
    // An operator hold pauses the rotation where it stands. The dwell timer is left alone:
    // the command that releases the hold restarts it, so the row gets a full hangtime.
    if (no_carrier_step_stays(opts, state)) {
        return 0;
    }

    if (dsd_channel_modes_present(state)) {
        const int result = dsd_engine_channel_scan_step(opts, state);
        if (result < 0) {
            no_carrier_rearm_abandoned_scan(opts, state);
        }
        return result > 0;
    }
    no_carrier_reset_nxdn_scan_markers(state);
    /* The rotation goes on forward from the cursor, whatever a refused Previous left to retry (issue #666). */
    dsd_state_lcn_back_retry_clear(state);
    // Rows the operator avoided are stepped over in this same pass rather than costing a
    // hangtime each, so a long run of avoids does not stall the scan.
    const int row = dsd_engine_scan_untyped_find_row(state, state->lcn_freq_roll, 0);
    if (row < 0) {
        /* Nowhere to go (an empty list, or every row avoided): the receiver stays, so the windows an expired cap or
           voice gate would otherwise keep closing on every frame reopen, as after an abandoned step (issue #671). */
        no_carrier_rearm_abandoned_scan(opts, state);
        return 0;
    }
    state->lcn_freq_roll = row;
    /* The row landed last is no longer known to be on air, whatever this step comes to (issue #667 D9), and an entry
       waiting on a landing is no longer the operator's last word (issue #644). */
    dsd_engine_scan_landing_forget(state);
    dsd_engine_scan_entry_intent_cancel(state);

    const long int freq = *dsd_state_trunk_lcn_slot(state, row);
    if (freq == 0) {
        // A zero entry parks on the current frequency rather than retuning, so it is not a hop.
        untyped_install_row(opts, state, row, now, 0U);
        return 0;
    }
    // Tracks whether the receiver has physically moved yet, so a later leg failing cannot retract a
    // move that already happened. With both rigctl and an RTL front end configured the rigctl leg
    // runs first and commits s_last_rigctl_freq; if the RTL tune then fails the scan step is
    // abandoned, but the radio is no longer on the frequency the open call was decoded from. That
    // still has to report as a hop or the finalizer ends the call as sync loss and leaves it
    // reacquirable by whatever decodes next -- on a different frequency. A tune that timed out commits
    // its row only once it lands (issue #671): until then the cursor, the keys and the clocks stay. A row a
    // front end refused is passed (issue #666): the cursor moves past it, and only the cursor, so the row heard,
    // its keys and the deadline stay; with no row heard recorded yet, none, not the refused row before the cursor.
    // A deferred tune keeps the cursor for a retry.
    int moved = 0;
    const int result = untyped_tune_row(opts, state, row, freq, 0, &moved);
    if (result == DSD_UNTYPED_STEP_OK) {
        *install_row = row;
        return 1;
    }
    if (untyped_step_refused_row(opts, result)) {
        state->lcn_freq_roll = row + 1;
        dsd_state_lcn_on_air_note_refused(state);
    }
    untyped_note_unlanded(opts, state, moved);
    return moved;
}

static int
no_carrier_is_cc_return_due(const dsd_opts* opts, const dsd_state* state, time_t now) {
    /* The operator's walk off any scan waiting on its tune owns the tuner (issue #644): its landing hands the voice
       channel over, and its failure leaves the return to the next pass. */
    if ((opts->trunk_enable != 1) || (opts->trunk_is_tuned != 1) || dsd_engine_manual_tune_operator_walk_noted()) {
        return 0;
    }
    if (dsd_trunk_p25_recovery_allowed(opts, state)
        && p25_sm_vc_reacquire_hold_active(p25_sm_get_ctx(), opts, state, dsd_decode_now_mono_s())) {
        return 0;
    }

    double dt = (state->last_vc_sync_time == 0) ? 1e9 : (double)(now - state->last_vc_sync_time);
    return dt > opts->trunk_hangtime;
}

static int
no_carrier_has_mapped_dmr_rest_channel(const dsd_state* state) {
    /* A rest channel DMR left behind never overrides a P25 or NXDN control channel validated since. */
    if (state->trunk_recovery_protocol == DSD_TRUNK_RECOVERY_P25
        || state->trunk_recovery_protocol == DSD_TRUNK_RECOVERY_NXDN || state->dmr_rest_channel < 0
        || state->dmr_rest_channel >= DSD_TRUNK_CHAN_MAP_SIZE) {
        return 0;
    }
    return (state->trunk_chan_map[state->dmr_rest_channel] != 0) ? 1 : 0;
}

static long
no_carrier_select_control_channel(dsd_state* state) {
    long cc = (state->trunk_cc_freq != 0) ? state->trunk_cc_freq : state->p25_cc_freq;
    if (cc == 0) {
        return 0;
    }
    if (no_carrier_has_mapped_dmr_rest_channel(state)) {
        cc = state->trunk_chan_map[state->dmr_rest_channel];
        state->p25_cc_freq = cc;
        state->trunk_cc_freq = cc;
    }
    return cc;
}

static int
no_carrier_p25_frames_enabled(const dsd_opts* opts) {
    return (opts->frame_p25p1 == 1 || opts->frame_p25p2 == 1) ? 1 : 0;
}

static int
no_carrier_generic_trunk_synctype(int synctype) {
    if (DSD_SYNC_IS_DMR(synctype) || DSD_SYNC_IS_NXDN(synctype) || DSD_SYNC_IS_EDACS(synctype)
        || DSD_SYNC_IS_TETRA(synctype)) {
        return 1;
    }
    return DSD_SYNC_IS_X2TDMA(synctype) ? 1 : 0;
}

static int
no_carrier_has_active_p25_voice_state(const dsd_opts* opts, const dsd_state* state) {
    if (opts->trunk_is_tuned != 1) {
        return 0;
    }
    /* A configured P25 follow can tune before CC identity is decoded, but it
     * still has a P25 control-channel frequency and a tracked P25 voice channel.
     * Requiring both avoids treating generic tune bookkeeping as P25 state. */
    return (state->p25_cc_freq != 0 && (state->p25_vc_freq[0] != 0 || state->p25_vc_freq[1] != 0)) ? 1 : 0;
}

static int
no_carrier_has_selectable_control_channel(const dsd_state* state) {
    return (state->trunk_cc_freq != 0 || state->p25_cc_freq != 0) ? 1 : 0;
}

static void
no_carrier_clear_stale_p25_return_hints_after_generic_activity(const dsd_opts* opts, dsd_state* state) {
    if (!opts || !state) {
        return;
    }
    if (opts->trunk_enable != 1) {
        return;
    }
    if (state->trunk_recovery_protocol == DSD_TRUNK_RECOVERY_P25) {
        return; // A raw false sync cannot erase validated P25 ownership or return hints.
    }
    if (!no_carrier_generic_trunk_synctype(state->lastsynctype)
        && !no_carrier_generic_trunk_synctype(state->synctype)) {
        return;
    }

    // A hand-set seed (-X, menu) is the user's, not a return hint; it stays, unproven.
    if (state->p2_hardset == 0) {
        state->p2_cc = 0;
        state->p2_wacn = 0;
        state->p2_sysid = 0;
    }
    dsd_state_forget_p2_proof(state);
    state->p2_rfssid = 0;
    state->p2_siteid = 0;
    state->p25_cc_is_tdma = 2; // The shared CC anchor no longer identifies a P25 session.
    state->p25_sys_is_tdma = 0;
    state->p25_vc_freq[0] = 0;
    state->p25_vc_freq[1] = 0;
    state->p25_p2_active_slot = -1;
    state->p25_p2_audio_allowed[0] = 0;
    state->p25_p2_audio_allowed[1] = 0;
    state->p25_crypto_state[0] = DSD_P25_CRYPTO_UNKNOWN;
    state->p25_crypto_state[1] = DSD_P25_CRYPTO_UNKNOWN;
    DSD_MEMSET(state->p25_p2_rekey, 0, sizeof(state->p25_p2_rekey));
}

static int
no_carrier_is_p25_trunk_return(const dsd_opts* opts, const dsd_state* state) {
    if (!opts || !state || opts->trunk_enable != 1 || !no_carrier_p25_frames_enabled(opts)) {
        return 0;
    }
    if (state->trunk_recovery_protocol == DSD_TRUNK_RECOVERY_P25) {
        return 1;
    }
    if (no_carrier_has_mapped_dmr_rest_channel(state)) {
        return 0;
    }
    if (DSD_SYNC_IS_P25(state->lastsynctype) || DSD_SYNC_IS_P25(state->synctype)) {
        return 1;
    }
    if (no_carrier_generic_trunk_synctype(state->lastsynctype) || no_carrier_generic_trunk_synctype(state->synctype)) {
        return 0;
    }
    return no_carrier_has_active_p25_voice_state(opts, state);
}

static int
no_carrier_should_clear_generic_p25_alias(const dsd_state* state, long cc, int is_p25_return) {
    if (is_p25_return) {
        return 0;
    }
    if (no_carrier_has_mapped_dmr_rest_channel(state)) {
        return 1;
    }
    return (state->p25_cc_freq != 0 && state->trunk_cc_freq != 0 && state->p25_cc_freq != state->trunk_cc_freq
            && state->p25_cc_freq != cc)
               ? 1
               : 0;
}

static void
no_carrier_sync_selected_control_channel(dsd_state* state, long cc, int is_p25_return, int clear_generic_p25_alias) {
    if (cc == 0) {
        return;
    }

    const int selected_existing_p25_alias = (state->p25_cc_freq == cc) ? 1 : 0;
    state->trunk_cc_freq = cc;
    if (is_p25_return) {
        state->p25_cc_freq = cc;
    } else if (clear_generic_p25_alias || !selected_existing_p25_alias) {
        state->p25_cc_freq = 0;
    }
}

static void
no_carrier_sync_helper_tune_cache(const dsd_opts* opts, const dsd_state* state, long cc) {
    if (cc == 0) {
        return;
    }
    legacy_tune_caches_expire_if_stale(); // the helper's own request is where the radio goes now
    if (opts->use_rigctl == 1) {
        s_last_rigctl_freq = cc;
    }
#ifdef USE_RADIO
    if (opts->audio_in_type == AUDIO_IN_RTL && state->rtl_ctx) {
        s_last_rtl_freq = (uint32_t)cc;
    }
#else
    UNUSED(state);
#endif
}

// `reason` is the caller's: SYNC_LOSS when the carrier simply went away and the transmission may
// resume on the next burst that decodes, EXPLICIT when the receiver has retuned and whatever was on
// the old frequency cannot be reacquired here no matter what the next epoch looks like.
static void
no_carrier_clear_voice_tune_state(dsd_opts* opts, dsd_state* state, dsd_call_end_reason reason) {
    dsd_engine_end_calls(opts, state, dsd_decode_now_mono_s(), reason, 0);
    opts->trunk_is_tuned = 0;
    state->p25_vc_freq[0] = 0;
    state->p25_vc_freq[1] = 0;
    state->trunk_vc_freq[0] = 0;
    state->trunk_vc_freq[1] = 0;
    state->p25_p2_active_slot = -1;
    state->p25_p2_audio_allowed[0] = 0;
    state->p25_p2_audio_allowed[1] = 0;
    state->p25_crypto_state[0] = DSD_P25_CRYPTO_UNKNOWN;
    state->p25_crypto_state[1] = DSD_P25_CRYPTO_UNKNOWN;
    DSD_MEMSET(state->p25_p2_rekey, 0, sizeof(state->p25_p2_rekey));
}

static dsd_trunk_tune_result
no_carrier_return_to_cc_correlated(dsd_opts* opts, dsd_state* state, uint64_t* out_request_id) {
    const uint64_t request_id = dsd_trunk_tuning_request_begin();
    if (out_request_id) {
        *out_request_id = request_id;
    }
    if (request_id == 0U) {
        return DSD_TRUNK_TUNE_RESULT_FAILED;
    }

    dsd_trunk_tune_result result = dsd_engine_return_to_cc_request(opts, state, request_id);
    if (result == DSD_TRUNK_TUNE_RESULT_PENDING) {
        dsd_trunk_tuning_request_mark_ready(request_id);
        dsd_trunk_tune_result status = dsd_trunk_tuning_request_status(request_id, NULL);
        return status == DSD_TRUNK_TUNE_RESULT_OK ? status : result;
    }
    dsd_trunk_tuning_request_complete(request_id, result);
    return dsd_trunk_tuning_request_status(request_id, NULL);
}

static int
no_carrier_try_helper_return_to_cc(dsd_opts* opts, dsd_state* state, long cc, int p25_return,
                                   int clear_generic_p25_alias, int* helper_attempted,
                                   dsd_trunk_tune_result* helper_result, uint64_t* out_request_id) {
    if (helper_result) {
        *helper_result = DSD_TRUNK_TUNE_RESULT_OK;
    }
    if (!p25_return) {
        return 0;
    }

    *helper_attempted = 1;
    if (!p25_sm_tick_guard_try_enter()) {
        if (helper_result) {
            *helper_result = DSD_TRUNK_TUNE_RESULT_DEFERRED;
        }
        return 0;
    }
    /* The watchdog owns this same context. Keep the selected CC, retune, and
     * request handoff atomic even when the tuner wait blocks. */
    const long old_p25_cc_freq = state->p25_cc_freq;
    const long old_trunk_cc_freq = state->trunk_cc_freq;
    no_carrier_sync_selected_control_channel(state, cc, p25_return, clear_generic_p25_alias);

    uint64_t tune_request_id = 0U;
    dsd_trunk_tune_result tune_result = no_carrier_return_to_cc_correlated(opts, state, &tune_request_id);
    *out_request_id = tune_request_id;
    if (tune_result == DSD_TRUNK_TUNE_RESULT_PENDING) {
        (void)p25_sm_await_pending_cc_tune(p25_sm_get_ctx(), opts, state, tune_request_id, "no-carrier");
    } else if (tune_result == DSD_TRUNK_TUNE_RESULT_OK) {
        double completed_m = 0.0;
        (void)dsd_trunk_tuning_request_status(tune_request_id, &completed_m);
        if (completed_m <= 0.0) {
            completed_m = dsd_decode_now_mono_s();
        }
        (void)p25_sm_restart_pending_cc_acquisition(p25_sm_get_ctx(), opts, state, completed_m, "no-carrier");
    }
    if (helper_result) {
        *helper_result = tune_result;
    }
    if (!dsd_trunk_tune_result_is_ok(tune_result)) {
        if (tune_result != DSD_TRUNK_TUNE_RESULT_DEFERRED) {
            state->p25_cc_freq = old_p25_cc_freq;
            state->trunk_cc_freq = old_trunk_cc_freq;
        }
        p25_sm_tick_guard_leave();
        return 0;
    }

    no_carrier_sync_helper_tune_cache(opts, state, cc);
    state->edacs_tuned_lcn = -1;
    state->dmr_rest_channel = -1;
    p25_sm_tick_guard_leave();
    return 1;
}

static int
no_carrier_generic_recovery_is_current(const dsd_state* state, long cc, dsd_trunk_tune_result status) {
    return status == DSD_TRUNK_TUNE_RESULT_OK && s_no_carrier_generic_recovery_state == state
           && s_no_carrier_generic_recovery_cc == cc
           && s_no_carrier_generic_recovery_expected_generation == dsd_trunk_tuning_generation();
}

static int
no_carrier_accept_generic_gate_recovery(const dsd_opts* opts, dsd_state* state, long cc, uint64_t* out_request_id) {
    *out_request_id = s_no_carrier_generic_recovery_request_id;
    no_carrier_clear_generic_recovery_tracking();
    no_carrier_sync_helper_tune_cache(opts, state, cc);
    state->edacs_tuned_lcn = -1;
    state->dmr_rest_channel = -1;
    return 1;
}

static int
no_carrier_try_generic_gate_recovery(dsd_opts* opts, dsd_state* state, long cc, int p25_return,
                                     int clear_generic_p25_alias, int* helper_attempted, uint64_t* out_request_id) {
    if (p25_return) {
        return 0;
    }

    if (s_no_carrier_generic_recovery_request_id != 0U) {
        const dsd_trunk_tune_result status =
            dsd_trunk_tuning_request_status(s_no_carrier_generic_recovery_request_id, NULL);
        *helper_attempted = 1;
        if (status == DSD_TRUNK_TUNE_RESULT_PENDING) {
            return 0;
        }
        const uint64_t unresolved_request_id = dsd_trunk_tuning_pending_request();
        if (unresolved_request_id == 0U) {
            if (no_carrier_generic_recovery_is_current(state, cc, status)) {
                return no_carrier_accept_generic_gate_recovery(opts, state, cc, out_request_id);
            }
            /* The old target failed, changed, or was superseded by a newer
             * completed tune. Establish a fresh boundary for the current CC. */
        }
        if (unresolved_request_id != 0U
            && dsd_trunk_tuning_request_status(unresolved_request_id, NULL) == DSD_TRUNK_TUNE_RESULT_PENDING) {
            return 0;
        }
    } else {
        const uint64_t unresolved_request_id = dsd_trunk_tuning_pending_request();
        if (unresolved_request_id == 0U) {
            return 0;
        }
        *helper_attempted = 1;
        if (dsd_trunk_tuning_request_status(unresolved_request_id, NULL) == DSD_TRUNK_TUNE_RESULT_PENDING) {
            /* Do not replace correlated work with a second direct return. Its
             * completion will either open the gate or make this path retry
             * with a newer request. */
            return 0;
        }
    }

    *helper_attempted = 1;
    const int old_trunk_is_tuned = opts->trunk_is_tuned;
    const long old_p25_cc_freq = state->p25_cc_freq;
    const long old_trunk_cc_freq = state->trunk_cc_freq;
    no_carrier_sync_selected_control_channel(state, cc, 0, clear_generic_p25_alias);

    const uint64_t tune_generation = dsd_trunk_tuning_generation();
    uint64_t tune_request_id = 0U;
    const dsd_trunk_tune_result tune_result = no_carrier_return_to_cc_correlated(opts, state, &tune_request_id);
    s_no_carrier_generic_recovery_request_id = tune_request_id;
    s_no_carrier_generic_recovery_expected_generation = tune_request_id != 0U ? tune_generation + 1U : 0U;
    s_no_carrier_generic_recovery_state = state;
    s_no_carrier_generic_recovery_cc = cc;
    if (tune_result == DSD_TRUNK_TUNE_RESULT_PENDING) {
        opts->trunk_is_tuned = old_trunk_is_tuned;
        no_carrier_sync_helper_tune_cache(opts, state, cc);
        return 0;
    }
    if (!dsd_trunk_tune_result_is_ok(tune_result)) {
        if (tune_result != DSD_TRUNK_TUNE_RESULT_DEFERRED) {
            state->p25_cc_freq = old_p25_cc_freq;
            state->trunk_cc_freq = old_trunk_cc_freq;
        }
        return 0;
    }

    return no_carrier_accept_generic_gate_recovery(opts, state, cc, out_request_id);
}

static int
no_carrier_helper_result_is_deferred(int helper_attempted, dsd_trunk_tune_result helper_result) {
    return (helper_attempted && helper_result == DSD_TRUNK_TUNE_RESULT_DEFERRED) ? 1 : 0;
}

static int
no_carrier_apply_direct_cc_return(dsd_opts* opts, dsd_state* state, long cc, int helper_attempted) {
    if (legacy_rigctl_leg_present(opts)) {
        if (no_carrier_tune_rigctl_if_needed(opts, state, cc, 0) != DSD_TRUNK_TUNE_RESULT_OK) {
            return 0;
        }
        state->dmr_rest_channel = -1;
        return 1;
    }
    if (opts->audio_in_type == AUDIO_IN_RTL) {
        if (helper_attempted) {
            return 0;
        }
#ifdef USE_RADIO
        if (no_carrier_tune_rtl_if_needed(opts, state, (uint32_t)cc, NULL, 1) != DSD_TRUNK_TUNE_RESULT_OK) {
            return 0;
        }
        state->dmr_rest_channel = -1;
        return 1;
#else
        return 0;
#endif
    }
    state->dmr_rest_channel = -1;
    return 1;
}

static int
no_carrier_current_demod_rate(const dsd_opts* opts, const dsd_state* state) {
    int demod_rate = dsd_opts_current_input_timing_rate(opts);
#ifdef USE_RADIO
    if (opts && opts->audio_in_type == AUDIO_IN_RTL && state && state->rtl_ctx) {
        uint32_t rtl_rate = rtl_stream_output_rate(state->rtl_ctx);
        if (rtl_rate > 0) {
            demod_rate = (int)rtl_rate;
        }
    }
#else
    (void)state;
#endif
    return demod_rate;
}

static void
no_carrier_apply_p25_cc_symbolrate(const dsd_opts* opts, dsd_state* state) {
    const int is_tdma = dsd_trunk_tuning_p25_cc_lands_tdma(opts, state);
    if (!is_tdma && state->p25_cc_is_tdma != 0) {
        return; /* not learned yet, and the session could read either: it stays on what it ran */
    }
    const int sym_rate = is_tdma ? 6000 : 4800;
    const int sps = dsd_opts_compute_sps_rate(opts, sym_rate, no_carrier_current_demod_rate(opts, state));
    dsd_state_set_symbol_timing(state, sps, dsd_opts_symbol_center(sps), sym_rate);
    state->sps_hunt_idx = sym_rate == 6000 ? DSD_FRAME_SYNC_SPS_PROFILE_6000_4 : DSD_FRAME_SYNC_SPS_PROFILE_4800_4;
    state->sps_hunt_counter = 0;
    /* The demodulator with the timing: this return went past the trunk tune that sets it. */
    dsd_engine_land_direct_p25_cc(opts, state);
}

static int
no_carrier_tick_dmr_owner(dsd_opts* opts, dsd_state* state, int guard_held) {
    if (!dsd_trunk_dmr_recovery_allowed(opts, state)) {
        return 0;
    }
    if (!guard_held && !p25_sm_tick_guard_try_enter()) {
        return 1;
    }
    dmr_sm_ctx_t* ctx = dmr_sm_get_ctx();
    const int active = dmr_sm_get_state(ctx) == DMR_SM_TUNED || ctx->cc_tune_request_id != 0U;
    if (active) {
        /* The DMR owner applies its grant/voice deadlines and tracks the
         * accepted return; generic/P25 recovery must not race it. */
        dmr_sm_tick_ctx(ctx, opts, state);
    }
    if (!guard_held) {
        p25_sm_tick_guard_leave();
    }
    return active;
}

/* The TETRA state machine owns the return from the call it follows, from a return of its own in flight, and while it
   moves to or waits on the main carrier (ACQUIRING; tetra_sm_owns_return()): its tick times a grant out after
   TETRA_SM_GRANT_TIMEOUT_S without speech and a call after the hangtime that follows its last speech, and a move to the
   main carrier never falls back. The generic recovery below reads last_vc_sync_time against the hangtime
   alone, so it would take the receiver back from a grant still waiting for its first speech, or drop it where no
   control channel is known; while the machine owns the return the pass ticks it instead, as it ticks an active DMR
   state machine, under the tick guard the decode loop runs it under (dsd_engine_tetra_trunk_tick_locked()). */
static int
no_carrier_tick_tetra_owner(dsd_opts* opts, dsd_state* state, int guard_held) {
    if (opts->frame_tetra != 1 || dsd_trunk_scan_owns_tuner(opts, state) || opts->trunk_enable != 1
        || !tetra_sm_owns_return(state)) {
        return 0;
    }
    if (!guard_held && !p25_sm_tick_guard_try_enter()) {
        return 1;
    }
    dsd_engine_tetra_trunk_tick_locked(opts, state);
    if (!guard_held) {
        p25_sm_tick_guard_leave();
    }
    return 1;
}

/* The TETRA state machine's part in a no-carrier return. An accepted return moved the receiver to the control channel,
   which it reconciles to without tuning. Without one the voice state was cleared where the receiver is (the P25 helper
   failed, or there is no control channel to return to): a followed call is dropped there, without tuning either. A
   return that failed or was deferred never reaches here and keeps the call for the next pass. */
static void
no_carrier_hand_tetra_over(dsd_opts* opts, dsd_state* state, int accepted_cc_return) {
    if (accepted_cc_return) {
        if (tetra_sm_get_state(state) != TETRA_SM_IDLE) {
            tetra_sm_on_external_cc_return(opts, state);
        }
    } else if (tetra_sm_get_state(state) == TETRA_SM_TUNED) {
        tetra_sm_abandon_carrier(opts, state);
    }
}

static void
no_carrier_finish_cc_return(dsd_opts* opts, dsd_state* state, long cc, int accepted_cc_return,
                            int clear_failed_helper_state, int clear_unreturnable_voice_state, uint64_t request_id) {
    if (accepted_cc_return || clear_failed_helper_state || clear_unreturnable_voice_state) {
        // An accepted return actually retuned to the control channel, so any call still open ended
        // with that hop rather than with the fade that prompted it. The other two paths never
        // changed frequency -- the helper failed, or there was no control channel to return to --
        // so for them the carrier loss really is the end reason.
        no_carrier_clear_voice_tune_state(opts, state,
                                          accepted_cc_return ? DSD_CALL_END_EXPLICIT : DSD_CALL_END_SYNC_LOSS);
        if (accepted_cc_return && dsd_trunk_dmr_recovery_allowed(opts, state)) {
            dmr_sm_begin_cc_acquisition(dmr_sm_get_ctx(), opts, state, cc, request_id);
        }
        no_carrier_hand_tetra_over(opts, state, accepted_cc_return);
        if (accepted_cc_return) {
            /* The receiver left the voice channel: what it holds of it that no call owns closes too (issue #809 B4). */
            dsd_event_flush_orphan_recordings(opts, state);
        }
        (void)dsd_recent_activity_clear_all(state);
        state->is_con_plus = 0;
    }
}

/* The bookkeeping of a direct control-channel return the tuner accepted. */
static void
no_carrier_accept_direct_cc_return(dsd_opts* opts, dsd_state* state, long cc, int p25_return,
                                   int clear_generic_p25_alias, time_t now) {
    /* A retune like any through the trunk tuning hooks (dsd_engine_rxid_trunk_tune()): what the sync histories hold,
       the NXDN96 and M17 join hits and the frame sync's carried history among them, is the voice channel's. The raw
       rigctl or RTL tune carries no tag and moves no carrier count, and runs inside the frame sync's no-sync hooks, so
       this is what keeps the carried history from being matched on the control channel. */
    dsd_state_forget_sync_join_histories(state);
    no_carrier_sync_selected_control_channel(state, cc, p25_return, clear_generic_p25_alias);
    if (opts->use_rigctl == 1 || opts->audio_in_type == AUDIO_IN_RTL) {
        /* The tuner frequency the decoder reads, as a tune through the trunk tuning hooks records it: left on the voice
           channel, a control message decoded next would be attributed there. */
        opts->rtlsdr_center_freq = (uint32_t)cc;
    }
    state->edacs_tuned_lcn = -1;
    state->last_cc_sync_time = now;
    state->last_cc_sync_time_m = dsd_decode_now_mono_s();
    if (p25_return) {
        no_carrier_apply_p25_cc_symbolrate(opts, state);
    }
}

static void
no_carrier_return_to_control_channel_if_needed(dsd_opts* opts, dsd_state* state, time_t now, int guard_held) {
    if (no_carrier_tick_dmr_owner(opts, state, guard_held) || no_carrier_tick_tetra_owner(opts, state, guard_held)) {
        return;
    }
    if (!no_carrier_is_cc_return_due(opts, state, now)) {
        return;
    }

    long cc = no_carrier_select_control_channel(state);
    const int p25_return = no_carrier_is_p25_trunk_return(opts, state);
    const int clear_generic_p25_alias = no_carrier_should_clear_generic_p25_alias(state, cc, p25_return);
    uint64_t cc_return_request_id = 0U;
    int accepted_cc_return = 0;
    int clear_failed_helper_state = 0;
    int clear_unreturnable_voice_state = 0;
    if (cc != 0) {
        int p25_helper_attempted = 0;
        dsd_trunk_tune_result p25_helper_result = DSD_TRUNK_TUNE_RESULT_OK;
        int generic_helper_attempted = 0;
        const int helper_returned =
            no_carrier_try_helper_return_to_cc(opts, state, cc, p25_return, clear_generic_p25_alias,
                                               &p25_helper_attempted, &p25_helper_result, &cc_return_request_id);
        const int helper_deferred =
            !helper_returned && no_carrier_helper_result_is_deferred(p25_helper_attempted, p25_helper_result);
        if (helper_returned
            || (!helper_deferred
                && no_carrier_try_generic_gate_recovery(opts, state, cc, p25_return, clear_generic_p25_alias,
                                                        &generic_helper_attempted, &cc_return_request_id))) {
            accepted_cc_return = 1;
        } else if (helper_deferred) {
            /* Another P25 transition owns the guard; leave the staged
             * voice state intact so the main loop can retry safely. */
        } else if (!generic_helper_attempted
                   && no_carrier_apply_direct_cc_return(opts, state, cc, p25_helper_attempted)) {
            no_carrier_accept_direct_cc_return(opts, state, cc, p25_return, clear_generic_p25_alias, now);
            accepted_cc_return = 1;
        } else if (p25_helper_attempted
                   && !no_carrier_helper_result_is_deferred(p25_helper_attempted, p25_helper_result)) {
            clear_failed_helper_state = 1;
        }
    } else {
        clear_unreturnable_voice_state = 1;
    }

    no_carrier_finish_cc_return(opts, state, cc, accepted_cc_return, clear_failed_helper_state,
                                clear_unreturnable_voice_state, cc_return_request_id);
}

static void
no_carrier_reset_dibit_and_dmr_buffers(dsd_state* state) {
    state->dibit_buf_p = state->dibit_buf + 200;
    DSD_MEMSET(state->dibit_buf, 0, sizeof(int) * 200);
    state->dmr_payload_p = state->dmr_payload_buf + 200;
    DSD_MEMSET(state->dmr_payload_buf, 0, sizeof(int) * 200);
    DSD_MEMSET(state->dmr_stereo_payload, 1, sizeof(int) * 144);
    if (state->dmr_soft_buf) {
        state->dmr_soft_p = state->dmr_soft_buf + 200;
        DSD_MEMSET(state->dmr_soft_buf, 0, 200 * sizeof(dsd_dibit_soft_t));
    }
}

static void
no_carrier_close_mbe_outputs_if_needed(dsd_opts* opts, dsd_state* state) {
    if (opts->mbe_out_f != NULL) {
        closeMbeOutFile(opts, state);
    }
    if (opts->mbe_out_fR != NULL) {
        closeMbeOutFileR(opts, state);
    }
}

static void
no_carrier_reset_decode_state(dsd_state* state, int preserve_scan_state) {
    state->jitter = -1;
    state->lastsynctype = DSD_SYNC_NONE;
    state->carrier = 0;
    state->max = 15000;
    state->min = -15000;
    state->center = 0;
    state->rtl_fsk_sps_num = 0;
    state->rtl_fsk_sps_den = 0;
    state->rtl_fsk_sps_accum = 0;
    state->m17_polarity = 0;
    /* The candidate and the evidence are both per-transmission: the next carrier proves itself
     * again (issue #399). */
    state->m17_pre_run = 0;
    state->m17_pre_candidate = 0;
    state->m17_pre_candidate_ttl = 0;
    dsd_sync_hit_history_clear(&state->m17_join_hits);
    dsd_nxdn96_sync_clear(&state->nxdn96_sync);
    m17_confirm_reset(state);
    /* Same rule for ProVoice: a frame proves nothing on its own, so the streak that does
     * cannot span the dead channel that brought us here (issue #421). */
    provoice_confirm_reset(state);
    /* And for X2-TDMA, whose voice plays once a superframe of the transmission proved itself. */
    state->x2tdma_corroborated = 0U;
    /* And for TETRA: the CRC evidence for the carrier, the partial TM-SDUs, the TDMA clock (which counts symbols the
     * dead channel did not send) and the speech in progress. */
    tetra_forget_carrier(state);
    /* And for what a decoded P25p1 NID vouches for: the benefit of the doubt it lends the
     * failures around it is evidence about a live transmission, so it cannot outlast the
     * carrier that produced it (issue #400). p25_p1_validated_rf_mod is deliberately not
     * cleared here -- what the signal is outlives the transmission, what it is doing does
     * not. */
    state->p25_p1_nid_evidence = 0;
    state->p25_p1_nid_evidence_symbolcnt = 0;
    /* Nor do the P25 sync anchors: the next data unit's or window's sync is matched exactly. */
    dsd_state_forget_p25p1_sync_anchor(state);
    dsd_state_forget_p25p2_sync_anchor(state);
    /* Nor the proof that the carrier was P25: the CQPSK timing loop keeps its acquisition gains until the next carrier
       proves itself. */
    dsd_rtl_stream_metrics_hook_forget_p25_proof();
    state->err_str[0] = '\0';
    state->err_strR[0] = '\0';
    set_spaces(state->fsubtype, 14);
    set_spaces(state->ftype, 13);
    state->errs = 0;
    state->errs2 = 0;
    /* Trunk scan keeps the carrier's acquisition hints in each target's snapshot (the DMR confidence lock), but no
       published code outlives the transmission that proved it (issue #637): the next transmission proves its own
       before an access filter admits it or a service name labels it. */
    if (!preserve_scan_state) {
        dsd_engine_forget_carrier_codes(state);
    } else {
        dsd_engine_forget_carrier_code_values(state);
    }
}

void
dsd_engine_forget_carrier_codes(dsd_state* state) {
    if (!state) {
        return;
    }
    dmr_confidence_reset(state);
    dsd_engine_forget_carrier_code_values(state);
}

void
dsd_engine_forget_carrier_code_values(dsd_state* state) {
    if (!state) {
        return;
    }
    /* The colour code is read as this carrier's (issue #575), so it goes back to "not decoded" (16, as initState()
     * leaves it) with the lock. Only the gate's lock writes it again, and an MS data burst is dispatched before the
     * gate locks, so until then the previous carrier's code would label what the new carrier sends. Here rather than in
     * dmr_confidence_reset(), whose BS burst-error callers stay on the same carrier. */
    state->dmr_color_code = 16U;
    /* So is the slot the single-slot DMR decoder proved (issue #637): the next carrier proves its own. */
    state->dmr_mono_rx_slot = DSD_DMR_MONO_RX_NONE;
    state->dmr_mono_rx_candidate = DSD_DMR_MONO_RX_NONE;
    /* The NXDN RAN likewise ((unsigned)-1, as initState() leaves it; RAN 0 is a legal code), with its stand-in mark. The
     * SACCH writes it only once the transmission is confirmed, and confirmation restarts at a no-carrier pass, so a call
     * opening on its FACCH1 VCALL would otherwise read the previous transmission's RAN. On a control channel the
     * CRC-gated CAC sets it again at once. */
    state->nxdn_last_ran = (unsigned int)-1;
    state->nxdn_last_ran_stand_in = 0U;
    /* The dPMR colour code, which only the confirmed path publishes; the no-carrier pass also resets it with the
     * confirmation evidence (no_carrier_reset_call_strings_and_dpmr()). */
    state->dpmr_color_code = -1;
    /* The Phase 1 NAC: a NID whose BCH-decoded NAC is 000 or FFF, which dsd-neo refuses (a dead or stuck input decodes
     * as either), leaves it as it was while the frame still dispatches, so a Phase 1 call on the next carrier would
     * read this one's. The no-carrier pass resets it as well (no_carrier_reset_voice_and_audio_metrics()). */
    state->nac = 0;
    /* So is the NAC of the last Phase 1 frame (issue #804): a network status on the next carrier is never paired with
     * it. */
    state->p25_frame_nac_valid = 0U;
    /* And the NAC this carrier's NIDs established, with a NAC change held for corroboration: the next carrier's first
     * NID names its own at once. */
    dsd_state_forget_p25p1_carrier_nac(state);
    /* The Phase 2 proofs are the carrier's too: the next carrier's bursts, or a network status broadcast, prove the seed
     * and a NAC again. p2_cc itself is the descrambling key and stays. */
    dsd_state_forget_p2_proof(state);
}

static void
no_carrier_reset_non_trunk_fields_if_needed(const dsd_opts* opts, dsd_state* state) {
    if (opts->trunk_enable != 0) {
        return;
    }
    state->p25_vc_freq[0] = 0;
    state->p25_vc_freq[1] = 0;
    DSD_MEMSET(state->p25_conventional_grant_freq, 0, sizeof(state->p25_conventional_grant_freq));
    DSD_MEMSET(state->p25_conventional_grant_target, 0, sizeof(state->p25_conventional_grant_target));
    state->dmr_rest_channel = -1;
    state->nxdn_location_site_code = 0;
    state->nxdn_location_sys_code = 0;
    set_spaces(state->nxdn_location_category, 1);
    state->nxdn_idas_system_id = 0;
    state->nxdn_idas_site_code = 0;
    // The channel access parameters were the site's, and so are the channel map rows DFA computed from them.
    dsd_nxdn_ca_reset(state);
    state->dmr_branding_sub[0] = '\0';
    state->dmr_branding[0] = '\0';
    state->dmr_site_parms[0] = '\0';
}

void
dsd_engine_forget_untrunked_carrier_state(const dsd_opts* opts, dsd_state* state) {
    if (!opts || !state || opts->trunk_enable != 0) {
        return;
    }
    no_carrier_reset_non_trunk_fields_if_needed(opts, state);
    /* With trunking off only a DMR grant writes these, naming a channel the carrier that announced it carries. */
    state->trunk_vc_freq[0] = 0;
    state->trunk_vc_freq[1] = 0;
}

static void
no_carrier_reset_last_call_display(dsd_state* state) {
    UNUSED(state);
}

static void
no_carrier_reset_voice_and_audio_metrics(dsd_state* state) {
    state->lastp25type = 0;
    state->repeat = 0;
    state->nac = 0;
    state->numtdulc = 0;
    state->slot1light[0] = '\0';
    state->slot2light[0] = '\0';
    state->firstframe = 0;
    set_underscores(state->algid, 8);
    set_underscores(state->keyid, 16);
    dsd_mbe_restart_slot_speech(state, 0);
    dsd_mbe_restart_slot_speech(state, 1);
}

/* The DMR slots' superframe chains, late-entry assemblies, checked identifiers and polarity evidence (issue #729) are
   the carrier's: the next one's calls key and prove their own. */
static void
forget_dmr_voice_crypto_continuity(dsd_state* state) {
    for (int slot = 0; slot < 2; slot++) {
        state->dmr_vc_ref_state[slot] = 0U;
        state->dmr_vc_ref_clock[slot] = 0U;
        state->dmr_vc_ref_epoch[slot] = 0U;
        state->dmr_vc_ref_carrier[slot] = 0U;
        state->dmr_vc_untrusted[slot] = 0U;
        state->dmr_voice_ks_pos[slot] = 0;
        state->dmr_ks_key_tag[slot] = 0U;
        state->dmr_ks_tag_burst[slot] = 0U;
        state->dmr_vc6_seed[slot] = 0ULL;
        state->dmr_vc6_seed_valid[slot] = 0U;
        state->dmr_le_frag_mask[slot] = 0U;
        state->dmr_le_candidate_valid[slot] = 0U;
        state->dmr_le_candidate_mi[slot] = 0ULL;
        state->dmr_crypto_pi_verified[slot] = 0U;
    }
    state->dmr_inverted_voice_evidence = 0U;
    state->dmr_voice_sync_run = 0U;
    state->dmr_voice_sync_clock = 0U;
    state->dmr_voice_sync_epoch = 0U;
}

static void
no_carrier_reset_payload_and_keystream_state(dsd_state* state) {
    state->dmr_ms_mode = 0;
    // The DMR heal stash mirrors the payload crypto being cleared below; a stash that outlived
    // this reset could only ever be misapplied to whatever decodes next. The live service options
    // and the classification they establish describe the carrier that just went away; a stale
    // privacy bit would mute the opening bursts of whatever decodes next until its first LC
    // arrives. Nor does a slot's next call key from the talkgroups of the calls on it.
    dmr_forget_call_privacy(state);
    state->payload_mi = 0;
    state->payload_miR = 0;
    state->payload_mfid = 0;
    state->payload_mfidR = 0;
    state->payload_algid = 0;
    state->payload_algidR = 0;
    state->payload_keyid = 0;
    state->payload_keyidR = 0;
    state->HYTL = 0;
    state->HYTR = 0;
    state->DMRvcL = 0;
    state->DMRvcR = 0;
    state->dropL = 256;
    state->dropR = 256;
    state->payload_miN = 0;
    state->nxdn_payload_mi = 0;
    state->nxdn_iv_on_air = 0U;
    forget_dmr_voice_crypto_continuity(state);
    state->p25vc = 0;
    state->payload_miP = 0;
    DSD_MEMSET(state->ks_octetL, 0, sizeof(state->ks_octetL));
    DSD_MEMSET(state->ks_octetR, 0, sizeof(state->ks_octetR));
    DSD_MEMSET(state->ks_bitstreamL, 0, sizeof(state->ks_bitstreamL));
    DSD_MEMSET(state->ks_bitstreamR, 0, sizeof(state->ks_bitstreamR));
    state->octet_counter = 0;
    state->bit_counterL = 0;
    state->bit_counterR = 0;
    state->xl_is_hdu = 0;
    dsd_nxdn_session_wipe(state);
}

static void
no_carrier_reset_p25_crypto_state(dsd_state* state) {
    p25_crypto_reset_slot(state, 0);
    p25_crypto_reset_slot(state, 1);
}

static void
no_carrier_reset_dmr_data_blocks(dsd_state* state) {
    state->dmr_lrrp_source[0] = 0;
    state->dmr_lrrp_source[1] = 0;
    state->dmr_lrrp_target[0] = 0;
    state->dmr_lrrp_target[1] = 0;
    // Qualifies dmr_lrrp_target, so it clears with it. nxdn_element.c writes dmr_lrrp_target[0]
    // without touching this flag, so "a zero target short-circuits the lookup" is not a safe
    // substitute for clearing it here.
    state->dmr_data_target_is_group[0] = 0;
    state->dmr_data_target_is_group[1] = 0;
    state->dmr_data_checked_group[0] = 0;
    state->dmr_data_checked_group[1] = 0;
    state->data_header_blocks[0] = 1;
    state->data_header_blocks[1] = 1;
    state->data_header_padding[0] = 0;
    state->data_header_padding[1] = 0;
    state->data_header_format[0] = 7;
    state->data_header_format[1] = 7;
    state->data_header_sap[0] = 0;
    state->data_header_sap[1] = 0;
    state->data_block_counter[0] = 1;
    state->data_block_counter[1] = 1;
    state->data_p_head[0] = 0;
    state->data_p_head[1] = 0;
    state->data_header_dd_format[0] = 0;
    state->data_header_dd_format[1] = 0;
    state->data_header_bit_padding[0] = 0;
    state->data_header_bit_padding[1] = 0;
    state->data_block_poc[0] = 0;
    state->data_block_poc[1] = 0;
    state->data_byte_ctr[0] = 0;
    state->data_byte_ctr[1] = 0;
    state->data_ks_start[0] = 0;
    state->data_ks_start[1] = 0;
    state->dmr_encL = 0;
    state->dmr_encR = 0;
    state->mbe_slot_muted[0] = 0;
    state->mbe_slot_muted[1] = 0;
    state->dmrburstL = 17;
    state->dmrburstR = 17;
    for (short i = 0; i < 4; i++) {
        state->ess_b[0][i] = 0;
        state->ess_b[1][i] = 0;
    }
    state->fourv_counter[0] = 0;
    state->fourv_counter[1] = 0;
}

static void
no_carrier_reset_nxdn_alias_state(dsd_state* state) {
    /* Evidence is per-transmission: the next carrier proves itself again (issue #398). */
    nxdn_confirm_reset(state);
    state->nxdn_part_of_frame = 0;
    state->nxdn_ran = 0;
    state->nxdn_sf = 0;
    DSD_MEMSET(state->nxdn_sacch_frame_segcrc, 1, sizeof(state->nxdn_sacch_frame_segcrc));
    state->nxdn_sacch_non_superframe = 1;
    DSD_MEMSET(state->nxdn_sacch_frame_segment, 1, sizeof(state->nxdn_sacch_frame_segment));
    DSD_MEMSET(&state->nxdn_alias_prop, 0, sizeof(state->nxdn_alias_prop));
    state->nxdn_alias_arib_total_segments = 0;
    state->nxdn_alias_arib_seen_mask = 0;
    DSD_MEMSET(state->nxdn_alias_arib_segments, 0, sizeof(state->nxdn_alias_arib_segments));
}

static void
no_carrier_unload_keys_if_needed(dsd_state* state) {
    if (state->keyloader != 1) {
        return;
    }
    dsd_dmr_tg_autoload_hand_back(state);
    state->R = 0;
    state->RR = 0;
    state->K = 0;
    state->scalar_key_present[0] = state->scalar_key_present[1] = 0;
    state->basic_key_present = 0;
    state->K1 = 0;
    state->K2 = 0;
    state->K3 = 0;
    state->K4 = 0;
    state->hytera_key_segments = 0U;
    DSD_MEMSET(state->A1, 0, sizeof(state->A1));
    DSD_MEMSET(state->A2, 0, sizeof(state->A2));
    DSD_MEMSET(state->A3, 0, sizeof(state->A3));
    DSD_MEMSET(state->A4, 0, sizeof(state->A4));
    DSD_MEMSET(state->aes_key_loaded, 0, sizeof(state->aes_key_loaded));
    DSD_MEMSET(state->aes_key_segments, 0, sizeof(state->aes_key_segments));
    DSD_SECURE_ZERO(state->aes_key, sizeof(state->aes_key));
    state->H = 0;
}

static void
no_carrier_reset_dmr_misc_state(dsd_state* state) {
    state->nxdn_cipher_type = 0;
    nxdn_cipher_class_reset(state);
    DSD_MEMSET(state->dmr_cach_fragment, 1, sizeof(state->dmr_cach_fragment));
    state->dmr_cach_counter = 0;
    DSD_MEMSET(state->dmr_pdu_sf, 0, sizeof(state->dmr_pdu_sf));
    DSD_MEMSET(state->p25_mac_frag, 0, sizeof(state->p25_mac_frag));
    DSD_MEMSET(state->p25_apx_alias_rx, 0, sizeof(state->p25_apx_alias_rx));
    /* A call taken up again after the loss keeps its talker's confirmed alias. */
    dsd_p25_l3h_alias_break(state, 0U);
    dsd_p25_l3h_alias_break(state, 1U);
    DSD_MEMSET(state->data_header_valid, 0, sizeof(state->data_header_valid));
    DSD_MEMSET(state->data_header_crc_invalid, 0, sizeof(state->data_header_crc_invalid));
    DSD_MEMSET(state->dmr_mnis_header_seq, 0, sizeof(state->dmr_mnis_header_seq));
    /* An MBC is consecutive bursts on one carrier: a sync loss ends the one being assembled, as dmr_reset_blocks()
       does. */
    DSD_MEMSET(state->dmr_mbc_armed, 0, sizeof(state->dmr_mbc_armed));
    /* Nor does a run of bursts go on across it (src/protocol/dmr/dmr_slot_run.h). */
    state->dmr_slot_run_len = 0U;
    DSD_MEMSET(state->cap_plus_csbk_bits, 0, sizeof(state->cap_plus_csbk_bits));
    DSD_MEMSET(state->cap_plus_block_num, 0, sizeof(state->cap_plus_block_num));
    DSD_MEMSET(state->cap_plus_csbk_crc_invalid, 0, sizeof(state->cap_plus_csbk_crc_invalid));
    DSD_MEMSET(state->data_block_crc_valid, 0, sizeof(state->data_block_crc_valid));
    DSD_MEMSET(state->dmr_embedded_signalling, 0, sizeof(state->dmr_embedded_signalling));
    DSD_MEMSET(state->late_entry_mi_fragment, 0, sizeof(state->late_entry_mi_fragment));
    DSD_MEMSET(state->dmr_alias_format, 0, sizeof(state->dmr_alias_format));
    DSD_MEMSET(state->dmr_alias_block_len, 0, sizeof(state->dmr_alias_block_len));
    DSD_MEMSET(state->dmr_alias_char_size, 0, sizeof(state->dmr_alias_char_size));
    DSD_MEMSET(state->dmr_alias_block_segment, 0, sizeof(state->dmr_alias_block_segment));
    DSD_MEMSET(state->dmr_embedded_gps, 0, sizeof(state->dmr_embedded_gps));
    DSD_MEMSET(state->p25_live_position, 0, sizeof(state->p25_live_position));
    DSD_MEMSET(state->dmr_lrrp_gps, 0, sizeof(state->dmr_lrrp_gps));
    DSD_MEMSET(state->generic_talker_alias, 0, sizeof(state->generic_talker_alias));
}

static void
no_carrier_reset_p25_metrics(dsd_state* state) {
    state->p25_p1_fec_ok = 0;
    state->p25_p1_fec_err = 0;
    state->p25_p1_voice_fec_ok = 0;
    state->p25_p1_voice_fec_err = 0;
    state->p25_p2_rs_facch_ok = 0;
    state->p25_p2_rs_facch_err = 0;
    state->p25_p2_rs_facch_corr = 0;
    state->p25_p2_rs_sacch_ok = 0;
    state->p25_p2_rs_sacch_err = 0;
    state->p25_p2_rs_sacch_corr = 0;
    state->p25_p2_rs_ess_ok = 0;
    state->p25_p2_rs_ess_err = 0;
    state->p25_p2_rs_ess_corr = 0;
}

static void
no_carrier_reset_p25_cc_cache(dsd_state* state) {
    dsd_trunk_cc_candidates* cc_candidates = dsd_trunk_cc_candidates_get(state);
    if (cc_candidates) {
        cc_candidates->count = 0;
        cc_candidates->idx = 0;
    }
    state->p25_cc_cache_loaded = 0;
}

static void
no_carrier_reset_p25_metrics_and_cache(dsd_state* state) {
    no_carrier_reset_p25_metrics(state);
    no_carrier_reset_p25_cc_cache(state);
}

/* A typed -Y row's tune that a resume still waits on is the scan's, though the scan is not published as running until
   it lands (issue #671): its failure is the resume's to settle. A paused trunk scan owns no tune: a park it let go of
   that then fails is retired here, so it cannot withhold the manual session's frames. */
static int
engine_trunk_tuning_owner_active(const dsd_opts* opts, const dsd_state* state) {
    return opts
           && (opts->trunk_enable == 1 || dsd_trunk_scan_owns_tuner(opts, state)
               || dsd_engine_signal_search_active(state)
               || (dsd_channel_scan_owns_tuner(opts, state) && dsd_channel_modes_present(state)));
}

/* A failed asynchronous RTL retune left the radio on the frequency the stream last applied, while the decoder's tuner
   frequency still names the target staged when the retune was issued: make them agree. */
static void
engine_reconcile_failed_tune(dsd_opts* opts, const dsd_state* state) {
#ifdef USE_RADIO
    uint32_t applied_hz = 0U;
    if (opts->audio_in_type == AUDIO_IN_RTL && state->rtl_ctx && rtl_stream_get_last_applied_freq(&applied_hz) == 0
        && applied_hz != 0U) {
        opts->rtlsdr_center_freq = applied_hz;
    }
#else
    UNUSED(opts);
    UNUSED(state);
#endif
}

void
dsd_engine_retire_inactive_tune_failures(dsd_opts* opts, const dsd_state* state) {
    if (!opts || !state || engine_trunk_tuning_owner_active(opts, state)) {
        return;
    }
    const uint64_t newest = dsd_trunk_tuning_pending_request();
    if (newest == 0U) {
        return;
    }
    if (dsd_trunk_tuning_request_status(newest, NULL) == DSD_TRUNK_TUNE_RESULT_PENDING) {
        /* Still in flight, it decides where the radio goes: only older failures go now. One that fails after this
           read is reconciled on a later pass before it is retired. */
        dsd_trunk_tuning_retire_failed_requests_through(newest - 1U);
        return;
    }
    engine_reconcile_failed_tune(opts, state);
    dsd_trunk_tuning_retire_failed_requests_through(newest);
}

static void
no_carrier_clear_stale_follow_state_if_needed(dsd_opts* opts, dsd_state* state, time_t now) {
    const int trunking_enabled = (opts->trunk_enable == 1) ? 1 : 0;
    const int voice_tuned = (opts->trunk_is_tuned == 1) ? 1 : 0;
    const int vc_recent = (state->last_vc_sync_time != 0 && (now - state->last_vc_sync_time) <= 10) ? 1 : 0;
    const int retryable_cc_return = no_carrier_has_selectable_control_channel(state);
    const int preserve_voice_state = (trunking_enabled && voice_tuned && (vc_recent || retryable_cc_return)) ? 1 : 0;

    if (now - state->last_cc_sync_time > 10 && !preserve_voice_state) {
        state->dmr_rest_channel = -1;
        state->p25_vc_freq[0] = 0;
        state->p25_vc_freq[1] = 0;
        state->trunk_vc_freq[0] = 0;
        state->trunk_vc_freq[1] = 0;
        state->dmr_mfid = -1;
        state->dmr_branding_sub[0] = '\0';
        state->dmr_branding[0] = '\0';
        state->dmr_site_parms[0] = '\0';
        opts->trunk_is_tuned = 0;
        (void)dsd_recent_activity_clear_all(state);
    }
}

static void
no_carrier_reset_call_strings_and_dpmr(dsd_opts* opts, dsd_state* state) {
    opts->dPMR_next_part_of_superframe = 0;
    DSD_MEMSET(state->dPMRVoiceFS2Frame.Version, 0, sizeof(state->dPMRVoiceFS2Frame.Version));
    DSD_MEMSET(state->dPMRVoiceFS2Frame.Scrambled, 0, sizeof(state->dPMRVoiceFS2Frame.Scrambled));
    /* Evidence is per-transmission: the next carrier proves itself again (issue #407). */
    dpmr_confirm_reset(state);
    state->dpmr_cch_evidence = 0;
    state->dpmr_cch_evidence_symbolcnt = 0;
    /* And so is the colour code it published, read as this carrier's (issue #575): -1, as initState() leaves it,
     * until the next confirmed transmission decodes one. */
    state->dpmr_color_code = -1;
}

static void
no_carrier_reset_ysf_and_dstar_strings(dsd_state* state) {
    set_spaces(state->ysf_rm1, 5);
    set_spaces(state->ysf_rm2, 5);
    set_spaces(state->ysf_rm3, 5);
    set_spaces(state->ysf_rm4, 5);
    DSD_MEMSET(state->ysf_txt, 0, sizeof(state->ysf_txt));
    state->ysf_dt = 9;
    state->ysf_fi = 9;
    state->ysf_cm = 9;
    state->ysf_fich_confirmed = 0;

    set_spaces(state->dstar_txt, 8);
    set_spaces(state->dstar_gps, 8);
    /* Evidence is per-transmission: the next carrier proves itself again (issue #421). */
    dstar_confirm_reset(state);
}

// `retuned` says whether this noCarrier() pass moved the receiver before reaching here. A call still
// open across a frequency change did not fade -- it was left behind, and nothing decoded on the new
// frequency is the same transmission. Reporting that as sync loss would let the next call to appear,
// within the reacquisition window and on a different channel, be folded into its history row.
static void
no_carrier_finalize_canonical_calls(dsd_opts* opts, dsd_state* state, int retuned) {
    if (retuned) {
        dsd_engine_analog_call_end(opts, state);
    } else {
        dsd_engine_analog_call_tick(opts, state);
    }
    const dsd_call_end_reason reason = retuned ? DSD_CALL_END_EXPLICIT : DSD_CALL_END_SYNC_LOSS;
    for (int slot = 0; slot < DSD_CALL_STATE_SLOT_COUNT; slot++) {
        const uint8_t call_slot = (uint8_t)slot;
        if (slot == 0 && dsd_engine_analog_call_active(state)) {
            continue;
        }
        if (dsd_call_state_end_ex(state, call_slot, 0.0, reason) > 0) {
            dsd_event_sync_slot(opts, state, call_slot);
        }
    }
    /* NXDN keeps its held call through the followed route's gaps from the bound call's end: tell it the end now, before
       a call within the hangtime replaces the ended one (a sync loss sends no TX_REL). */
    nxdn_held_call_note_call_end(opts, state);
}

/* Relabel the active call on @p slot under the receive policy now in force. Returns 1 when that policy rejects it. */
static int
receive_boundary_rejects_call(const dsd_opts* opts, dsd_state* state, uint8_t slot) {
    dsd_call_snapshot call;
    if (dsd_call_state_get(state, slot, &call) <= 0 || call.phase != DSD_CALL_PHASE_ACTIVE) {
        return 0;
    }
    dsd_call_state_refresh_receive(opts, state, slot);
    return dsd_call_state_get(state, slot, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE
           && call.receive_verdict == DSD_RECEIVE_REJECTED;
}

/* End @p slot's call the receive policy rejects, with its MBE capture only: the other slot's admitted call keeps
   recording into its own. */
static void
receive_boundary_end_call(dsd_opts* opts, dsd_state* state, uint8_t slot) {
    if (slot == 0U && dsd_engine_analog_call_active(state)) {
        dsd_engine_analog_call_end(opts, state);
    } else {
        (void)dsd_call_state_end_ex(state, slot, 0.0, DSD_CALL_END_EXPLICIT);
    }
    if (slot == 0U && opts->mbe_out_f != NULL) {
        closeMbeOutFile(opts, state);
    } else if (slot == 1U && opts->mbe_out_fR != NULL) {
        closeMbeOutFileR(opts, state);
    }
}

void
dsd_engine_receive_policy_boundary(dsd_opts* opts, dsd_state* state, int filters_were_enabled) {
    if (!opts || !state) {
        return;
    }
    /* A carrier marked tuned without a voice-channel tune (dsd_engine_update_vc_tune_state() forgets the control
       channel's codes) may hold codes that prove nothing about it, so once a filter is on it proves its own. */
    if (!filters_were_enabled && dsd_receive_filters_enabled(opts) && opts->trunk_is_tuned == 1
        && state->receive_codes_fresh_freq == 0) {
        dsd_engine_forget_carrier_codes(state);
    }
    /* The Phase 2 playout's queued frames play under the verdicts the new policy gives their calls. */
    dsd_p25p2_playout_note_policy(opts, state);
    /* Only a call the new policy rejects ends; one it still admits, or is checking, carries on under its new label, so
       an edit (a name above all) never silences admitted reception. */
    for (int slot = 0; slot < DSD_CALL_STATE_SLOT_COUNT; slot++) {
        if (receive_boundary_rejects_call(opts, state, (uint8_t)slot)) {
            /* Its queued Phase 2 frames, which the new verdict mutes, go with it; the other slot's admitted stream keeps
               its queue and its 4V/2V pairing, which draining both would break. */
            dsd_p25p2_playout_reset(state, slot);
            receive_boundary_end_call(opts, state, (uint8_t)slot);
        }
        dsd_event_sync_slot(opts, state, (uint8_t)slot);
    }
}

/* The acquisition window a trunk voice channel's checking traffic gets where no trunk state machine bounds it (issue
   #637): the DMR state machine's default grant timeout. */
#define DSD_ENGINE_RECEIVE_ACQUIRE_S 4.0

/* Whether admitted traffic was heard on the followed voice channel within the hangtime: followed DMR data, which
   stamps only the monotonic activity (handle_data_sync()), or a call still observed (issue #637). */
static int
receive_admitted_still_heard(const dsd_opts* opts, const dsd_state* state, double now_m) {
    const double hangtime_s = (double)opts->trunk_hangtime;
    return (state->last_vc_sync_time_m > 0.0 && now_m - state->last_vc_sync_time_m <= hangtime_s)
           || dsd_call_state_admitted_call_active(opts, state, now_m, hangtime_s);
}

/* Whether a followed NXDN voice channel is held only by another channel's control traffic (discussion #748): a site's
   voice channel can be another site's control channel, which keeps NXDN sync on it once the call's end was missed, so
   noCarrier() never runs. Another channel's control frame heard there since the call's last voice, and nothing of the
   call within the hangtime, lets it go. A call on this site's own composite control channel is never another channel's
   (dsd_nxdn_control_heard_is_foreign()). The marker is read first: without it this costs one load. */
static int
nxdn_foreign_control_release_due(const dsd_opts* opts, const dsd_state* state) {
    const double foreign_m = dsd_nxdn_foreign_control_last_m(state);
    if (foreign_m <= 0.0 || foreign_m <= state->last_vc_sync_time_m) {
        return 0;
    }
    const int protocol = state->synctype != DSD_SYNC_NONE ? state->synctype : state->lastsynctype;
    if (!DSD_SYNC_IS_NXDN(protocol) || !dsd_nxdn_control_heard_is_foreign(opts, state)) {
        return 0;
    }
    return no_carrier_is_cc_return_due(opts, state, dsd_decode_time())
           && !receive_admitted_still_heard(opts, state, dsd_decode_now_mono_s());
}

int
dsd_engine_trunk_receive_release_due(const dsd_opts* opts, const dsd_state* state) {
    if (!opts || !state || opts->trunk_enable != 1 || opts->trunk_is_tuned != 1) {
        return 0;
    }
    if (nxdn_foreign_control_release_due(opts, state)) {
        return 1;
    }
    if (!dsd_receive_filters_enabled(opts)) {
        return 0;
    }
    /* Only admitted voice stamps the voice channel's activity (the DMR and NXDN voice paths), with the deadline
       no_carrier_is_cc_return_due() applies once sync is gone. Admitted traffic still heard within the hangtime keeps
       the channel: a call in progress (a data call, which stamps no wall-clock activity), or followed DMR data, which
       stamps only the monotonic one (handle_data_sync()). */
    const double now_m = dsd_decode_now_mono_s();
    if (!no_carrier_is_cc_return_due(opts, state, dsd_decode_time())
        || receive_admitted_still_heard(opts, state, now_m)) {
        return 0;
    }
    /* Only traffic the policy rejects is let go here at once. Traffic it is still checking is the P25 and DMR trunk
       state machines' to release, once their acquisition window closes (dmr_sm_receive_check(), the P25 receive
       check): the hangtime would cut that window short. Other trunked protocols (NXDN) have no such window, so their
       checking traffic gets one here, timed from the tune. Traffic the policy admits, or one no filter judges, holds the
       channel as without a filter, data that opens no call (an NXDN SDCALL) included. */
    const int protocol = state->synctype != DSD_SYNC_NONE ? state->synctype : state->lastsynctype;
    int rejected = 0;
    int checking = 0;
    for (int slot = 0; slot < 2; slot++) {
        const dsd_receive_verdict verdict = dsd_receive_status(opts, state, protocol, slot);
        checking |= verdict == DSD_RECEIVE_CHECKING;
        rejected |= verdict == DSD_RECEIVE_REJECTED;
    }
    if (!checking) {
        return rejected;
    }
    if (DSD_SYNC_IS_P25(protocol) || DSD_SYNC_IS_DMR(protocol)) {
        return 0;
    }
    const double tuned_m = state->p25_last_vc_tune_time_m;
    return tuned_m > 0.0 && now_m - tuned_m >= DSD_ENGINE_RECEIVE_ACQUIRE_S;
}

/* Whether a boundary of @p kind can run while the P25 or DMR state machine ticks, so that it must hold the P25 SM tick
   guard: a tune, a source change, an input switch or a stream gap, which a trunking session can meet. A scan step runs
   under conventional scanning and a replay retune with trunking off, where neither recovery tick runs
   (dsd_trunk_p25_recovery_allowed(), dsd_trunk_dmr_recovery_allowed()), no state machine follows a voice channel, and
   the caller's hold is not known (a replay retune runs inside a sample read, possibly under processFrame()'s). */
static int
carrier_boundary_takes_guard(dsd_carrier_boundary_kind kind) {
    return kind == DSD_CARRIER_BOUNDARY_TUNE || kind == DSD_CARRIER_BOUNDARY_SOURCE
           || kind == DSD_CARRIER_BOUNDARY_INPUT_SWITCH || kind == DSD_CARRIER_BOUNDARY_STREAM_GAP;
}

/* Why a boundary of @p kind moves the receiver, for the tuning generation (issue #903, dsd_state_note_tuning_move()):
   fail-closed, every kind is a move off the session's tuning but the ones that stay on its system. A stream gap is on
   the same carrier (d); a scan step is one of the session's own scan list (c); an operator's tune, or any tune while the
   operator holds the tuner, is marked by operator_tuned (f); an input put back on its own endpoint is restored (e). */
static dsd_tuning_move
carrier_boundary_tuning_move(const dsd_state* state, dsd_carrier_boundary_kind kind) {
    switch (kind) {
        case DSD_CARRIER_BOUNDARY_STREAM_GAP: return DSD_TUNING_MOVE_STREAM_GAP;
        case DSD_CARRIER_BOUNDARY_SCAN_STEP: return DSD_TUNING_MOVE_OWN_SCAN_STEP;
        case DSD_CARRIER_BOUNDARY_OPERATOR_TUNE: return DSD_TUNING_MOVE_OPERATOR;
        case DSD_CARRIER_BOUNDARY_TUNE:
            return state->operator_tuned != 0U ? DSD_TUNING_MOVE_OPERATOR : DSD_TUNING_MOVE_OTHER;
        case DSD_CARRIER_BOUNDARY_INPUT_SWITCH:
            return state->input_boundary == DSD_INPUT_BOUNDARY_RESTORED ? DSD_TUNING_MOVE_RESTORED
                                                                        : DSD_TUNING_MOVE_OTHER;
        case DSD_CARRIER_BOUNDARY_SOURCE:
        case DSD_CARRIER_BOUNDARY_REPLAY_RETUNE:
        default: return DSD_TUNING_MOVE_OTHER;
    }
}

/* Step 1 of the carrier boundary: the voice channel a trunking state machine followed, if one is held, is released while
   its calls are still active (dsd_engine_carrier_boundary()). The state machine comes to rest on its control channel
   without tuning, as trunk scan hands a carrier back (trunk_scan_release_active_carrier()); the P25 release flushes
   the partial Phase 2 superframe, which the 8 kHz int16 mixer plays only for an active call on a talkgroup the hold or
   policy allows. The shared release then drops trunk_is_tuned and the voice channel frequencies, so
   dsd_opts_trunk_vc_followed() stamps no frequency of the assignment left behind. The caller holds the P25 SM tick
   guard whenever a state machine can be ticking (carrier_boundary_takes_guard()), so the inspection below and the
   teardown run inside the same hold as the watchdog's writes.

   The TETRA state machine is let go of whenever it owns the return (tetra_sm_owns_return()), not only while TUNED: a
   return of its own in flight left it resting on the control channel with trunk_is_tuned already released, yet a
   failure of that request would put the call it left back, with its voice channel, onto the operator's carrier, and
   its hangtime would then return to the old control channel. */
static void
carrier_boundary_release_followed(dsd_opts* opts, dsd_state* state, dsd_carrier_boundary_kind kind) {
    /* Trunk scan hands its carriers back itself; a paused one has handed its target's back, and the session's own
       machines are the ones in force (issue #671). */
    const int release_machines = carrier_boundary_takes_guard(kind) && !dsd_trunk_scan_owns_tuner(opts, state);
    int p25_tuned = 0;
    int dmr_tuned = 0;
    int tetra_owned = 0;
    p25_sm_ctx_t* p25 = NULL;
    dmr_sm_ctx_t* dmr = NULL;
    if (release_machines) {
        p25 = p25_sm_get_ctx();
        dmr = dmr_sm_get_ctx();
        p25_tuned = p25_sm_get_state(p25) == P25_SM_TUNED;
        dmr_tuned = dmr->state == DMR_SM_TUNED;
        tetra_owned = tetra_sm_owns_return(state);
    }
    if (opts->trunk_is_tuned != 1 && !p25_tuned && !dmr_tuned && !tetra_owned) {
        return;
    }
    if (p25_tuned) {
        p25_sm_abandon_carrier(p25, opts, state, "carrier-boundary");
    }
    if (dmr_tuned) {
        dmr_sm_abandon_carrier(dmr, opts, state, "carrier-boundary");
    }
    if (tetra_owned) {
        tetra_sm_abandon_carrier(opts, state);
    }
    /* The boundary judges the move for the DMR calls' privacy and voice hold, once
       (dsd_engine_boundary_holds_dmr_voice()): the release leaves both to it. */
    dsd_trunk_tuning_caller_judges_begin();
    dsd_engine_release_tuned_call_state(opts, state);
    dsd_trunk_tuning_caller_judges_end();
}

/* With its codes, step 3 forgets the evidence that vouched for the carrier's transmissions: every confirmation gate's
   is per-transmission, and the no-carrier pass restarts each so that the next carrier proves itself again, as the
   forget drops the DMR gate's lock with the colour code. A carrier boundary reaches the next carrier without that pass,
   and the calls it just ended were the transmissions the evidence vouched for. */
static void
carrier_boundary_forget_evidence(dsd_state* state) {
    nxdn_confirm_reset(state);
    dpmr_confirm_reset(state);
    state->dpmr_cch_evidence = 0;
    state->dpmr_cch_evidence_symbolcnt = 0;
    dstar_confirm_reset(state);
    m17_confirm_reset(state);
    provoice_confirm_reset(state);
    tetra_confirm_reset(state);
    state->ysf_fich_confirmed = 0;
    state->p25_p1_nid_evidence = 0;
    state->p25_p1_nid_evidence_symbolcnt = 0;
    // Whether the carrier is two-slot TDMA is the carrier's too: the next one proves its own with a decoded frame.
    state->tdma_carrier = 0U;
    state->x2tdma_corroborated = 0U;
    // The calls end at the boundary, and a vendor late-entry mode is its call's (issue #657), as is a PI held for the
    // call its lost voice LC header would have opened.
    dmr_le_vendor_reset(state, 0);
    dmr_le_vendor_reset(state, 1);
    dmr_pi_precall_reset(state, 0);
    dmr_pi_precall_reset(state, 1);
    // So are the slots' superframe chains and the identifiers a PI header checked: the boundary clears the ALG and key
    // id they vouched for, and a PI's trust left behind would refuse the next carrier's own SB identifiers.
    forget_dmr_voice_crypto_continuity(state);
}

/* With its codes and evidence, step 3 drops every multi-frame assembly the decoders keep in dsd_state that can publish
   an identity or a code, as the no-carrier pass drops them: a boundary between frames leaves each half-built, and the
   next carrier's next piece could complete it with the carrier left's pieces (an NXDN SACCH superframe whose fourth
   segment passes its own CRC publishes the old talkgroup and source at the new frequency). Decoders that hold a frame's
   or superframe's pieces locally drop them through the carrier count instead. */
static void
carrier_boundary_forget_assemblies(dsd_opts* opts, dsd_state* state) {
    /* NXDN: the SACCH superframe and the alias blocks. */
    DSD_MEMSET(state->nxdn_sacch_frame_segment, 1, sizeof(state->nxdn_sacch_frame_segment));
    DSD_MEMSET(state->nxdn_sacch_frame_segcrc, 1, sizeof(state->nxdn_sacch_frame_segcrc));
    state->nxdn_part_of_frame = 0;
    state->nxdn_sf = 0;
    DSD_MEMSET(&state->nxdn_alias_prop, 0, sizeof(state->nxdn_alias_prop));
    state->nxdn_alias_arib_total_segments = 0;
    state->nxdn_alias_arib_seen_mask = 0;
    DSD_MEMSET(state->nxdn_alias_arib_segments, 0, sizeof(state->nxdn_alias_arib_segments));
    /* DMR: data blocks, short LC (CACH) fragments, Capacity Plus CSBK blocks and data headers, as on a sync loss; the
       embedded LC, late-entry MI and talker alias fragments; and the alias shown for the call that ended. */
    dmr_reset_blocks(opts, state);
    state->dmr_cach_counter = 0;
    DSD_MEMSET(state->dmr_embedded_signalling, 0, sizeof(state->dmr_embedded_signalling));
    DSD_MEMSET(state->late_entry_mi_fragment, 0, sizeof(state->late_entry_mi_fragment));
    DSD_MEMSET(state->dmr_alias_format, 0, sizeof(state->dmr_alias_format));
    DSD_MEMSET(state->dmr_alias_block_len, 0, sizeof(state->dmr_alias_block_len));
    DSD_MEMSET(state->dmr_alias_char_size, 0, sizeof(state->dmr_alias_char_size));
    DSD_MEMSET(state->dmr_alias_block_segment, 0, sizeof(state->dmr_alias_block_segment));
    DSD_MEMSET(state->generic_talker_alias, 0, sizeof(state->generic_talker_alias));
    /* P25: Phase 2 MAC fragments and the Phase 1 talker aliases carried over several link control words. */
    DSD_MEMSET(state->p25_mac_frag, 0, sizeof(state->p25_mac_frag));
    DSD_MEMSET(state->p25_apx_alias_rx, 0, sizeof(state->p25_apx_alias_rx));
    DSD_MEMSET(state->p25_l3h_alias_phase1, 0, sizeof(state->p25_l3h_alias_phase1));
    DSD_MEMSET(state->p25_l3h_alias_talker, 0, sizeof(state->p25_l3h_alias_talker));
    /* dPMR: the superframe part the next frame's identity half is read against. */
    opts->dPMR_next_part_of_superframe = 0;
    /* M17: the LSF from LICH chunks, the packet, the signature and the texts went in carrier_boundary_forget_evidence()
       (m17_confirm_reset(), the one M17 boundary, issue #890). */
    /* YSF: the text assembled frame by frame. */
    DSD_MEMSET(state->ysf_txt, 0, sizeof(state->ysf_txt));
    /* P25 Phase 2: the slots' ESS_B, which a 2V burst ahead of any 4V burst would decode as the new carrier's
       ALG/KID/MI, the partial voice superframe and any staged rekey. And the ended calls' P25 crypto (ALG, KID, MI with
       its LFSR state): the next carrier's calls key their own. */
    p25p2_frame_forget_carrier(state);
    p25_crypto_reset_slot(state, 0);
    p25_crypto_reset_slot(state, 1);
    /* NXDN: its own working register (the Scramble LFSR, or the IV a VCALL_IV carried), which the P25 slot reset above
       cleared too while the two shared one register: the next carrier's call loads or receives its own. So does its
       DES or AES session, key stream and all. */
    dsd_nxdn_session_wipe(state);
    state->nxdn_payload_mi = 0;
    state->nxdn_iv_on_air = 0U;
}

void
dsd_engine_forget_carrier_decoding(dsd_opts* opts, dsd_state* state) {
    if (!opts || !state) {
        return;
    }
    // Frames the P25 Phase 2 playout queued on the carrier left play before it is forgotten: each carries the verdict
    // it was decoded with (issue #651).
    dsd_p25p2_playout_drain(opts, state);
    carrier_boundary_forget_evidence(state);
    carrier_boundary_forget_assemblies(opts, state);
    // A capture never spans carriers: what the next carrier carries starts its own (issue #661).
    no_carrier_close_mbe_outputs_if_needed(opts, state);
    // Nor does the digital voice high-pass's memory (issue #653).
    dsd_voice_hpf_reset(state, -1);
    // Nor the speech decoders', which would predict the next carrier's voice from this one's, or mute it for its errors.
    dsd_mbe_restart_slot_speech(state, 0);
    dsd_mbe_restart_slot_speech(state, 1);
    // Nor TETRA decoding: its partial TM-SDUs, its TDMA clock and its speech in progress (the codec's decoder state, the
    // speech's integrity and its unplayed samples).
    tetra_forget_carrier(state);
    // Nor a span measured on the symbol clock: the symbols the old target produced are not time elapsed on the new one
    // (a DMR slot's missed superframes, issue #729).
    dsd_state_begin_symbol_epoch(state);
    // Nor the proof that the carrier was P25, which the CQPSK timing loop's post-lock gain follows: the next validated
    // frame gives it again, after a stream gap too.
    dsd_rtl_stream_metrics_hook_forget_p25_proof();
}

/* A gap in the radio stream on the same carrier (issue #518 D5): the samples the decoders were reading stopped and
   others followed, so what was being decoded across the gap cannot go on. The calls end as on a sync loss, after the
   P25 Phase 2 playout takes their verdicts; the DMR confirmation restarts (candidate, lock, voice gate), apart from the
   colour code it published, which dsd_engine_forget_carrier_codes() would forget with it; the evidence and the
   multi-frame assemblies go, with every buffered burst through the carrier count. An analog call ends at its last
   accepted block, a candidate unpublished, and analog reception starts over as at a retune (dsd_analog_rx_reset(): the
   received tone, the tone policy's verdict, the monitor's audio chain and its converter), whether or not the stream's
   generation moved with the gap (issue #667 A3). The carrier stays: its codes, its received identity, the voice
   channel a trunking session follows and trunk-scan ownership are kept, and the hangtime and visit timers decide what
   follows, as after a fade. Unlike noCarrier(), nothing here waits on a pending scan tune. */
static void
carrier_boundary_stream_gap(dsd_opts* opts, dsd_state* state) {
    dsd_p25p2_playout_note_policy(opts, state);
    dsd_engine_analog_call_end(opts, state);
    no_carrier_finalize_canonical_calls(opts, state, 0);
    dmr_confidence_reset(state);
    /* The received identity and the RAS evidence stay (the same carrier), but signatures heard before the gap never
       pair with a system code heard after it: whoever sends next may be another system on the frequency. */
    dmr_ras_numbering_reset(state);
    dsd_engine_forget_carrier_decoding(opts, state);
    dsd_analog_rx_reset(state);
    /* The same carrier, so the same system's patches: only the listening clock's continuity breaks. */
    dsd_p25_patch_listen_break(state);
    /* A scan quiet check waits for no verdict of what the gap cut (issue #834). */
    dsd_engine_scan_quiet_pending_reset(state);
    state->carrier_seq++;
    dsd_state_note_carrier_change(state);
}

/* The boundary's hold on each DMR slot's voice (dmr_enc_class_hold()): every boundary holds it but the run's first
   landing (dsd_state::run_landed: nothing has landed yet in the run). */
static void
dsd_engine_boundary_holds_dmr_voice(dsd_state* state) {
    if (state->run_landed != 0U) {
        dmr_enc_class_hold(state);
    }
    state->run_landed = 1U;
}

void
dsd_engine_note_run_start(const dsd_opts* opts, dsd_state* state) {
    if (!opts || !state) {
        return;
    }
    /* Nor does a leave an earlier run's watchdog tune asked for hold this run's first landing. */
    state->dmr_leave_pending = 0U;
    state->dmr_leave_request = 0U;
    dmr_enc_class_release_hold(state, 0U);
    dmr_enc_class_release_hold(state, 1U);
    state->dmr_lane_voice_held = 0U;
    /* Only a trunk scan the run starts with lands before anything decodes: it parks first. A -Y scan stays on the
       start frequency its stream opens on first, so that start is the run's first landing. */
    state->run_landed = opts->trunk_scan_enabled == 1 ? 0U : 1U;
    /* The run's stay where its stream opens has heard no call yet (the -Y no-check status). */
    dsd_engine_scan_y_stay_begin(state);
    /* The tuning the run starts with: what an earlier run on this state changed is not this run's change (issue #903). */
    state->run_tuning_gen = state->tuning_gen;
}

/* Another receiver or input need not be on the same network: the DMR Tier III channels the air taught go (discussion
   #900 F2), the channel map's own rows stay. A tune drops them only when the operator made it
   (svc_operator_carrier_boundary()): a -Y step, a replay retune and a signal search visit keep them. */
static void
carrier_boundary_forget_network(dsd_opts* opts, dsd_state* state, dsd_carrier_boundary_kind kind) {
    if (kind == DSD_CARRIER_BOUNDARY_SOURCE || kind == DSD_CARRIER_BOUNDARY_INPUT_SWITCH) {
        dmr_t3_chan_network_changed(opts, state);
    }
}

void
dsd_engine_carrier_boundary(dsd_opts* opts, dsd_state* state, dsd_carrier_boundary_kind kind, int guard_held) {
    if (!opts || !state) {
        return;
    }
    /* The watchdog's ticks write the state machines, the followed assignment and the call state under the P25 SM tick
       guard, so a boundary that can run beside them holds it from the first inspection through the last step: the
       caller's hold (@p guard_held), or one taken here. The guard is not re-entrant. */
    const dsd_tuning_move tuning_move = carrier_boundary_tuning_move(state, kind);
    if (kind == DSD_CARRIER_BOUNDARY_OPERATOR_TUNE) {
        kind = DSD_CARRIER_BOUNDARY_TUNE; // a tune in every other respect
    }
    const int take_guard = carrier_boundary_takes_guard(kind) && !guard_held;
    if (take_guard) {
        p25_sm_tick_guard_enter();
    }
    /* Under the tick guard whenever a watchdog tick can run (carrier_boundary_takes_guard()). */
    dsd_state_note_tuning_move(state, tuning_move);
    if (kind == DSD_CARRIER_BOUNDARY_STREAM_GAP) {
        carrier_boundary_stream_gap(opts, state);
        if (take_guard) {
            p25_sm_tick_guard_leave();
        }
        return;
    }
    // The calls end below before the P25 Phase 2 playout drains (step 3): it takes their talkgroup verdict while they
    // are still active (issue #651).
    dsd_p25p2_playout_note_policy(opts, state);
    // The receiver leaves the carrier a scan last landed on (issue #667 D9).
    dsd_engine_scan_landing_forget(state);
    carrier_boundary_release_followed(opts, state, kind);
    no_carrier_finalize_canonical_calls(opts, state, 1);
    /* Their commits closed the calls' recordings; audio no call owns is closed too, so the next carrier's never joins
       it (issue #809 B4). */
    dsd_event_flush_orphan_recordings(opts, state);
    dsd_engine_forget_carrier_codes(state);
    dsd_engine_forget_carrier_decoding(opts, state);
    /* Nor did the left calls say how the next carrier's are encrypted: its frames before their own LC decrypt with no
       privacy bit and no talkgroup key of theirs, a key set directly staying the user's. Not in the forget above,
       which a stream gap runs too: a call it reopens on the same carrier keys as before. Until each slot's call there
       says whether it is encrypted, by its LC or PI header, its voice is held (dmr_enc_class_hold()), unless this is
       the run's first landing (dsd_state::run_landed). */
    dmr_forget_call_privacy(state);
    dsd_engine_boundary_holds_dmr_voice(state);
    nxdn_cipher_leave_carrier(state);
    /* The digital voice level starts the next carrier's reception at its start gain (issue #518). Not in the forget
       above, which a stream gap runs too: that is the same carrier, whose transmissions decide. */
    dsd_voice_level_reset(state, -1);
    dsd_engine_forget_untrunked_carrier_state(opts, state);
    /* The receiver moved outside the correlated tunes: the P25 machine's landed control-channel tune no longer names
       the carrier blocks are heard on (its rate attribution and the LCCH write's carrier check read it). */
    p25_sm_forget_cc_rate_binding(p25_sm_get_ctx());
    if (kind == DSD_CARRIER_BOUNDARY_TUNE) {
        /* The user's tune moved the receiver without the legacy legs: what they last sent no longer says where it is
           (issue #671). */
        dsd_engine_legacy_tune_caches_forget();
    }
    if (kind == DSD_CARRIER_BOUNDARY_SOURCE) {
        /* A radio stream on another device: the replaced device's tune requests go with it, as at an input replacement
           (dsd_engine_note_input_replaced()), here at the stream's start (issue #703). */
        dsd_trunk_tuning_requests_reset();
    }
    if (kind == DSD_CARRIER_BOUNDARY_SOURCE || kind == DSD_CARRIER_BOUNDARY_INPUT_SWITCH) {
        /* Another receiver: the main carriers the TETRA machine moved the last one to say nothing about this one. */
        tetra_sm_forget_moves(state);
    }
    /* What the carrier left sent is not the next one's identity: the received identity starts over, and so does the
       DMR RAS evidence. */
    dsd_rxid_reset(state);
    dmr_ras_reset(state);
    carrier_boundary_forget_network(opts, state, kind);
    /* Nor are its P25 patches the next carrier's: a manual tune, a new source or input, a scan step or a replay retune
       names no system, so the table, its owner and its listening clock start over. */
    dsd_p25_patch_clear_all(state);
    /* Nor does what it said of its NXDN system type: a Type-D repeater tuned next must not read as RTCH_C. */
    dsd_nxdn_forget_carrier_system(state);
    state->carrier_seq++;
    /* Nor is a frame whose sync the hunt finds next, while what it reads back was buffered on the carrier left. */
    dsd_state_note_carrier_change(state);
    if (take_guard || guard_held) {
        /* An operator move restarts a startup control-channel window on the new carrier (issue #703). */
        p25_sm_cold_start_note_retune(p25_sm_get_ctx(), opts, state);
        dmr_sm_cold_start_note_retune(dmr_sm_get_ctx(), opts, state);
        nxdn_cc_hunt_note_retune(opts, state);
    }
    if (take_guard) {
        p25_sm_tick_guard_leave();
    }
}

/* FNV-1a over @p text, never 0, which stands for no source. */
static uint64_t
carrier_source_hash(const char* text) {
    uint64_t hash = 14695981039346656037ULL;
    for (const unsigned char* p = (const unsigned char*)text; *p != '\0'; ++p) {
        hash ^= (uint64_t)*p;
        hash *= 1099511628211ULL;
    }
    return hash != 0U ? hash : 1U;
}

/* A fixed live stream's key (issues #743, #947): its whole spec in canonical form, so another endpoint, rate, format
   or receiver frequency (FREQ) of a raw I/Q stream, or another sound card or FREQ of an IF audio input, is another
   source, and one spec written two ways is the same. */
static void
carrier_source_key_fixed_stream(const char* dev, char* key, size_t key_size) {
    dsd_iq_net_spec spec;
    dsd_if_audio_spec if_spec;
    char canonical[DSD_IF_AUDIO_SPEC_TEXT_MAX];
    int canonical_ok = (dsd_iq_net_spec_parse(dev, &spec, NULL, 0U) == 0
                        && dsd_iq_net_spec_format(&spec, canonical, sizeof canonical) >= 0)
                       || (dsd_if_audio_spec_parse(dev, &if_spec, NULL, 0U) == 0
                           && dsd_if_audio_spec_format(&if_spec, canonical, sizeof canonical) >= 0);
    DSD_SNPRINTF(key, key_size, "%s", canonical_ok ? canonical : dev);
}

/* The source a radio stream runs, as a key: the kind of device and which one, never its settings or tuning. A fixed
   live stream (a raw I/Q stream), which DSD-neo cannot tune, is keyed by everything its spec names, its receiver
   frequency included. */
uint64_t
dsd_engine_stream_source_key(const dsd_opts* opts) {
    if (!opts) {
        return 0U;
    }
    char key[sizeof opts->audio_in_dev + 32];
    const char* dev = opts->audio_in_dev;
    if (dsd_opts_audio_in_dev_is_fixed_stream_spec(dev)) {
        carrier_source_key_fixed_stream(dev, key, sizeof key);
    } else if (dsd_opts_audio_in_dev_is_iqreplay_spec(dev) || dsd_opts_audio_in_dev_is_soapy_spec(dev)) {
        DSD_SNPRINTF(key, sizeof key, "%s", dev);
    } else if (dsd_opts_audio_in_dev_is_rtltcp_spec(dev)) {
        DSD_SNPRINTF(key, sizeof key, "rtltcp/%s/%d", opts->rtltcp_hostname, opts->rtltcp_portno);
    } else if (dsd_opts_audio_in_dev_is_airspy_spec(dev)) {
        DSD_SNPRINTF(key, sizeof key, "airspy/%s", opts->airspy.serial);
    } else if (opts->rtl_dev_serial[0] != '\0') {
        /* A dongle chosen by serial is that dongle at whatever index it is found: two serials found at one index are
           two sources. */
        DSD_SNPRINTF(key, sizeof key, "rtl/sn/%s", opts->rtl_dev_serial);
    } else {
        DSD_SNPRINTF(key, sizeof key, "rtl/%d", opts->rtl_dev_index);
    }
    return carrier_source_hash(key);
}

/* A raw I/Q stream that started (issue #743): the receiver is on the stream's FREQ, 0 when its spec names none (never
   the 850 MHz default, a replay's centre or another stream's), which the protocols' frequency readers and every
   frontend read (dsd_opts_tuned_freq_hz()); a UDP stream, bound and read from now, says where, which is the line a
   sender waits for; and a start the startup did not announce (a config apply, a remembered radio row, a re-plan) says
   its rate notes. */
static void
note_iq_stream_started(dsd_opts* opts) {
    dsd_if_audio_spec if_spec;
    if (dsd_opts_input_is_if_audio(opts) && dsd_if_audio_spec_parse(opts->audio_in_dev, &if_spec, NULL, 0U) == 0) {
        /* A receiver's IF audio input (issue #947), likewise on its FREQ, 0 when its spec names none. */
        opts->rtlsdr_center_freq = if_spec.freq_hz;
        dsd_opts_forget_iq_replay_center(opts);
        return;
    }
    dsd_iq_net_spec spec;
    if (!dsd_opts_input_is_iq_stream(opts) || dsd_iq_net_spec_parse(opts->audio_in_dev, &spec, NULL, 0U) != 0) {
        return;
    }
    opts->rtlsdr_center_freq = spec.freq_hz;
    dsd_opts_forget_iq_replay_center(opts);
    if (spec.kind == DSD_IQ_NET_KIND_UDP) {
        LOG_INFO("NOTICE: I/Q stream: receiving on %s:%d (%s, %u samples/s)\n", spec.host, spec.port,
                 dsd_iq_net_format_name(spec.format), spec.rate_hz);
    }
#ifdef USE_RADIO
    if (s_iq_stream_notes_said_before_open) {
        s_iq_stream_notes_said_before_open = 0;
    } else {
        iq_stream_rate_notes(opts, &spec);
    }
#endif
}

void
dsd_engine_note_iq_stream_tetra(const dsd_opts* opts) {
#ifdef USE_RADIO
    dsd_iq_net_spec spec;
    if (!opts || opts->frame_tetra != 1 || s_iq_stream_tetra_notes_said || !dsd_opts_input_is_iq_stream(opts)
        || dsd_iq_net_spec_parse(opts->audio_in_dev, &spec, NULL, 0U) != 0) {
        return;
    }
    iq_stream_rate_notes(opts, &spec);
#else
    (void)opts;
#endif
}

void
dsd_engine_note_stream_source(dsd_opts* opts, dsd_state* state, int guard_held) {
    if (!opts || !state) {
        return;
    }
    note_iq_stream_started(opts);
    const uint64_t key = dsd_engine_stream_source_key(opts);
#ifdef USE_RADIO
    /* The decoder takes the stream's discontinuity count up at every start: a gap is raised only for samples read
       past it on this stream (issue #518 D5). */
    state->rtl_stream_gap_seq = dsd_rtl_stream_metrics_hook_discontinuity_seq();
#endif
    if (state->carrier_source_key != 0U
        && (key != state->carrier_source_key || dsd_opts_audio_in_dev_is_iqreplay_spec(opts->audio_in_dev))) {
        dsd_engine_carrier_boundary(opts, state, DSD_CARRIER_BOUNDARY_SOURCE, guard_held);
        /* The level the decoder holds and its warning's cooldown were the old source's (another dongle by index or
           serial, another device): the new one's first warning prints at once. A restart of the same source keeps
           them. */
        dsd_input_level_forget(state);
    } else if (state->carrier_source_key != 0U) {
        /* A reopen of the same live source (a restart for a gain, PPM, bandwidth or mode change, or the recovery
           after one that failed) lost the samples between the stop and the start: what was being decoded across them
           cannot go on, as at any stream gap on the carrier (issue #743 B19). */
        dsd_engine_carrier_boundary(opts, state, DSD_CARRIER_BOUNDARY_STREAM_GAP, guard_held);
    }
    /* A stream started, on the same source or not, opens wherever it is told: no landing a scan confirmed before it
       says the receiver is on that row (issue #644). */
    dsd_engine_scan_landing_forget(state);
    state->carrier_source_key = key;
}

void
dsd_engine_note_run_stream_source(dsd_opts* opts, dsd_state* state) {
    if (!opts || !state) {
        return;
    }
    /* The run's start judged whether this stream is its first landing (dsd_engine_note_run_start()): the source
       boundary against the stream an earlier run on this state opened forgets that carrier's evidence, but neither
       holds the DMR slots' voice nor counts as this run's landing. */
    const uint8_t landed = state->run_landed;
    dsd_engine_note_stream_source(opts, state, 0);
    dmr_enc_class_release_hold(state, 0U);
    dmr_enc_class_release_hold(state, 1U);
    state->dmr_lane_voice_held = 0U;
    state->run_landed = landed;
    /* Nor is that boundary a change of the run's tuning: the run starts on this stream (issue #903), before the P25
       watchdog runs. */
    state->run_tuning_gen = state->tuning_gen;
}

void
dsd_engine_leave_replay_carrier(dsd_opts* opts, dsd_state* state) {
    if (!opts || !state || opts->trunk_enable != 0 || opts->trunk_scan_enabled == 1) {
        return;
    }
    dsd_engine_carrier_boundary(opts, state, DSD_CARRIER_BOUNDARY_REPLAY_RETUNE, 0);
}

static void
no_carrier_reset_m17_and_sample_buffers(dsd_state* state) {
    /* Everything the M17 transmission held (link setup, LSF bits and LICH chunks, packet, BERT receiver, signature,
       texts) went with its evidence in no_carrier_reset_decode_state() (m17_confirm_reset(), the one M17 boundary,
       issue #890). */

    DSD_MEMSET(state->audio_out_temp_buf, 0.0f, sizeof(state->audio_out_temp_buf));
    DSD_MEMSET(state->audio_out_temp_bufR, 0.0f, sizeof(state->audio_out_temp_bufR));
    dsd_audio_dmr_mix_media_discard(0);
    dsd_audio_dmr_mix_media_discard(1);
    DSD_MEMSET(state->s_l, 0, sizeof(state->s_l));
    DSD_MEMSET(state->s_r, 0, sizeof(state->s_r));
    DSD_MEMSET(state->s_l4, 0, sizeof(state->s_l4));
    DSD_MEMSET(state->s_r4, 0, sizeof(state->s_r4));
    DSD_MEMSET(state->s4_fresh, 0, sizeof(state->s4_fresh));
    DSD_MEMSET(state->s_lu, 0, sizeof(state->s_lu));
    DSD_MEMSET(state->s_ru, 0, sizeof(state->s_ru));
    DSD_MEMSET(state->s_l4u, 0, sizeof(state->s_l4u));
    DSD_MEMSET(state->s_r4u, 0, sizeof(state->s_r4u));
    DSD_MEMSET(state->static_ks_counter, 0, sizeof(state->static_ks_counter));
}

/* The no-carrier pass's part in the P25 Phase 2 playout (issue #651): the carrier is gone, so what the playout still
   holds plays now and its queues reset, under the talkgroup verdict the calls have while they are still active and
   under the slot switches the user set (which no return to the control channel rewrites, issue #657). So it runs
   before this pass ends the calls, which a return to the control channel does. The watchdog's release drains the
   playout too, under the tick guard, so this runs only under the guard: a pass that finds it taken leaves the playout
   to the next pass (whose verdicts the calls' last ones taken still hold), as the recovery tick does. Returns 0 when it
   left audio for the next pass.


   The voice chain's high-pass starts the next reception clear here too (issue #653), under the same guard: the
   watchdog's crypto expiry purges a slot's filter state under it. Its speech level carries on: the transmission the
   next frames belong to decides whether they start a reception of their own (dsd_voice_chain_run()). */
static int
no_carrier_drain_playout(dsd_opts* opts, dsd_state* state, int guard_held) {
    if (!guard_held && !p25_sm_tick_guard_try_enter()) {
        return !dsd_p25p2_playout_holds_audio(state);
    }
    dsd_p25p2_playout_note_policy(opts, state);
    dsd_p25p2_flush_partial_audio(opts, state);
    dsd_voice_hpf_reset(state, -1);
    if (!guard_held) {
        p25_sm_tick_guard_leave();
    }
    return 1;
}

static void
no_carrier_run(dsd_opts* opts, dsd_state* state, int guard_held) {
    const time_t now = dsd_decode_time();

    if (opts->scanner_mode == 1 && opts->trunk_scan_enabled != 1 && dsd_channel_modes_present(state)) {
        /* Typed rows use tracked tunes, bypassing the legacy scan caches. */
        dsd_engine_legacy_tune_caches_forget();
    }
    dsd_engine_retire_inactive_tune_failures(opts, state);

#ifdef USE_RADIO
    maybe_request_rtl_fsk_reacquire_on_no_sync(opts, state, now);
#endif

    no_carrier_rotate_symbol_output_if_needed(opts, state);

//only do it here on the tweaks
#ifdef LIMAZULUTWEAKS
    no_carrier_reset_nxdn_scan_markers(state);
#endif

    // The hop is reported rather than reordered around: the return-to-CC path below ends its own
    // calls as it retunes, so the finalizer has to know whether the frequency moved out from under
    // whatever it is about to close.
    int scanner_row = -1;
    const int scanner_retuned = no_carrier_step_scanner_mode_if_needed(opts, state, now, &scanner_row);
    if (dsd_channel_modes_present(state) && (scanner_retuned || dsd_engine_channel_scan_waiting(state))) {
        /* Row ownership ends outgoing calls at commit/failure with an explicit
         * hop reason. A pending tune must not close them as sync loss first. */
        return;
    }
    // A drain left to the next pass takes the return to the control channel with it: the return ends the calls.
    if (no_carrier_drain_playout(opts, state, guard_held)) {
        no_carrier_return_to_control_channel_if_needed(opts, state, now, guard_held);
    }
    if (scanner_retuned) {
        /* The untyped step moved to another channel: the carrier boundary (issue #575). */
        dsd_engine_carrier_boundary(opts, state, DSD_CARRIER_BOUNDARY_SCAN_STEP, guard_held);
    }
    if (scanner_row >= 0) {
        /* The row it landed on commits once the calls of the row left have ended under its keys (issue #671). */
        untyped_install_row(opts, state, scanner_row, now, 0U);
    }
    no_carrier_finalize_canonical_calls(opts, state, scanner_retuned);
    dsd_engine_reset_no_carrier_state(opts, state);
    dsd_engine_no_carrier_identity_stale(state, guard_held);
}

void
noCarrier(dsd_opts* opts, dsd_state* state) {
    no_carrier_run(opts, state, 0);
}

void
dsd_engine_no_carrier_locked(dsd_opts* opts, dsd_state* state) {
    no_carrier_run(opts, state, 1);
}

void
dsd_engine_reset_no_carrier_state(dsd_opts* opts, dsd_state* state) {
    const time_t now = dsd_decode_time();
    no_carrier_clear_stale_p25_return_hints_after_generic_activity(opts, state);
    no_carrier_reset_dibit_and_dmr_buffers(state);
    no_carrier_close_mbe_outputs_if_needed(opts, state);
    const int preserve_scan_state = dsd_trunk_scan_owns_tuner(opts, state);
    no_carrier_reset_decode_state(state, preserve_scan_state);
    no_carrier_reset_non_trunk_fields_if_needed(opts, state);
    no_carrier_reset_last_call_display(state);
    no_carrier_reset_voice_and_audio_metrics(state);
    no_carrier_reset_payload_and_keystream_state(state);
    no_carrier_reset_p25_crypto_state(state);
    no_carrier_reset_dmr_data_blocks(state);
    no_carrier_reset_nxdn_alias_state(state);
    no_carrier_unload_keys_if_needed(state);
    no_carrier_reset_dmr_misc_state(state);
    if (preserve_scan_state) {
        no_carrier_reset_p25_metrics(state);
    } else {
        no_carrier_reset_p25_metrics_and_cache(state);
    }
    no_carrier_reset_call_strings_and_dpmr(opts, state);
    no_carrier_clear_stale_follow_state_if_needed(opts, state, now);
    no_carrier_reset_ysf_and_dstar_strings(state);
    no_carrier_reset_m17_and_sample_buffers(state);
    // Reception stopped: the next control-channel PDU starts the patch listening clock afresh.
    dsd_p25_patch_listen_break(state);
}

void
dsd_engine_no_carrier_identity_stale(dsd_state* state, int guard_held) {
    if (!state) {
        return;
    }
    /* The DMR numbering evidence is the decoder thread's alone (the watchdog never reaches it: its tunes reset the RAS
       evidence only inside a frame dispatch, which the decoder runs under the guard), so it goes on every pass: a pass
       that misses the guard would leave signatures of the reception that ended to pair with the next one's system
       code. */
    dmr_ras_numbering_reset(state);
    /* The P25 watchdog's call ends read the record under the tick guard. A pass that finds it taken leaves the step to
       the next one, as it leaves the playout's drain (no_carrier_drain_playout()): the record stays as the last frame
       left it, and a retune's drop is applied before the next frame's notes all the same. */
    if (!guard_held && !p25_sm_tick_guard_try_enter()) {
        return;
    }
    /* The received identity outlives the gap, as the last one heard, but no longer reads as live; a retune accepted
       since the last frame drops the access code of the carrier it left. RAS is proved again by the next carrier, or
       the next transmission. */
    dsd_rxid_apply_trunk_tune(state);
    dmr_ras_reset(state);
    (void)dsd_engine_apply_dmr_leave(state);
    dsd_rxid_mark_stale(state);
    /* So is the carrier's Tier III control-channel evidence: a fresh checked C_ALOHA or C_SYS_Parms names it again. */
    dmr_t3_cc_note_reception_lost(state);
    if (!guard_held) {
        p25_sm_tick_guard_leave();
    }
}

// One voice chain gain serves both output formats (issue #653), so its setting does too. Auto gain starts at the
// speech AGC's start gain on every entry path (issue #518): nothing seeds it here.
static int
live_scanner_apply_audio_gain(dsd_opts* opts) {
    if (opts->audio_gain > 50.0f) {
        opts->audio_gain = 50.0f;
    }
    if (opts->audio_gain < 0.0f) {
        opts->audio_gain = 0.0f;
    }
    if (opts->audio_gainR > 50.0f) {
        opts->audio_gainR = 50.0f;
    }
    if (opts->audio_gainR < 0.0f) {
        opts->audio_gainR = 0.0f;
    }
    return 0;
}

#ifdef USE_RADIO
/* The engine's own stream open. A replay centre an earlier run left (an embedding host's reused options) is not this
   stream's: it starts with none, which the first replay read sets (issue #575). */
/* A radio stream that did not start, or whose start a stop overtook: released, the run's radio unstarted. */
static void
live_scanner_release_rtl(dsd_opts* opts, dsd_state* state) {
    rtl_stream_destroy(state->rtl_ctx);
    state->rtl_ctx = NULL;
    opts->rtl_started = 0;
    opts->rtl_needs_restart = 0;
}

/* Open and start the radio stream of an RTL input: 0 started and ready, 1 a stop came while its receiver set up (the
   stream is released and the run unwinds as a stop), -1 it failed. */
static int
live_scanner_start_rtl_if_needed(dsd_opts* opts, dsd_state* state) {
    if (opts->audio_in_type == AUDIO_IN_RTL) {
        dsd_opts_forget_iq_replay_center(opts);
        if (state->rtl_ctx == NULL) {
            /* The stream opens on the squelch the options hold: the analog default where it belongs (issue #899). */
            (void)dsd_squelch_analog_default_sync(opts, state);
            if (dsd_opts_audio_in_dev_is_airspy_spec(opts->audio_in_dev)) {
                opts->rtlsdr_ppm_error = 0; /* it takes no correction, whichever input's config named one */
            }
            if (rtl_stream_create(opts, &state->rtl_ctx) < 0) {
                LOG_ERROR("Failed to create radio stream.\n");
                opts->rtl_started = 0;
                opts->rtl_needs_restart = 0;
                return -1;
            }
        }
        /* With none of the decoder's tunes outstanding, the stream starts on the gate resolved now, from its first
           block: nothing the engine starts before its first settle (the audio output, rigctl, the frontends) mutes
           what the receiver produces meanwhile (issue #899). The gate is this start's argument alone. */
        rtl_stream_start_gate start_gate;
        DSD_MEMSET(&start_gate, 0, sizeof start_gate);
        start_gate.resolved = dsd_engine_receiver_gate_resolve_start(opts, state, &start_gate.gate, &start_gate.digital,
                                                                     &start_gate.session);
        /* A SoapySDR or USB receiver finishes its set-up on its reader thread: the session starts (the frontends' hook,
           the outputs) only once it is ready (issue #1023). A set-up that fails fails this start; a stop while it is
           pending, or a failure that raised the exit flag (it reports itself first), unwinds the run as a stop, whose
           exit status follows the input failure (engine_input_failure_fails_run()). */
        const int ready =
            state->rtl_ctx
                ? (rtl_stream_start_gated(state->rtl_ctx, &start_gate) < 0 ? -1 : rtl_stream_wait_ready(state->rtl_ctx))
                : 0;
        if (ready != 0) {
            if (ready < 0) {
                LOG_ERROR("Failed to open radio stream.\n");
            }
            live_scanner_release_rtl(opts, state);
            return ready < 0 ? -1 : 1;
        }
        opts->rtl_started = 1;
        opts->rtl_needs_restart = 0;
        opts->airspy_controls_unconfirmed = 0; /* the open programmed an Airspy's controls */
        /* The starting symbol timing, base values in 48 kHz units, goes to the output rate the stream started on
           before frame sync first reads it (issue #1027): the rate frame sync reads, through the same hook. */
        dsd_symbol_follow_stream_rate(state, (int)dsd_rtl_stream_metrics_hook_output_rate_hz());
        /* The decoder writes its gate at its first settle: a channel the open ran closed (a tune of its own was
           outstanding) opens then (issue #899). */
        dsd_engine_receiver_gate_due();
        dsd_engine_note_run_stream_source(opts, state);
    }
    return 0;
}
#endif

static int
live_scanner_open_audio_if_needed(dsd_opts* opts, const dsd_state* state) {
    if (opts->audio_in_type == AUDIO_IN_PULSE) {
        if (openAudioInput(opts) != 0) {
            return -1;
        }
    }
    if (opts->audio_out_type == 0) {
        if (openAudioOutput(opts, state) != 0) {
            return -1;
        }
    }
    return 0;
}

static int
live_scanner_start_trunk_scan_if_needed(dsd_opts* opts, dsd_state* state) {
    if (!opts || !state || opts->trunk_scan_enabled != 1) {
        return 0;
    }
    char scan_err[DSD_TRUNK_SCAN_ERROR_MAX] = {0};
    if (dsd_engine_trunk_scan_init(opts, state, scan_err, sizeof scan_err) != 0) {
        LOG_ERROR("Trunk scan: %s\n", scan_err[0] ? scan_err : "initialization failed");
        return -1;
    }
    return 0;
}

static void
live_scanner_emit_start_history(dsd_state* state) {
    if (state == NULL || state->event_history_s == NULL) {
        return;
    }

    watchdog_event_status(state, "Any decoded voice calls or data calls display here;", 0);
    dsd_event_history_transaction transaction;
    dsd_event_history_transaction_begin(state, &transaction);
    push_event_history(&state->event_history_s[0]);
    init_event_history(&state->event_history_s[0], 0, 1);
    dsd_event_history_transaction_end(&transaction);
    watchdog_event_status(state, "DSD-neo Started and Event History Initialized;", 0);
    dsd_event_history_transaction_begin(state, &transaction);
    push_event_history(&state->event_history_s[0]);
    init_event_history(&state->event_history_s[0], 0, 1);
    dsd_event_history_transaction_end(&transaction);
}

static void
live_scanner_emit_start_log_if_enabled(const dsd_opts* opts, dsd_state* state) {
    if (opts->event_out_file[0] == 0) {
        return;
    }
    time_t now = dsd_decode_time();
    char timestr[9];
    char datestr[11];
    char event_string[2000];
    (void)dsd_format_local_datetime(now, DSD_LOCAL_DATETIME_TIME_COLON, timestr, sizeof timestr);
    (void)dsd_format_local_datetime(now, DSD_LOCAL_DATETIME_DATE_HYPHEN, datestr, sizeof datestr);
    DSD_MEMSET(event_string, 0, sizeof(event_string));
    DSD_SNPRINTF(event_string, sizeof event_string, "%s %s DSD-neo Started and Event History Initialized;", datestr,
                 timestr);
    write_event_to_log_file(opts, state, 0, 0, event_string);
    DSD_MEMSET(event_string, 0, sizeof(event_string));
    DSD_SNPRINTF(event_string, sizeof event_string, "%s %s Any decoded voice calls or data calls display here;",
                 datestr, timestr);
    write_event_to_log_file(opts, state, 0, 0, event_string);
}

/* The startup control-channel hunt is the decoder thread's (issue #703): ticked here, under the P25 SM tick guard, on
   every pass of the outer loop and between frames, never from the watchdog. DMR's tick gates itself, and parks a
   startup hunt it may no longer run. */
static void
dsd_engine_cold_start_tick_locked(dsd_opts* opts, dsd_state* state) {
    if (dsd_trunk_scan_owns_tuner(opts, state)) {
        return;
    }
    p25_sm_cold_start_tick_locked(p25_sm_get_ctx(), opts, state);
    dmr_sm_tick_ctx(dmr_sm_get_ctx(), opts, state);
    nxdn_cc_hunt_tick_locked(opts, state);
}

/* One synced frame, under the P25 SM tick guard: dispatched, or withheld while the retune generation says it is stale,
   then the trunking ticks that must run between frames. Returns whether the frame was dispatchable. */
static int
live_scanner_dispatch_synced_frame_locked(dsd_opts* opts, dsd_state* state, const uint64_t* frame_tune_generation) {
    const uint64_t dispatch_generation = frame_tune_generation ? *frame_tune_generation : dsd_trunk_tuning_generation();
    if (!dsd_trunk_tuning_frame_is_current(dispatch_generation)) {
        /* With no tune owner, a failure nobody will roll back is retired, once the tuner frequency is reconciled with
           it (issue #703); never unreconciled, as dsd_trunk_tuning_frame_is_dispatchable() would. */
        dsd_engine_retire_inactive_tune_failures(opts, state);
    }
    const int frame_dispatchable = dsd_trunk_tuning_frame_is_current(dispatch_generation);
    if (!frame_tune_generation || frame_dispatchable) {
        processFrame(opts, state);
    } else {
        /* A real sync the retune generation says is stale. Nothing consumes it, so
         * without saying so the SPS hunt is charged for the search that found it and
         * credited nothing -- and rotates the profile off the channel the retune was
         * tuning to, mid-retune (#392). processFrame() is what normally stamps this
         * field, so the skip has to stamp it itself. */
        state->sps_hunt_last_frame_verdict = DSD_FRAME_VERDICT_WITHHELD;
    }
    /* The frame's verdict is in, for a scan quiet check (issue #834): one load while skip-silent is off. */
    if (opts->scan_skip_silent) {
        dsd_engine_scan_quiet_frame_end(state);
    }
    if (state->input_interrupt_reason == DSD_INTERRUPT_STREAM_GAP) {
        return frame_dispatchable;
    }
    /* A TETRA carrier syncs on every burst, so the synced-frames loop may never hand back to the outer one: the TETRA
     * state machine settles its tune and runs its hangtime here too, withheld frames included. */
    dsd_engine_tetra_trunk_tick_locked(opts, state);
    /* An EDACS grant or control-channel return whose in-flight tune failed is settled here, withheld frames included:
       those frames are what the failure withholds, and edacs() acts on no control-channel message while the session
       reads as tuned. */
    edacs_trunk_tick(opts, state);
    /* A stream of syncs that never validate must not starve startup hunts (issue #703) or a known DMR owner's
       recovery. Data frames need not reach a DMR voice handler's tick, so loss grace, probe acquisition and pending
       tunes must keep progressing here after validated control ends the startup hunt. */
    if (state->trunk_recovery_protocol == (int)DSD_TRUNK_RECOVERY_UNKNOWN || p25_sm_cold_start_active(p25_sm_get_ctx())
        || dmr_sm_cold_start_active(dmr_sm_get_ctx()) || dsd_trunk_dmr_recovery_allowed(opts, state)
        || nxdn_cc_hunt_due(opts, state)) {
        dsd_engine_cold_start_tick_locked(opts, state);
    }
    /* A retune these ticks accepted, before the next frame's first read. */
    if (dsd_rxid_apply_trunk_tune(state)) {
        dmr_ras_reset(state);
    }
    (void)dsd_engine_apply_dmr_leave(state);
    return frame_dispatchable;
}

/* Whether the receive policy hands the receiver back between synced frames (issue #637): a trunk voice channel only
   rejected traffic holds goes back to the control channel through noCarrier(), and a -Y row whose traffic it does not
   admit moves on. The receive verdict first: it answers at once under the default (disabled) policy, before the row
   walk. */
static int
live_scanner_receive_should_yield(const dsd_opts* opts, dsd_state* state) {
    if (dsd_engine_trunk_receive_release_due(opts, state)) {
        return 1;
    }
    if (opts->scanner_mode != 1) {
        return 0;
    }
    /* A row the operator avoided is left at its paced departure, whatever holds the carrier (issue #644). The clock is
       read only while something is avoided. */
    if ((state->lcn_avoid_count != 0U || dsd_engine_channel_scan_tetra_rows(state))
        && dsd_engine_channel_scan_departure_due(opts, state, dsd_decode_now_mono_s())) {
        return 1;
    }
    return !dsd_engine_channel_scan_hold_keeps_row(state)
           && dsd_scan_receive_should_leave(opts, state, state->scan_voice_gate_arrive_m, dsd_decode_now_mono_s())
           && dsd_engine_channel_scan_has_other_row(opts, state);
}

/* The frame sync's answer. A sync it returns is no activity to a scan quiet check (issue #834 R1): its frame's verdict
   is pending until the frame ends, and only content its protocol's gate passes counts. One load while skip-silent is
   off. */
static int
live_scanner_frame_sync(dsd_opts* opts, dsd_state* state) {
    const int synctype = getFrameSync(opts, state);
    if (synctype > DSD_SYNC_NONE && opts->scan_skip_silent) {
        dsd_engine_scan_quiet_note_frame_sync(state);
    }
    return synctype;
}

/* The synced-frames loop leaves before its frame's end, or at a boundary: a scan quiet check waits for no verdict of
   it (issue #834). One load while skip-silent is off. */
static void
live_scanner_quiet_pending_reset(const dsd_opts* opts, dsd_state* state) {
    if (opts->scan_skip_silent) {
        dsd_engine_scan_quiet_pending_reset(state);
    }
}

/* The trunk scan's quiet check at a frame boundary (issue #834 R1): its service, and once per suspension a
   republication its landing still in force is owed (R5): the per-frame tick after this one publishes the target on air
   as the outer pass's would. */
static void
live_scanner_trunk_quiet_frame_service(const dsd_opts* opts, dsd_state* state) {
    (void)dsd_engine_scan_quiet_frame_service(opts, state, SCAN_QUIET_OWNER_TRUNK);
    if (dsd_engine_scan_quiet_take_republish(opts, state, SCAN_QUIET_OWNER_TRUNK)) {
        dsd_engine_trunk_scan_quiet_service_pass(state);
    }
}

/* The -Y frame-boundary yield (issue #834): the row steps on its quiet result; else a check suspended while its row's
   landing is still in force is published again, once per suspension (R5), since no noCarrier() comes to do it while
   the syncs keep coming. */
static int
live_scanner_y_quiet_frame_yield(const dsd_opts* opts, dsd_state* state) {
    if (dsd_engine_scan_quiet_frame_yield(opts, state)) {
        return 1;
    }
    if (dsd_engine_scan_quiet_take_republish(opts, state, SCAN_QUIET_OWNER_Y)) {
        dsd_engine_scan_quiet_publish_row(opts, state);
    }
    return 0;
}

/* Whether the run of synced frames stops before its next hunt: a command replaced the input (issue #634), and what
   follows is another stream, which the outer loop starts with the end of this reception; or a tick between frames left
   a tune in flight, which the main pass waits for, keeping the interruption so no no-carrier pass runs. */
static int
live_scanner_frames_stop_before_hunt(dsd_state* state) {
    if (state->input_boundary) {
        return 1;
    }
    if (p25_sm_tick_tunes_in_flight()) {
        state->input_interrupted = 1;
        return 1;
    }
    return 0;
}

/* The -Y frame-boundary step (issue #834 item 3), its terms other than the time: -Y owns the step with no voice gate,
   tone verdict or analog carrier deciding it, and nothing keeps the row: no operator hold, awaited tune or typed step
   in flight, not an avoided row (its paced departure decides), and another row to land on. */
static int
live_scanner_y_frame_step_may_decide(const dsd_opts* opts, const dsd_state* state) {
    if (opts->trunk_scan_enabled == 1 || !dsd_state_trunk_lcn_user_list_present(opts, state)
        || dsd_scan_voice_gate_owns_step(opts, state)
        || dsd_scan_analog_tone_gate(opts, state) != DSD_ANALOG_TONE_GATE_OFF
        || dsd_scan_analog_carrier_open(opts, state)) {
        return 0;
    }
    return !dsd_engine_channel_scan_hold_keeps_row(state) && !no_carrier_scan_tune_awaited(state)
           && !dsd_engine_channel_scan_waiting(state) && !dsd_engine_channel_scan_on_departing_row(state)
           && dsd_engine_channel_scan_has_other_row(opts, state);
}

/* Whether a frame boundary may end the synced-frames loop for the -Y step (issue #834 item 3): frames that keep coming
   never let noCarrier(), where the step is decided, run. Only when the hangtime rule noCarrier() applies is due (raw
   syncs of the protocols whose hunt stamps the anchor keep it fresh, as before), no content a protocol's CRC/FEC gate
   passed came for -t, nor a frame of a protocol with no such gate (live_scanner_y_window_start_m(); a real call's checks
   or frames keep it fresh, whatever skip-silent says), the
   other terms hold (live_scanner_y_frame_step_may_decide()), and it has not yielded for this stay (a row's landing, or
   a stay no landing is in force for) and anchor yet; the pair it would yield for goes in @p out_epoch and
   @p out_mark_ms. Pure: it reads, and decides nothing itself.
   Off -Y, one compare. */
static int
live_scanner_y_frames_carry_nothing(const dsd_opts* opts, const dsd_state* state, double now_m, uint64_t* out_epoch,
                                    int64_t* out_mark_ms) {
    /* The anchor's rule is noCarrier()'s own (no_carrier_hangtime_ran_out(): the whole-second -t since the anchor, and
       -t since the input came back from a retune's mute), as the countdown publishes it: one deadline. A yield spent
       before the input had listened for -t would be refused there and never owed again for this landing and anchor. */
    if (opts->scanner_mode != 1 || !no_carrier_hangtime_ran_out(opts, state, dsd_decode_time())) {
        return 0;
    }
    if (live_scanner_y_frames_hold_row(opts, state, now_m) || !live_scanner_y_frame_step_may_decide(opts, state)) {
        return 0;
    }
    /* What the stay's yield is for: the latest of the anchor, the last checked or unchecked frame and the open verdict's
       deadline, so a later one of them owes a yield of its own. */
    double mark_m = state->last_cc_sync_time_m;
    const double marks[] = {state->scan_y_content_m, state->scan_y_unchecked_m, state->scan_y_partial_until_m};
    for (size_t i = 0; i < sizeof marks / sizeof marks[0]; i++) {
        mark_m = marks[i] > mark_m ? marks[i] : mark_m;
    }
    /* The stay the yield is for: the landing epoch, which a row's landing and a landing forgotten both move, so a stay
       no row landing is in force for (the scan's start frequency, a placeholder row) is tracked too. A state with no
       scan owner has had neither: its stay is epoch 0. */
    const dsd_engine_scan_owner* owner =
        (const dsd_engine_scan_owner*)dsd_state_ext_get_const(state, DSD_STATE_EXT_ENGINE_TRUNK_SCAN);
    *out_epoch = owner ? owner->landing_epoch : 0U;
    *out_mark_ms = (int64_t)(mark_m * 1000.0);
    return !owner || owner->y_frame_yield_epoch != *out_epoch || owner->y_frame_yield_mark_ms != *out_mark_ms;
}

/* Checked content, or on a typed simplex row (@p typed) an admitted report @p owner has not seen yet, since the last
   boundary: the content time (only an admitted report's on a typed row), and the open verdict resolved. */
static void
live_scanner_y_note_checked(dsd_state* state, double now_m, dsd_engine_scan_owner* owner, int typed) {
    const int admitted = owner && owner->y_admitted_seq != owner->y_admitted_seen;
    state->scan_y_content_seen = state->scan_y_content_seq;
    if (!typed || admitted) {
        state->scan_y_content_m = now_m;
    }
    if (admitted) {
        owner->y_admitted_seen = owner->y_admitted_seq;
    }
    state->scan_y_partial_seen = state->scan_y_partial_seq;
    state->scan_y_partial_hold_ms = 0U;
    state->scan_y_partial_until_m = -1.0;
}

/* Whether the refusal @p owner holds for the typed simplex row on air still stands (issue #890): the refused
   transmission is the call active on its slot. Bound at the boundary of the refused report's own frame, every
   boundary asking, to that call's transmission_epoch, and only when that frame observed the slot's call (@p
   frame_observed: dsd_call_state_observation_seq() moved since the boundary before; a media refresh never moves it),
   so a report with no call of its own (an M17 LICH pair the CAN filter refused, before any link setup, while the
   decoder still refreshes the media of the call an earlier transmission left active) never binds to that call; dropped
   once the slot holds no active call (the transmission ended, or it was never a call the decoder tracks) or another
   transmission's call, so a later call keeps the open-verdict wait the -Y rule gives it. */
static int
live_scanner_y_refusal_stands(const dsd_state* state, dsd_engine_scan_owner* owner, int frame_observed) {
    if (!owner || owner->y_refused == 0U) {
        return 0;
    }
    dsd_call_snapshot call;
    const int active =
        dsd_call_state_get(state, owner->y_refused_slot, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE;
    if (owner->y_refused_epoch == 0U) {
        if (!active || !frame_observed) {
            owner->y_refused = 0U;
            return 0;
        }
        owner->y_refused_epoch = call.transmission_epoch;
    }
    if (!active || call.transmission_epoch != owner->y_refused_epoch) {
        owner->y_refused = 0U;
        owner->y_refused_epoch = 0U;
        return 0;
    }
    return 1;
}

/* An open verdict (PARTIAL) since the last boundary: the end of its hold, bounded by SCAN_QUIET_PENDING_MAX_MS. On a
   typed simplex row whose last report the policy refused (@p refused, issue #890) it holds nothing: the transmission
   it waits on is already known to be one the row may not hold on (an M17 packet under --no-data-calls, whose chunks
   each open a wait for the CRC at its end), while the quiet check still takes it as pending evidence. */
static void
live_scanner_y_note_partial(dsd_state* state, double now_m, int refused) {
    state->scan_y_partial_seen = state->scan_y_partial_seq;
    const uint32_t hold_ms = state->scan_y_partial_hold_ms < SCAN_QUIET_PENDING_MAX_MS ? state->scan_y_partial_hold_ms
                                                                                       : SCAN_QUIET_PENDING_MAX_MS;
    state->scan_y_partial_hold_ms = 0U;
    if (refused) {
        return;
    }
    const double until_m = now_m + (double)hold_ms / 1000.0;
    if (until_m > state->scan_y_partial_until_m) {
        state->scan_y_partial_until_m = until_m;
    }
}

/* What the frames since the last boundary noted, for the -Y step: checked content and an unchecked protocol's frame
   become their time (the frame's end), and a verdict still open (PARTIAL) the end of its hold, bounded by
   SCAN_QUIET_PENDING_MAX_MS. Proof dominates, as in dsd_engine_scan_quiet_note_evidence(): checked content resolves
   the open verdict, so the hold it started ends there, and a PARTIAL note of the same frame starts none. */
static void
live_scanner_y_note_frame_content(dsd_state* state, double now_m) {
    /* A typed simplex row holds on the activity the policy table admitted for it alone (issue #890,
       dsd_engine_scan_y_typed_activity()): its checked content still settles an open verdict, but only an
       admitted report becomes its content time. */
    const int typed = dsd_engine_scan_y_row_holds_on_admitted(state);
    dsd_engine_scan_owner* owner =
        typed ? DSD_STATE_EXT_GET_AS(dsd_engine_scan_owner, state, DSD_STATE_EXT_ENGINE_TRUNK_SCAN) : NULL;
    const int admitted = owner && owner->y_admitted_seq != owner->y_admitted_seen;
    /* A refusal binds to the call its own frame observed at this boundary, whatever that frame noted (a refused PROVEN
       frame resolves no open verdict here), or lapses: so it can never bind a later call. */
    int frame_observed = 0;
    if (owner) {
        const uint32_t seen[2] = {dsd_call_state_observation_seq(state, 0U), dsd_call_state_observation_seq(state, 1U)};
        frame_observed = seen[owner->y_refused_slot ? 1 : 0] != owner->y_call_obs_mark[owner->y_refused_slot ? 1 : 0];
        owner->y_call_obs_mark[0] = seen[0];
        owner->y_call_obs_mark[1] = seen[1];
    }
    const int refused = live_scanner_y_refusal_stands(state, owner, frame_observed);
    if (state->scan_y_content_seq == state->scan_y_content_seen
        && state->scan_y_partial_seq == state->scan_y_partial_seen
        && state->scan_y_unchecked_seq == state->scan_y_unchecked_seen && !admitted) {
        return;
    }
    if (state->scan_y_unchecked_seq != state->scan_y_unchecked_seen) {
        state->scan_y_unchecked_seen = state->scan_y_unchecked_seq;
        state->scan_y_unchecked_m = now_m;
    }
    if (state->scan_y_content_seq != state->scan_y_content_seen || admitted) {
        live_scanner_y_note_checked(state, now_m, typed ? owner : NULL, typed);
    }
    if (state->scan_y_partial_seq != state->scan_y_partial_seen) {
        live_scanner_y_note_partial(state, now_m, refused);
    }
}

/* The -Y frame-boundary step: the checked content the frame's gates noted becomes its time, then, when the rule says
   so, the loop ends and noCarrier() decides, with the pair it yielded for noted. */
static int
live_scanner_y_content_frame_yield(const dsd_opts* opts, dsd_state* state) {
    if (opts->scanner_mode != 1) {
        return 0; /* off -Y, the one compare */
    }
    /* One reading of the clock for the note and the judgement: the frame that just proved the call is no older than
       itself, so -t 0 keeps a call frame after frame. */
    const double now_m = dsd_decode_now_mono_s();
    live_scanner_y_note_frame_content(state, now_m);
    uint64_t epoch = 0U;
    int64_t mark_ms = 0;
    if (!live_scanner_y_frames_carry_nothing(opts, state, now_m, &epoch, &mark_ms)) {
        return 0;
    }
    dsd_engine_scan_owner* owner = dsd_engine_scan_owner_ensure(state);
    if (owner) {
        owner->y_frame_yield_epoch = epoch;
        owner->y_frame_yield_mark_ms = mark_ms;
    }
    return 1;
}

/* The reasons a frame boundary hands the receiver back to the outer loop, after the trunk scan's per-frame tick: a
   Signal search's turn, the receive policy, the voice gate, the per-visit cap and a -Y row's quiet result. Returns 1
   when the synced-frames loop ends there. */
static int
live_scanner_frame_boundary_yields(const dsd_opts* opts, dsd_state* state, int frame_dispatchable) {
    if (dsd_engine_signal_search_should_yield(opts, state)) {
        dsd_state_raise_input_interrupt(state, DSD_INTERRUPT_SEARCH);
        return 1;
    }
    if (live_scanner_receive_should_yield(opts, state)) {
        return 1;
    }
    if (opts->scanner_mode == 1 && opts->scan_voice_only == 1) {
        dsd_scan_voice_gate_tick(opts, state, frame_dispatchable, dsd_decode_now_mono_s());
        if (dsd_scan_voice_gate_should_step(opts, state, dsd_decode_now_mono_s())) {
            return 1;
        }
    }
    /* A busy legacy -Y row can keep syncing indefinitely. Maintain the visit clock
     * independently of the voice gate and return to noCarrier() when it expires. */
    dsd_engine_scan_visit_tick(opts, state, dsd_decode_now_mono_s());
    if (dsd_engine_scan_visit_expired(opts, state, dsd_decode_now_mono_s())) {
        /* noCarrier() owns the hop, and it only runs once this loop exits. Dropping sync is how
         * the voice-gate escape above hands control back, and the cap needs the same door: a
         * row that keeps syncing would otherwise never let the outer loop reach the step. */
        return 1;
    }
    /* A -Y row's quiet result (issue #834): a rejected sync no longer ends the check, so under syncs that keep coming
       (NXDN48 or dPMR noise) the -Y check is serviced at every frame boundary and the row steps here when it hands
       back, as after the hunt's hand-back: noCarrier() decides. */
    if (live_scanner_y_quiet_frame_yield(opts, state)) {
        return 1;
    }
    /* A -Y row whose frames carry no checked content leaves at its hangtime (issue #834 item 3), with skip-silent on or
       off: noise that keeps passing a sync word (NXDN48) would otherwise hold it for good. */
    return live_scanner_y_content_frame_yield(opts, state);
}

static void
live_scanner_process_synced_frames(dsd_opts* opts, dsd_state* state, dsd_engine_slicer_threshold_cache* threshold_cache,
                                   uint64_t* frame_tune_generation) {
    while (state->synctype != DSD_SYNC_NONE) {
        /* A manual tune that timed out has settled (issue #671): an untyped -Y row's landing, or any tune's late
           failure. The reception ends before another frame decodes, so the outer pass settles it
           (dsd_engine_scan_untyped_poll(): a row commits under the boundary, then its keys; a failure puts the cached
           centre back and says so) and the hunt finds the frame again under what is now true. A carrier that keeps sync
           (a control channel) would otherwise go on decoding under the frequency that failed. Two loads while no tune is
           noted. */
        if (dsd_engine_manual_tune_settled_ready()) {
            live_scanner_quiet_pending_reset(opts, state);
            state->synctype = DSD_SYNC_NONE;
            break;
        }
        if (!dsd_engine_channel_scan_service_sync(opts, state)) {
            live_scanner_quiet_pending_reset(opts, state);
            break;
        }
        /* processFrame() runs under the tick guard: nothing below it may pump
         * controls, since a guarded command apply would self-deadlock (#554). */
        p25_sm_tick_guard_enter();
        const int frame_dispatchable = live_scanner_dispatch_synced_frame_locked(opts, state, frame_tune_generation);
        p25_sm_tick_guard_leave();
        if (state->input_interrupt_reason == DSD_INTERRUPT_STREAM_GAP) {
            /* Finish the cut frame before resetting, but retire its state before any trunk or scan tick can use it.
             * Keep the interrupted flag for the outer loop so it does not run a second carrier-loss boundary. */
            state->input_interrupt_reason = DSD_INTERRUPT_NONE;
            dsd_engine_carrier_boundary(opts, state, DSD_CARRIER_BOUNDARY_STREAM_GAP, 0);
            state->synctype = DSD_SYNC_NONE;
            break;
        }
        /* A trunk-scan target's quiet check is serviced at every frame boundary too (issue #834 R1): under syncs its
           protocol's gate rejects the hunts stay too short to reach their 300-symbol service. The per-frame tick then
           decides as at any tick. One load with skip-silent off. */
        if (opts->scan_skip_silent) {
            live_scanner_trunk_quiet_frame_service(opts, state);
        }
        /* A P25 watchdog beat's tick, between frames, on this thread (p25_sm_watchdog_service()): a carrier that keeps
           sync never reaches the main pass's tick or the hunt's checkpoint for long. */
        (void)p25_sm_watchdog_service(opts, state);
        dsd_trunk_scan_hook_tick(opts, state);
        if (live_scanner_frame_boundary_yields(opts, state, frame_dispatchable)) {
            state->synctype = DSD_SYNC_NONE;
            break;
        }
        dsd_runtime_pump_controls(opts, state);
        if (live_scanner_frames_stop_before_hunt(state)) {
            live_scanner_quiet_pending_reset(opts, state);
            state->synctype = DSD_SYNC_NONE;
            break;
        }
        if (!dsd_engine_channel_scan_service_sync(opts, state)) {
            live_scanner_quiet_pending_reset(opts, state);
            break;
        }
        /* Refresh after controls, even with the voice gate off: continuous sync
         * keeps moving the legacy hangtime anchor throughout this inner loop. */
        dsd_engine_scan_y_timing_tick(opts, state, dsd_decode_now_mono_s(), dsd_decode_now_realtime_s());
        if (frame_tune_generation) {
            *frame_tune_generation = dsd_trunk_tuning_generation();
        }
        state->synctype = live_scanner_frame_sync(opts, state);
        (void)dsd_engine_slicer_thresholds_refresh(state, threshold_cache);
    }
}

void
dsd_engine_test_process_synced_frames(dsd_opts* opts, dsd_state* state) {
    dsd_engine_slicer_threshold_cache cache;
    dsd_engine_slicer_threshold_cache_init(&cache);
    uint64_t frame_tune_generation = dsd_trunk_tuning_generation();
    live_scanner_process_synced_frames(opts, state, &cache, &frame_tune_generation);
}

/* Whether the input that ended still runs, closed: a command pumped since it ended (in the synced-frames loop, say) may
   have replaced it, and the fallback never replaces the input chosen then. */
static int
dsd_engine_ended_input_runs(const dsd_opts* opts) {
    switch (opts->audio_in_type) {
        case AUDIO_IN_WAV: return opts->audio_in_file == NULL;
        case AUDIO_IN_TCP: return opts->tcp_in_ctx == NULL;
        case AUDIO_IN_SYMBOL_BIN: return opts->symbolfile == NULL;
        default: return 0;
    }
}

/* The file or TCP input ended (state->input_fallback_pending, which the symbol reader sets): the session goes on with
   the configured Pulse input, switched to here between frames and under the tick guard, as a menu switch is (issue
   #634). The session ends when Pulse does not open, as it did when the reader opened Pulse itself: returns -1 then. A
   rigctl peer that comes to demodulate the input with the switch (a symbol replay ended: symbols are not the peer's
   audio) is asked for the session's width, as at start and as a command's switch onto audio input asks it (issue
   #621); one that demodulated the file or TCP stream already runs the request in force. */
static int
dsd_engine_input_fallback(dsd_opts* opts, dsd_state* state) {
    if (!state->input_fallback_pending) {
        return 0;
    }
    state->input_fallback_pending = 0;
    if (!dsd_engine_ended_input_runs(opts)) {
        return 0;
    }
    /* A new input is a new receiver (issue #522): the tone the file or TCP stream carried does
       not describe live Pulse audio, which at the same rate nothing else would tell the tap. */
    dsd_analog_rx_reset(state);
    dsd_audio_input_request request;
    DSD_MEMSET(&request, 0, sizeof request);
    request.kind = DSD_AUDIO_INPUT_PULSE;
    request.path = NULL;
    request.tcp_sockfd = DSD_INVALID_SOCKET;
    const int peer_before = dsd_opts_rigctl_peer_demodulates(opts);
    /* The output follows Pulse under the guard too: the watchdog may flush audio into the stream a reconfigure
       closes. So does the width asked of a new peer: the watchdog's retunes use the same peer record, and the guard is
       not re-entrant. */
    p25_sm_tick_guard_enter();
    const int switched = dsd_audio_switch_input(opts, state, &request);
    const int output_failed =
        switched == DSD_AUDIO_INPUT_SWITCHED && dsd_audio_reconfigure_output_for_input_policy(opts) != 0;
    if (switched == DSD_AUDIO_INPUT_SWITCHED && !output_failed) {
        if (!peer_before) {
            dsd_engine_rigctl_ask_session_passband(opts, state);
        }
        dsd_engine_note_input_replaced(state);
    }
    p25_sm_tick_guard_leave();
    if (switched != DSD_AUDIO_INPUT_SWITCHED || output_failed) {
        dsd_request_shutdown(opts, state);
        return -1;
    }
    return 0;
}

void
dsd_engine_note_input_replaced(dsd_state* state) {
    if (!state) {
        return;
    }
    /* The replaced device's tune requests go with it, as at the start of a run: none can gate the new input's frames,
       nothing will roll a failed one back, and a late completion of one is a stale ID the tuning layer ignores. A tune
       recovery gives the new device from here on is its own and is kept (issue #703). */
    dsd_trunk_tuning_requests_reset();
    state->input_boundary = DSD_INPUT_BOUNDARY_REPLACED;
    /* Another input moves the tuning now, at the commit, so a command later in the same drain reads it moved before the
       engine's boundary runs (issue #903). */
    dsd_state_note_tuning_change(state);
}

void
dsd_engine_note_input_restored(dsd_state* state) {
    if (!state) {
        return;
    }
    dsd_trunk_tuning_requests_reset();
    /* The stream was still cut, so the boundary runs; but the input is back on its own endpoint (issue #903): unless a
       replacement is pending too, the boundary is a restored one, which keeps the tuning. */
    if (state->input_boundary == 0) {
        state->input_boundary = DSD_INPUT_BOUNDARY_RESTORED;
    }
}

/* The stream the decoder read was replaced (state->input_boundary, issue #634): noCarrier() has ended the reception,
   and every call it ended as a fade, which the next transmission could resume, ends as a teardown instead, since
   nothing the new stream carries continues it. Nor does the hunt or the symbol grid carry the old stream into it: its
   acquisition proof, votes, history and slicer windows go, as at a scan row boundary
   (dsd_frame_sync_reset_acquisition()), and so do the matched filter's history and the raw samples its seam would
   replay, as at the start of a run (issue #444). */
static void
dsd_engine_end_input_boundary(dsd_opts* opts, dsd_state* state) {
    if (!state->input_boundary) {
        return;
    }
    state->input_boundary = 0;
    no_carrier_finalize_canonical_calls(opts, state, 1);
    dsd_frame_sync_reset_acquisition(opts, state, !dsd_trunk_scan_owns_tuner(opts, state));
    init_rrc_filter_memory();
    dsd_symbol_matched_filter_reset(state);
    if (!dsd_trunk_scan_owns_tuner(opts, state)) {
        /* This pass's startup tick ran with the switch pending and unarmed both windows: arm them on the new input now,
           before a silent one's read waits for a timer nothing started (issue #703). */
        p25_sm_tick_guard_enter();
        dsd_engine_cold_start_tick_locked(opts, state);
        p25_sm_tick_guard_leave();
    }
}

void
dsd_engine_tetra_trunk_tick_locked(dsd_opts* opts, dsd_state* state) {
    if (opts && state && opts->frame_tetra == 1 && !dsd_trunk_scan_owns_tuner(opts, state)) {
        tetra_sm_tick(opts, state);
    }
}

/* One pass of the live loop: the interruption the last pass left, the command pump and the ticks, noCarrier() unless
   an interruption ended the pass, then a frame-sync hunt and the frames it found. */
static void
live_scanner_main_pass(dsd_opts* opts, dsd_state* state, dsd_engine_slicer_threshold_cache* threshold_cache) {
    /* A hunt read that left a silent input's wait for a queued command (issue #634), or a radio read that gave way
       to one while the device has no stream (issue #518 D4, DSD_INTERRUPT_YIELD), ended no reception: the pump
       below applies the command, and unless it replaced the input the pass resumes without noCarrier(). A scan's
       idle hunt read (issue #834, DSD_INTERRUPT_SCAN_IDLE) ended the pass as dead air does: noCarrier() runs, and
       with it the scan's step. */
    const int interrupt_reason = state->input_interrupt_reason;
    const int input_interrupted = state->input_interrupted;
    const int interrupted = input_interrupted && interrupt_reason != DSD_INTERRUPT_SCAN_IDLE;
    dsd_state_consume_input_interrupt(state);
    if (input_interrupted) {
        /* What was being received was cut: the NAC its Phase 1 NIDs established says nothing of what follows. */
        dsd_state_forget_p25p1_carrier_nac(state);
    }
    if (interrupt_reason == DSD_INTERRUPT_STREAM_GAP) {
        /* A gap in the radio stream cut what was being decoded (issue #518 D5): reset it here, outside the frame
           the gap ended, before anything this pass may wait on (a pending scan tune). The boundary takes the tick
           guard. */
        dsd_engine_carrier_boundary(opts, state, DSD_CARRIER_BOUNDARY_STREAM_GAP, 0);
    }
    if (dsd_engine_input_fallback(opts, state) != 0) {
        return;
    }
    dsd_runtime_pump_controls(opts, state);
    /* A receiver channel the decoder committed gets its squelch gate once the receiver is on it, a new analog one
       closed until then (issue #899): with none due, a branch on what the decoder knows. */
    dsd_engine_receiver_gate_settle(opts, state, 0);
    /* A manual tune that timed out lands or fails late (issue #671): two loads while none is pending. An untyped
       -Y step's row commits as it lands. */
    (void)dsd_engine_scan_untyped_poll(opts, state);
    /* An interrupted idle read skips noCarrier(), but a stalled NFM call still expires. */
    dsd_engine_analog_call_tick(opts, state);
    if (dsd_engine_signal_search_tick(opts, state)) {
        dsd_sleep_ms(2);
        return;
    }
    p25_sm_try_tick(opts, state);
    if (!dsd_trunk_scan_owns_tuner(opts, state) && p25_sm_tick_guard_try_enter()) {
        dsd_engine_cold_start_tick_locked(opts, state);
        dsd_engine_tetra_trunk_tick_locked(opts, state);
        edacs_trunk_tick(opts, state);
        p25_sm_tick_guard_leave();
    }
    if (opts->scan_skip_silent) {
        /* This pass's tick is the trunk scan's engine service for its quiet check (issue #834). */
        dsd_engine_trunk_scan_quiet_service_pass(state);
    }
    dsd_trunk_scan_hook_tick(opts, state);
    dsd_scan_voice_gate_tick(opts, state, 0, dsd_decode_now_mono_s());
    dsd_engine_scan_visit_tick(opts, state, dsd_decode_now_mono_s());
    dsd_runtime_pump_controls(opts, state);

    if (dsd_engine_channel_scan_pending(opts, state)) {
        dsd_engine_scan_y_timing_tick(opts, state, dsd_decode_now_mono_s(), dsd_decode_now_realtime_s());
        dsd_sleep_ms(1);
        return;
    }
    if (!interrupted || state->input_boundary) {
        if (state->input_boundary) {
            /* The stream the decoder read was replaced: the carrier boundary, before noCarrier(), which keeps a
               trunking session's recent voice channel as a fade would want it (issue #575). */
            dsd_engine_carrier_boundary(opts, state, DSD_CARRIER_BOUNDARY_INPUT_SWITCH, 0);
        }
        noCarrier(opts, state);
        dsd_engine_end_input_boundary(opts, state);
    }
    if (dsd_engine_channel_scan_pending(opts, state)) {
        dsd_engine_scan_y_timing_tick(opts, state, dsd_decode_now_mono_s(), dsd_decode_now_realtime_s());
        dsd_sleep_ms(1);
        return;
    }
    /* noCarrier and pending-row commits can replace the visit anchors. Publish
     * the incoming visit before getFrameSync starts emitting its snapshots. */
    dsd_engine_scan_y_timing_tick(opts, state, dsd_decode_now_mono_s(), dsd_decode_now_realtime_s());
    if (p25_sm_tick_tunes_in_flight()) {
        /* The hand-back's interruption stands while it waits: nothing was lost, so no no-carrier pass runs. */
        state->input_interrupted = 1;
        dsd_sleep_ms(1);
        return;
    }
    uint64_t frame_tune_generation = dsd_trunk_tuning_generation();
    state->synctype = live_scanner_frame_sync(opts, state);
    (void)dsd_engine_slicer_thresholds_refresh(state, threshold_cache);
    live_scanner_process_synced_frames(opts, state, threshold_cache, &frame_tune_generation);
}

static void
live_scanner_main_loop(dsd_opts* opts, dsd_state* state) {
    dsd_engine_slicer_threshold_cache threshold_cache;
    dsd_engine_slicer_threshold_cache_init(&threshold_cache);
    /* The first pass processes the input (issue #1024): a Stop the start hook honoured runs none. */
    while (!dsd_exitflag_load()) {
        dsd_input_processing_note_started();
        live_scanner_main_pass(opts, state, &threshold_cache);
    }
}

void
dsd_engine_test_live_scanner_run(dsd_opts* opts, dsd_state* state, int max_passes) {
    dsd_engine_slicer_threshold_cache threshold_cache;
    dsd_engine_slicer_threshold_cache_init(&threshold_cache);
    for (int pass = 0; pass < max_passes && !dsd_exitflag_load(); pass++) {
        live_scanner_main_pass(opts, state, &threshold_cache);
    }
}

/* Where a run got to: decoding (its input open and its frontends started, so it may publish what it decodes) and,
 * apart, whether a start hook ran, which only then has a stop hook to pair with. An embedder can attach telemetry
 * without a start hook, so the final publish follows the first, not the second. */
typedef struct {
    int decoding;
    int hook_started;
    /* Whether the run's outputs are open (engine_activate_outputs()): apart from the two above, since a start hook that
       succeeded can still have asked the run to stop. */
    int outputs_active;
} dsd_engine_run_started;

static dsd_engine_test_outputs_observer s_outputs_observer;
static void* s_outputs_observer_context;
static unsigned s_outputs_activations;

void
dsd_engine_test_set_outputs_observer(dsd_engine_test_outputs_observer fn, void* context) {
    s_outputs_observer = fn;
    s_outputs_observer_context = context;
}

unsigned
dsd_engine_test_outputs_activations(void) {
    return s_outputs_activations;
}

/* Every output the session names, opened and created once the run has passed every start step (issue #1023): the
 * folders, the recording journal, the recordings, the symbol capture, then the text logs the set-up staged
 * (staged_text.h), written in order, and one publish so the frontends show what opened, with one toast for the
 * outputs that did not (each opener has logged why, once). Never while the exit flag is set: a start that a stop
 * overtook, or that a start hook refused, touches no output. Once begun, the opening is one step a stop does not
 * interrupt: everything opens and every staged record is written, and a stop that arrived meanwhile ends the run right
 * after (the live loop and the M17 modes read the flag before their first frame, playback's readiness answers
 * STOPPED). An open that waits (a FIFO's open waits for its reader) is ended by a second interrupt signal, which ends
 * the process (dsd_engine_signal_handler()). Decoder thread, once a run. */
static void
engine_activate_outputs(dsd_opts* opts, dsd_state* state, dsd_engine_run_started* lifecycle_started) {
    if (lifecycle_started->outputs_active || dsd_exitflag_load()) {
        return;
    }
    lifecycle_started->outputs_active = 1;
    engine_output_failures failures = {0, {0}};
    engine_create_output_folders(opts, &failures);
    if (dsd_wav_journal_open(opts->wav_journal_file) != 0) {
        engine_output_failed(&failures, opts->wav_journal_file);
    }
    open_recording_outputs_if_needed(opts, state, &failures);
    open_requested_symbol_capture(opts, state, &failures);
    dsd_staged_text_activate(opts);
    engine_toast_output_failures(state, &failures);
    dsd_telemetry_publish_both_and_redraw(opts, state);
    s_outputs_activations++;
    if (s_outputs_observer != NULL) {
        s_outputs_observer(opts, state, s_outputs_observer_context);
    }
}

/* Whether the lifecycle start also opens the run's outputs, or the mode does so itself at a later point. */
typedef enum {
    ENGINE_START_ACTIVATES_OUTPUTS = 0,
    ENGINE_START_DEFERS_OUTPUTS = 1,
} engine_start_outputs;

/* The run starts decoding: the frontends' start hook first, when there is one. A failed start leaves the run unstarted:
 * no lifecycle publish and no stop hook. A start that succeeded opens the run's outputs here, unless @p outputs defers
 * them to the mode. */
static int
dsd_engine_lifecycle_start_if_needed(dsd_opts* opts, dsd_state* state, const dsd_engine_lifecycle_hooks* hooks,
                                     dsd_engine_run_started* lifecycle_started, engine_start_outputs outputs) {
    if (!lifecycle_started || lifecycle_started->decoding) {
        return 0;
    }
    if (hooks && hooks->start) {
        if (hooks->start(opts, state, hooks->context) != 0) {
            return -1;
        }
        lifecycle_started->hook_started = 1;
    }
    lifecycle_started->decoding = 1;
    dsd_managed_session_running(1); /* a file a command or a scan loads from here on is never waited for */
    if (outputs == ENGINE_START_ACTIVATES_OUTPUTS) {
        engine_activate_outputs(opts, state, lifecycle_started);
    }
    return 0;
}

static int
liveScanner(dsd_opts* opts, dsd_state* state, const dsd_engine_lifecycle_hooks* hooks,
            dsd_engine_run_started* lifecycle_started) {
    if (!opts || !state) {
        return -1;
    }
    (void)live_scanner_apply_audio_gain(opts);
#ifdef USE_RADIO
    const int rtl = live_scanner_start_rtl_if_needed(opts, state);
    if (rtl != 0) {
        /* A stop while the receiver set up: nothing of the session starts. */
        return rtl < 0 ? -1 : 0;
    }
#endif
    if (live_scanner_open_audio_if_needed(opts, state) != 0) {
        return -1;
    }
    /* The input is open, so the peer of an audio input is the one that demodulates it: ask it for the width the
       session's analog monitor runs (issue #621), before the lifecycle starts the frontends and before the P25
       watchdog starts, whose retunes use the same peer record. */
    dsd_engine_rigctl_ask_session_passband(opts, state);
    if (live_scanner_start_trunk_scan_if_needed(opts, state) != 0) {
        return -1;
    }

    live_scanner_emit_start_history(state);
    live_scanner_emit_start_log_if_enabled(opts, state);
    if (dsd_frame_log_enabled(opts)) {
        dsd_frame_logf(opts, "DSD-neo frame logging initialized");
    }

    if (dsd_engine_lifecycle_start_if_needed(opts, state, hooks, lifecycle_started, ENGINE_START_ACTIVATES_OUTPUTS)
        != 0) {
        return -1;
    }
    p25_sm_watchdog_start(opts, state);
    live_scanner_main_loop(opts, state);
    p25_sm_watchdog_stop();
    dsd_engine_signal_search_shutdown(opts, state);
    return 0;
}

static void
dsd_engine_cleanup_codec2(dsd_state* state) {
#ifdef USE_CODEC2
    if (state->codec2_1600) {
        codec2_destroy(state->codec2_1600);
        state->codec2_1600 = NULL;
    }
    if (state->codec2_3200) {
        codec2_destroy(state->codec2_3200);
        state->codec2_3200 = NULL;
    }
#else
    UNUSED(state);
#endif
}

static void
dsd_engine_cleanup_watchdog_snapshots(dsd_opts* opts, dsd_state* state) {
    dsd_event_sync_slot(opts, state, 0);
    dsd_event_sync_slot(opts, state, 1);
}

/* Commit the session's last calls: end the slots as sync loss, commit their rows, and retire the VOICE_END alerts held
   for a reacquisition that can no longer happen. Repeating it finds nothing left to do. */
static void
dsd_engine_finalize_calls(dsd_opts* opts, dsd_state* state) {
    dsd_engine_analog_call_end(opts, state);
    dsd_engine_cleanup_watchdog_snapshots(opts, state);
    noCarrier(opts, state);
    dsd_engine_cleanup_watchdog_snapshots(opts, state);
    // noCarrier() ended the slots as sync loss, so their VOICE_END alerts are being held against
    // a reacquisition that can no longer happen. Retire them now, after the pass above has
    // committed the rows and before audio output closes, or the last transmission of the session
    // ends silently. Deliberately not inside the snapshot helper: its first call above runs while
    // calls may still be active.
    dsd_event_flush_pending_alerts(opts, state);
}

static void
dsd_engine_cleanup_close_wavs(dsd_opts* opts, dsd_state* state) {
    if (opts->static_wav_file == 0) {
        if (opts->wav_out_f != NULL) {
            opts->wav_out_f = close_and_publish_call_wav(opts->wav_out_f, opts, state, 0, opts->wav_out_file,
                                                         opts->wav_out_dir, opts->wav_out_open_time);
        }
        if (opts->wav_out_fR != NULL) {
            opts->wav_out_fR = close_and_publish_call_wav(opts->wav_out_fR, opts, state, 1, opts->wav_out_fileR,
                                                          opts->wav_out_dir, opts->wav_out_open_timeR);
        }
        return;
    }

    if (opts->wav_out_f != NULL) {
        opts->wav_out_f = close_wav_file(opts->wav_out_f);
    }
    if (opts->wav_out_fR != NULL) {
        opts->wav_out_fR = close_wav_file(opts->wav_out_fR);
    }
}

static void
dsd_engine_cleanup_close_radio(dsd_opts* opts, dsd_state* state) {
#ifdef USE_RADIO
    if (opts->rtl_started == 1 && state->rtl_ctx) {
        rtl_stream_stop(state->rtl_ctx);
        rtl_stream_destroy(state->rtl_ctx);
        state->rtl_ctx = NULL;
    }
    /* The replay centre goes with the stream (issue #575), as at app-control's stop. */
    dsd_opts_forget_iq_replay_center(opts);
#else
    UNUSED(opts);
    UNUSED(state);
#endif
}

static void
dsd_engine_cleanup_close_net(dsd_opts* opts) {
    /* Each closed socket is marked closed: a host that runs another session on these options would otherwise close
       a number the system has handed to a new socket (a UDP output change closes the sockets it replaces). */
    if (opts->udp_sockfd != DSD_INVALID_SOCKET) {
        dsd_socket_close(opts->udp_sockfd);
        opts->udp_sockfd = DSD_INVALID_SOCKET;
    }
    if (opts->udp_sockfdA != DSD_INVALID_SOCKET) {
        dsd_socket_close(opts->udp_sockfdA);
        opts->udp_sockfdA = DSD_INVALID_SOCKET;
    }
    /* The M17 sockets come from the M17 UDP backend (m17_str_prepare(), m17_pkt_prepare(), m17_ip_receiver_open()),
       so its close hook releases them, as the sessions' own release does. */
    if (opts->m17_udp_sock != DSD_INVALID_SOCKET) {
        (void)dsd_m17_udp_hook_close(opts->m17_udp_sock);
        opts->m17_udp_sock = DSD_INVALID_SOCKET;
    }
    if (opts->m17_ip_rx_sock != DSD_INVALID_SOCKET) {
        (void)dsd_m17_udp_hook_close(opts->m17_ip_rx_sock);
        opts->m17_ip_rx_sock = DSD_INVALID_SOCKET;
    }
    if (opts->udp_in_ctx) {
        udp_input_stop(opts);
    }
}

static void
dsd_engine_cleanup_close_mbe(dsd_opts* opts, dsd_state* state) {
    if (opts->mbe_out_f != NULL) {
        closeMbeOutFile(opts, state);
    }
    if (opts->mbe_out_fR != NULL) {
        closeMbeOutFileR(opts, state);
    }
}

/* The session's output files other than the WAVs dsd_engine_cleanup_close_wavs() closes: the raw WAV (-6) and symbol
   capture (-c) the options open, and the frame log, P25 SM log and MBE files the run opens. */
static void
dsd_engine_cleanup_close_output_files(dsd_opts* opts, dsd_state* state) {
    if (opts->wav_out_raw != NULL) {
        opts->wav_out_raw = close_wav_file(opts->wav_out_raw);
    }
    closeSymbolOutFile(opts, state);
    dsd_frame_log_close(opts);
    dsd_p25_sm_log_close(opts);
    dsd_engine_cleanup_close_mbe(opts, state);
}

void
dsd_engine_release_outputs(dsd_opts* opts, dsd_state* state) {
    if (!opts || !state) {
        return;
    }
    dsd_managed_session_end();
    engine_forget_output_requests(opts);
    dsd_engine_cleanup_close_wavs(opts, state);
    /* As in dsd_engine_cleanup(): no visit tag outlives the last recording close (issue #809). */
    dsd_signal_search_visit_clear();
    dsd_engine_cleanup_close_output_files(opts, state);
}

static void
dsd_engine_cleanup_print_stats(dsd_state* state) {
    LOG_INFO("NOTICE: \n");
    if (state->debug_mode == 1) {
        const uint64_t* start_ms = DSD_STATE_EXT_GET_AS(uint64_t, state, DSD_STATE_EXT_ENGINE_START_MS);
        if (start_ms) {
            uint64_t elapsed_ms = dsd_realtime_mono_ms() - *start_ms;
            LOG_INFO("NOTICE: Runtime: %llu ms\n", (unsigned long long)elapsed_ms);
        }
    }
    /* Both slots: a two-slot decoder counts its second slot's corrections apart (issue #729). */
    LOG_INFO("NOTICE: Total audio errors: %llu\n",
             (unsigned long long)(state->debug_audio_errors + state->debug_audio_errorsR));
    if (state->debug_audio_errorsR != 0) {
        LOG_INFO("NOTICE: Audio errors by slot: %llu / %llu\n", (unsigned long long)state->debug_audio_errors,
                 (unsigned long long)state->debug_audio_errorsR);
    }
    LOG_INFO("NOTICE: Total header errors: %i\n", state->debug_header_errors);
    LOG_INFO("NOTICE: Total irrecoverable header errors: %i\n", state->debug_header_critical_errors);
    LOG_INFO("NOTICE: Exiting.\n");
}

/* The last try to write a talkgroup list another program held up, with the session's own list back in force. */
static void
engine_save_owed_group_list(dsd_state* state) {
    char path[sizeof(((dsd_opts*)0)->group_in_file)];
    const char* owed = dsd_tg_policy_owed_path(state);
    if (owed == NULL) {
        return;
    }
    DSD_SNPRINTF(path, sizeof path, "%s", owed);
    const int rc = dsd_tg_policy_save_owed(state);
    if (rc == DSD_TG_POLICY_WRITE_OWED || rc == DSD_TG_POLICY_WRITE_REFUSED) {
        LOG_WARN("WARNING: Talkgroup changes of this session were not saved: '%s' is %s.\n", path,
                 dsd_managed_refusal());
    } else if (rc != 0) {
        LOG_WARN("WARNING: Talkgroup changes of this session were not saved: '%s' %s.\n", path,
                 rc == DSD_TG_POLICY_WRITE_CHANGED ? "changed on disk" : "could not be written");
    }
}

/* dsd_engine_cleanup(), with the exit autosave only when @p run_processed (autosave_user_config()). */
static void
engine_cleanup(dsd_opts* opts, dsd_state* state, int run_processed) {
    if (!opts || !state) {
        return;
    }

    dsd_exitflag_store(1);
    dsd_managed_session_running(0);

    // Under trunk scan each target owns a channel map and its ledgers, so the coordinator logs one
    // summary per target from its snapshots as it shuts down. A paused scan's targets are in their
    // snapshots too, and the live ledgers are the manual session's own (issue #671).
    const int log_session_ledgers = !dsd_trunk_scan_owns_tuner(opts, state);
    if (log_session_ledgers) {
        nxdn_trunk_diag_log_summary(opts, state);
    }
    dsd_engine_cleanup_codec2(state);
    dsd_engine_finalize_calls(opts, state);
    dsd_engine_cleanup_close_wavs(opts, state);
    /* The session's last recordings are closed: a search the session ended under kept its last visit's tag for them
       (dsd_engine_signal_search_shutdown()), and nothing is received after them (issue #809). */
    dsd_signal_search_visit_clear();
    /* After the last recordings closed: those no row will claim now are unlinked (issue #708). */
    dsd_wav_journal_close();
    dsd_engine_cleanup_close_output_files(opts, state);
    dsd_engine_cleanup_close_radio(opts, state);
    /* The upload queue is drained only now. An end that is not the user's stop waits for every queued upload, with no
       bound, and that wait used to come first: the receiver kept streaming behind it, and a host that ends its process
       soon after the stop (the Android app's teardown) never reached the receiver's close, which is what powers the
       dongle down (issue #979). The journal's records and the session's files are final before the receiver's close,
       as they were. The upload worker needs none of them: it reads its jobs' recordings, which are closed, and its own
       copies of their data. */
    dsd_rdio_upload_shutdown();
    dsd_engine_cleanup_close_net(opts);
    /* The final call snapshots are taken: a session that ended during a Signal search visit gets its own P25 site back
       now, so the band plan export below never writes a visited system's IDEN tables (issue #804). */
    dsd_engine_signal_search_release_site(opts, state);
    /* The DMR Tier III ledger is the session's again only now: a Signal search visit's site was installed until the
       release above (discussion #900 F1). */
    if (log_session_ledgers) {
        dmr_t3_missing_log_summary(state);
    }
    /* Before the scan coordinator goes: the parked targets' IDEN tables live in its snapshots. Only a run that processed
       its input replaces the export (issue #1023): a start that failed has learned nothing, and its rows would be an
       import or an earlier session's. The exporter reports a failure or an empty plan itself. */
    if (run_processed && opts->p25_bandplan_export_file[0] != '\0') {
        const int rows = dsd_engine_p25_bandplan_export(opts, state, opts->p25_bandplan_export_file);
        if (rows > 0) {
            LOG_INFO("NOTICE: Exported %d P25 band plan rows to %s\n", rows, opts->p25_bandplan_export_file);
        }
    }
    dsd_engine_signal_search_shutdown(opts, state);
    dsd_engine_trunk_scan_shutdown(opts, state);
    dsd_engine_channel_scan_leave(opts, state);
    engine_save_owed_group_list(state);
    /* Only now: what the scans leave behind on the receiver is put back through it. */
    if (opts->rigctl_sockfd != DSD_INVALID_SOCKET) {
        dsd_socket_close(opts->rigctl_sockfd);
        opts->rigctl_sockfd = DSD_INVALID_SOCKET;
    }
    autosave_user_config(opts, state, run_processed);
    dsd_engine_cleanup_print_stats(state);

    closeAudioOutput(opts);
    closeAudioInDevice(opts);
    dsd_audio_cleanup();

    /* A stopped decoder hears nothing: the next session starts with no received tone. */
    dsd_analog_rx_reset(state);
    /* M17's session state goes with the extensions it belongs to. */
    m17_end_session(state);
    dsd_state_ext_free_all(state);
    dsd_socket_cleanup();
    dsd_managed_session_end(); /* the last use of a file was above */
}

void
dsd_engine_cleanup(dsd_opts* opts, dsd_state* state) {
    engine_cleanup(opts, state, 1);
    /* A host that runs its own session ends it here: its requests go with it, as a run's do (engine_run_session()),
       so a -c it asked for is not opened, and its file truncated, by a later run on the same options. */
    if (opts) {
        engine_forget_output_requests(opts);
    }
}

static void
dsd_engine_run_record_start_time_if_debug(dsd_state* state) {
    if (state->debug_mode != 1) {
        return;
    }
    uint64_t* start_ms = (uint64_t*)malloc(sizeof(*start_ms));
    if (start_ms) {
        *start_ms = dsd_realtime_mono_ms();
        (void)dsd_state_ext_set(state, DSD_STATE_EXT_ENGINE_START_MS, start_ms, free);
    }
}

static void
dsd_engine_run_install_hooks(void) {
    dsd_engine_frame_sync_hooks_install();
    dsd_engine_trunk_tuning_hooks_install();
    dsd_engine_rtl_stream_io_hooks_install();
    dsd_engine_rtl_stream_metrics_hooks_install();
    dsd_engine_rigctl_query_hooks_install();
    dsd_engine_net_audio_input_hooks_install();
    dsd_engine_udp_audio_hooks_install();
    dsd_engine_m17_udp_hooks_install();
    dsd_engine_p25_optional_hooks_install();
    /* The scan scope's resume settles the receiver's squelch gate through the engine (issue #899). */
    dsd_receiver_gate_settle_hook_set(dsd_engine_receiver_gate_settle_now);
}

/* Embedded in a host process (Android service, GUI shell), the library must not steal the process signal dispositions;
 * the host drives shutdown with dsd_request_shutdown() instead. */
static void
dsd_engine_install_signal_handlers(void) {
    if (!engine_signal_handlers_enabled()) {
        return;
    }
    signal(SIGINT, dsd_engine_signal_handler);
    signal(SIGTERM, dsd_engine_signal_handler);
#ifdef SIGHUP
    /* A hangup (the terminal closed, an SSH session dropped) ends the session as SIGINT does, so the per-call
       recordings and the call in progress are finalized rather than left behind (issue #637). A hangup the session
       started ignoring (nohup) stays ignored. */
    if (signal(SIGHUP, dsd_engine_signal_handler) == SIG_IGN) {
        signal(SIGHUP, SIG_IGN);
    }
#endif
#ifdef SIGPIPE
    /* A reader that goes away (`-o - | head`, a closed log pipe, a dropped socket) costs that output an error return,
       never the process: decoding, recording and trunk following carry on, and a shutdown still finalizes the WAV
       headers (issue #659). No child process is ever started, so nothing inherits this. */
    signal(SIGPIPE, SIG_IGN);
#endif
}

static int
dsd_engine_run_common_setup(dsd_opts* opts, dsd_state* state, int* early_exit) {
    if (!opts || !state || !early_exit) {
        return -1;
    }
    if (opts->trunk_scan_enabled == 1 && opts->scanner_mode == 1) {
        LOG_ERROR("Trunk scan cannot be combined with conventional -Y scanner mode.\n");
        return -1;
    }
    /* The UDP retune listener tunes the front end directly, behind the trunk-scan coordinator, which owns the tuner and
       refuses a manual tune: a datagram would move the receiver under the parked target and record another channel's
       traffic into that target's state. */
    if (opts->trunk_scan_enabled == 1 && opts->rtl_udp_port != 0) {
        LOG_WARN(
            "WARNING: --rtl-udp-control is off under --trunk-scan, which owns the tuner; UDP port %d not opened.\n",
            opts->rtl_udp_port);
        opts->rtl_udp_port = 0;
    }
    if (import_trunking_csvs_if_needed(opts, state) != 0) {
        return -1;
    }
    /* A run's recording failures are its own: the status a frontend shows starts clean (issue #708), the journal's
       included, with nothing opened. The journal opens when the run starts, before its first recording does, and a
       journal that does not open leaves decoding and recording running, reported by the recording view. */
    dsd_wav_recording_session_reset();
    dsd_wav_journal_session_reset();
    /* So are its once-a-run rdio warnings, a second Android session's included. */
    dsd_rdio_session_reset();
    // Per-call WAV (-P) and static WAV (-w) are mutually exclusive.
    if (opts->dmr_stereo_wav == 1) {
        opts->static_wav_file = 0;
    }

    {
        int filter_rate = analog_filter_rate_hz(opts, state);
        init_audio_filters(state, filter_rate);
    }

    p25_sm_init_ctx(p25_sm_get_ctx(), opts, state);
    dmr_sm_init(opts, state);
    tetra_sm_init(opts, state);

    if (opts->resume > 0) {
        openSerial(opts, state);
        if (opts->serial_fd < 0) {
            return -1;
        }
    }

    if (dsd_engine_setup_io(opts, state) != 0) {
        return -1;
    }
    if (dsd_exitflag_load()) {
        *early_exit = 1;
        return 0;
    }

    dsd_engine_install_signal_handlers();
    dsd_engine_parse_m17_userdata(opts, state);
    dsd_engine_note_m17_encoder_squelch(opts, state);
    return 0;
}

static int
dsd_engine_run_open_audio_output_if_needed(dsd_opts* opts, const dsd_state* state) {
    if (opts->audio_out_type == 0 && openAudioOutput(opts, state) != 0) {
        return -1;
    }
    return 0;
}

static int
dsd_engine_run_mode_m17_str(dsd_opts* opts, dsd_state* state, const dsd_engine_lifecycle_hooks* hooks,
                            dsd_engine_run_started* lifecycle_started) {
    opts->use_cosine_filter = 1;
    /* The digital stream carries only the decoded 8 kHz Codec2 monitor (issue #658); the -8 baseband monitor writes
       the raw stream, which runs at the analog sink rate. */
    opts->pulse_digi_rate_out = 8000;

    /* Everything that can refuse the session comes before the start (the input it reads, its Codec2 encoder, the M17
       UDP/IP output): a refused one starts no frontend and sends nothing. The output socket stays in
       opts->m17_udp_sock, which the cleanup closes (dsd_engine_cleanup_close_net()). */
    m17_tx_prepared tx;
    if (m17_str_prepare(opts, state, &tx) != 0) {
        return -1;
    }
    if (opts->audio_in_type == AUDIO_IN_PULSE && openAudioInput(opts) != 0) {
        return -1;
    }
#ifdef USE_RADIO
    const int rtl = live_scanner_start_rtl_if_needed(opts, state);
    if (rtl != 0) {
        /* A stop while the receiver set up: no output, no start hook, no dead air. */
        return rtl < 0 ? -1 : 0;
    }
#endif
    if (dsd_engine_run_open_audio_output_if_needed(opts, state) != 0) {
        return -1;
    }
    if (dsd_engine_lifecycle_start_if_needed(opts, state, hooks, lifecycle_started, ENGINE_START_ACTIVATES_OUTPUTS)
        != 0) {
        return -1;
    }
    /* A Stop during the start sends nothing: no dead air, no CONN. */
    if (dsd_exitflag_load()) {
        return 0;
    }
    return m17_str_run(opts, state, &tx);
}

static int
dsd_engine_run_mode_m17_brt(dsd_opts* opts, dsd_state* state, const dsd_engine_lifecycle_hooks* hooks,
                            dsd_engine_run_started* lifecycle_started) {
    opts->use_cosine_filter = 1;
    opts->pulse_digi_rate_out = 48000;
    if (dsd_engine_run_open_audio_output_if_needed(opts, state) != 0) {
        return -1;
    }
    if (dsd_engine_lifecycle_start_if_needed(opts, state, hooks, lifecycle_started, ENGINE_START_ACTIVATES_OUTPUTS)
        != 0) {
        return -1;
    }
    /* A Stop during the start sends nothing: no dead air, no preamble. */
    if (dsd_exitflag_load()) {
        return 0;
    }
    dsd_input_processing_note_started(); /* the BERT signal needs no input: it runs from here (issue #1024) */
    encodeM17BRT(opts, state);
    return 0;
}

static int
dsd_engine_run_mode_m17_pkt(dsd_opts* opts, dsd_state* state, const dsd_engine_lifecycle_hooks* hooks,
                            dsd_engine_run_started* lifecycle_started) {
    opts->use_cosine_filter = 1;
    opts->pulse_digi_rate_out = 48000;
    /* The M17 UDP/IP output before the start; the cleanup closes it (dsd_engine_cleanup_close_net()). */
    m17_tx_prepared tx;
    if (m17_pkt_prepare(opts, state, &tx) != 0) {
        return -1;
    }
    if (dsd_engine_run_open_audio_output_if_needed(opts, state) != 0) {
        return -1;
    }
    if (dsd_engine_lifecycle_start_if_needed(opts, state, hooks, lifecycle_started, ENGINE_START_ACTIVATES_OUTPUTS)
        != 0) {
        return -1;
    }
    /* A Stop during the start sends nothing: no dead air, no packet. */
    if (dsd_exitflag_load()) {
        return 0;
    }
    return m17_pkt_run(opts, state, &tx);
}

static int
dsd_engine_run_mode_m17_decoder_ip(dsd_opts* opts, dsd_state* state, const dsd_engine_lifecycle_hooks* hooks,
                                   dsd_engine_run_started* lifecycle_started) {
    opts->pulse_digi_rate_out = 8000;
    /* The receiver's socket (bound, with its receive timeout) before the start; it stays in opts->m17_ip_rx_sock, which
       the cleanup closes (dsd_engine_cleanup_close_net()). */
    if (m17_ip_receiver_open(opts) != 0) {
        return -1;
    }
    if (dsd_engine_run_open_audio_output_if_needed(opts, state) != 0) {
        return -1;
    }
    if (dsd_engine_lifecycle_start_if_needed(opts, state, hooks, lifecycle_started, ENGINE_START_ACTIVATES_OUTPUTS)
        != 0) {
        return -1;
    }
    if (dsd_exitflag_load()) {
        return 0;
    }
    return m17_ip_receiver_run(opts, state);
}

/* Playback's readiness (dsd_mbe_play_files_when_ready()), asked as the first file that plays commits: the run's outputs
   open there, so a list of files that play nothing touches none (issue #1023). A Stop before the opening keeps them
   closed; one during it lets them open; either way the file ends before it commits. */
static dsd_mbe_play_readiness
engine_playback_ready(dsd_opts* opts, dsd_state* state, void* context) {
    dsd_engine_run_started* lifecycle_started = (dsd_engine_run_started*)context;
    engine_activate_outputs(opts, state, lifecycle_started);
    if (!lifecycle_started->outputs_active || dsd_exitflag_load()) {
        return DSD_MBE_PLAY_STOPPED;
    }
    return DSD_MBE_PLAY_PROCEED;
}

/* A run that decodes no frames (dsd_engine_run_decodes_frames() is 0): MBE playback, an M17 encoder or the M17 UDP/IP
   decoder. */
static int
dsd_engine_run_dispatch_frameless_mode(dsd_opts* opts, dsd_state* state, const dsd_engine_lifecycle_hooks* hooks,
                                       dsd_engine_run_started* lifecycle_started) {
    if (opts->playfiles == 1) {
        /* A file comes from no carrier, and none has played yet: options and a state an earlier session used may still
           name that one's system and site, its last file and its protocol, and the frontends publish them first. */
        dsd_rxid_reset(state);
        opts->mbe_in_file[0] = '\0';
        state->synctype = DSD_SYNC_NONE;
        state->lastsynctype = DSD_SYNC_NONE;
        /* The frontends start here; the outputs wait for the first file that plays (engine_playback_ready()). */
        if (dsd_engine_lifecycle_start_if_needed(opts, state, hooks, lifecycle_started, ENGINE_START_DEFERS_OUTPUTS)
            != 0) {
            return -1;
        }
        /* A failed file fails the run (issue #1037 part 2); the autosave still follows the processed input. */
        const int failed = dsd_mbe_play_files_when_ready(opts, state, state->cli_argc_effective, state->cli_argv,
                                                         engine_playback_ready, lifecycle_started);
        return failed > 0 ? 1 : 0;
    }
    if (opts->m17encoder == 1) {
        return dsd_engine_run_mode_m17_str(opts, state, hooks, lifecycle_started);
    }
    if (opts->m17encoderbrt == 1) {
        return dsd_engine_run_mode_m17_brt(opts, state, hooks, lifecycle_started);
    }
    if (opts->m17encoderpkt == 1) {
        return dsd_engine_run_mode_m17_pkt(opts, state, hooks, lifecycle_started);
    }
    return dsd_engine_run_mode_m17_decoder_ip(opts, state, hooks, lifecycle_started);
}

static int
dsd_engine_run_dispatch_mode(dsd_opts* opts, dsd_state* state, const dsd_engine_lifecycle_hooks* hooks,
                             dsd_engine_run_started* lifecycle_started) {
    if (!dsd_engine_run_decodes_frames(opts)) {
        return dsd_engine_run_dispatch_frameless_mode(opts, state, hooks, lifecycle_started);
    }
    return liveScanner(opts, state, hooks, lifecycle_started);
}

/* The sidecar path of the I/Q replay the run's input names, as the stream opens it: the `iqreplay:` spec's path, else
   --iq-replay's. NULL when the input is no replay. */
static const char*
dsd_engine_replay_sidecar_path(const dsd_opts* opts) {
    if (!opts->iq_replay_requested || !dsd_opts_audio_in_dev_is_iqreplay_spec(opts->audio_in_dev)) {
        return NULL;
    }
    const char* colon = strchr(opts->audio_in_dev, ':');
    if (colon && colon[1] != '\0') {
        return colon + 1;
    }
    return opts->iq_replay_path[0] != '\0' ? opts->iq_replay_path : NULL;
}

int
dsd_engine_decode_clock_enter_replay(dsd_opts* opts, dsd_state* state) {
    if (!opts || !state) {
        return -1;
    }
    const char* path = dsd_engine_replay_sidecar_path(opts);
    if (!path) {
        return 0;
    }
    dsd_iq_replay_config cfg;
    DSD_MEMSET(&cfg, 0, sizeof(cfg));
    char err[256] = {0};
    dsd_iq_replay_open_opts open_opts;
    dsd_iq_replay_open_opts_from(opts, &open_opts);
    if (dsd_iq_replay_read_metadata_with(path, &open_opts, &cfg, err, sizeof(err)) != DSD_IQ_OK) {
        LOG_ERROR("IQ replay metadata error: %s\n", err[0] ? err : "unknown error");
        return -1;
    }
    if (opts->playfiles == 1) {
        /* MBE playback reads no capture (-r wins over a replay), so nothing would move its clock (issue #1093). */
        dsd_iq_replay_config_clear(&cfg);
        return 0;
    }
    if (!state->engine_fresh) {
        /* An earlier run on this state left decode-domain stamps on the system clock, and the rebase reaches only the
           init seeds. Moved onto an older capture's time, the clock would read behind them, and a throttle or timer
           measured from one (a DMR single-fragment SLCO stamp, say) would hold until the capture caught up. The system
           clock only moves forward, so staying on it keeps behind now every stamp a run took on it. (An earlier replay
           of a capture stamped ahead of this device's clock leaves stamps at the capture's later time; no clock choice
           here moves them.) */
        dsd_iq_replay_config_clear(&cfg);
        LOG_WARN("IQ replay: this run reuses a decoder state an earlier run used; replay timing stays on the system "
                 "clock for this run, and decode times are not anchored to the capture.\n");
        return 0;
    }
    int64_t anchor_s = 0;
    if (cfg.capture_started_utc[0] == '\0') {
        /* A WAV recording with no start time in an auxi chunk or its name (issue #701). */
        LOG_INFO("IQ replay: no start time recorded; decode times start at 2000-01-01T00:00:00Z.\n");
    } else if (dsd_iq_replay_parse_utc_seconds(cfg.capture_started_utc, &anchor_s) != DSD_IQ_OK) {
        LOG_WARN("IQ replay: capture_started_utc \"%s\" is not YYYY-MM-DDTHH:MM:SSZ; decode times start at "
                 "2000-01-01T00:00:00Z.\n",
                 cfg.capture_started_utc);
        anchor_s = 0;
    }
    dsd_iq_replay_config_clear(&cfg);
    dsd_decode_clock_use_replay(anchor_s);
    dsd_state_rebase_decode_timestamps(opts, state);
    return 0;
}

void
dsd_engine_decode_clock_leave_replay(dsd_opts* opts, dsd_state* state) {
    if (dsd_decode_clock_source() != DSD_DECODE_CLOCK_REPLAY) {
        return;
    }
    /* The replay no longer feeds the decoder, so the calls decoded on it are over. End and commit them while decode
       time is still the capture's (issue #673): their rows, and the per-call recordings and rdio-scanner sidecars a
       commit closes, are then stamped on the clock they were decoded on, and each slot's WAV reopens empty. A call the
       run's end already finalized, or a slot with none, has nothing left to end. An NFM call's recording closes with
       it, against the row being committed (issue #637). */
    if (opts && state && state->event_history_s) {
        dsd_engine_end_calls(opts, state, dsd_decode_now_mono_s(), DSD_CALL_END_EXPLICIT, 1);
    }
    dsd_decode_clock_use_system();
    dsd_state_rebase_decode_timestamps(opts, state);
}

/* Whether the session's input failure turns the run's normal end into a failure exit: a receiver that failed, an I/Q
   replay whose capture could not be read (the replay reader latches a file failure, then ends the stream like its
   EOF), or a stream that stopped on a configuration it could not run (a restored rate that cannot run the analog
   filter: a CONFIGURATION failure that is not an open's, issue #1027 B24). */
static int
engine_input_failure_fails_run(const dsd_opts* opts) {
    dsd_input_failure_record failure;
    dsd_input_failure_get_record(&failure);
    return failure.kind == DSD_INPUT_FAILURE_DEVICE
           || (failure.kind == DSD_INPUT_FAILURE_FILE && opts->iq_replay_requested)
           || (failure.kind == DSD_INPUT_FAILURE_CONFIGURATION && !failure.open_failure);
}

/* What a run starts from, before anything of it runs: no input failure, nothing processed, no Signal search visit, no
   earlier session's manual tune, fresh filters and FEC tables. */
static void
engine_run_session_reset(dsd_state* state) {
    dsd_input_failure_clear();
    /* Nothing of this run's input is processed yet: a run that ends so autosaves nothing (issue #1024). */
    dsd_input_processing_reset();
    /* No Signal search visit is on the air before this session lands one (issue #809). */
    dsd_signal_search_visit_clear();
    reset_device_io_caches();
#ifdef USE_RADIO
    /* Nor is a tuner autogain chosen from the menu in an earlier session this one's (issue #1072). */
    rtl_stream_session_reset_tuner_autogain();
#endif
    /* A manual tune an earlier session in this process left noted is not this one's (issue #644): it must not own the
       tuner, defer the trunk scan's first park or report a drop here. */
    dsd_engine_manual_tune_session_reset(state);
    init_rrc_filter_memory();
    dsd_symbol_matched_filter_reset(state);
    InitAllFecFunction();
}

/* The run's outputs before it starts (issue #1023). From here to the run's start, the text logs' records wait in one
   queue (staged_text.h): a run that never starts writes none of them, and one that starts writes them in order, with
   their own stamps. Nothing of an earlier run carries into this one: no retry bit opens a slot before the start, and no
   folder reads as created. The -c request is this session's own (the bootstrap clears an earlier one). */
static void
engine_run_session_enter_outputs(dsd_opts* opts) {
    dsd_staged_text_begin();
    opts->wav_out_reopen = 0;
    opts->mbe_out_dir_ready = 0;
    dsd_event_log_session_reset();
}

/* The end of a run that decoded, before its cleanup: its last calls committed and published, what a playback left in
   the sound device heard, and the frontends stopped. */
static void
engine_end_decoding(dsd_opts* opts, dsd_state* state, const dsd_engine_lifecycle_hooks* hooks,
                    const dsd_engine_run_started* lifecycle_started) {
    const int playback_ran_out = opts->playfiles == 1 && dsd_exitflag_load() != 1;
    /* The session's last calls are committed and published while the frontends are still attached, so a frontend that
       records them (the control API's event subscribers) gets the final transmission too. A frontend with no stop hook
       (Android passes only start) still gets the final publish: its history tap reads the last published rings after
       the stop, and so does one an embedder attached with no start hook at all. The exit flag is set before that
       publish: the published position feed's clock sample (app-control's position view, issue #800) takes it as the
       run's end, so publishing first would leave a stopped run reading as running (ENGINE_LIFECYCLE_FINALIZE pins the
       order). */
    dsd_exitflag_store(1);
    dsd_engine_finalize_calls(opts, state);
    dsd_telemetry_publish_both_and_redraw(opts, state);
    if (playback_ran_out && opts->audio_out_type == 0) {
        /* The files ended on their own: what the sound device still holds is heard, the end alert included, before the
           close would cut it (issue #1093). A Stop cuts it, as it always has. A pipe is not flushed: that can wait for
           a reader that is waiting for this run to end. Playback writes the digital stream only, so a stalled device
           is not waited for once more for a raw monitor's (-8). */
        dsd_drain_digital_output(opts);
    }
    if (lifecycle_started->hook_started && hooks && hooks->stop) {
        hooks->stop(opts, state, hooks->context);
    }
}

static int
engine_run_session(dsd_opts* opts, dsd_state* state, const dsd_engine_lifecycle_hooks* hooks) {
    engine_run_session_reset(state);

    if (dsd_socket_init() != 0) {
        DSD_DIAG_FPRINTF(stderr, "Failed to initialize socket subsystem\n");
        /* The run never starts: no output of it opens, and anything a host attached by hand is closed. */
        dsd_engine_release_outputs(opts, state);
        return 1;
    }
    engine_run_session_enter_outputs(opts);

    int rc = 0;
    int early_exit = 0;
    dsd_engine_run_started lifecycle_started = {0, 0, 0};
    /* The reset raises the flag again for a stop the host latched before it (issue #1023), ordered against the host's
       stop (shutdown.h), so no setup (a radio receiver's start wait) outlives that stop. */
    (void)dsd_exitflag_reset_for_run();
    engine_signal_restore_stop();
    /* This thread decodes the run: its accepted retunes drop the received identity's access code at once. */
    dsd_engine_set_decoder_thread(1);
    /* A run boundary, before the P25 watchdog starts: its tunes read the decision this state publishes, not one an
       earlier session left, and no notice the earlier session's watchdog posted is reconciled into this one, nor an
       input drop an earlier session asked for carried out on this one's input. */
    dsd_frame_sync_off_thread_tunes_reset(state);

    /* An I/Q replay decodes on its capture's clock (issue #572). Selected first, before common setup writes its first
       record (the P25 SM log's event=init) and before the stream, the watchdog or a frontend reads the clock. Only on
       a state no run has used yet; this run uses it. An output that is none refuses the run first (issue #1037), before
       a replay is read or the clock moves. */
    if (dsd_engine_setup_check_output(opts) != 0) {
        rc = 1;
        goto ENGINE_OUT;
    }
    const int enter_rc = dsd_engine_decode_clock_enter_replay(opts, state);
    state->engine_fresh = 0U;
    /* A state an earlier run used may still say its carrier was two-slot TDMA: this run proves its own. */
    state->tdma_carrier = 0U;
    /* Nor is a DMR slot's voice held for a move the earlier run made (dmr_enc_class_hold()): a host that reuses its
       state would hold this run's first landing. The radio stream's first start clears it again after its source
       boundary (dsd_engine_note_run_stream_source()). Whether the run has landed yet is this run's own. */
    dsd_engine_note_run_start(opts, state);
    if (enter_rc != 0) {
        rc = 1;
        goto ENGINE_OUT;
    }

    dsd_engine_run_record_start_time_if_debug(state);
    /* The run's position feed: a new stream, allocated here and never on the decode path. A failed allocation leaves
       the feed off for the run; admission, history and -L do not depend on it. */
    (void)dsd_position_feed_start(state);
    dsd_engine_run_install_hooks();

    if (dsd_engine_run_common_setup(opts, state, &early_exit) != 0) {
        rc = 1;
        goto ENGINE_OUT;
    }
    /* Whether the config a replay's session would save can be saved (issue #1027), judged once the setup resolved the
       input (an embedder's replay gets its radio input type there), before anything is decoded and whether or not a
       frontend drains commands: a start that cannot is held from here. */
    dsd_config_composition_judge_start(opts, state);
    if (!early_exit) {
        if (dsd_engine_run_dispatch_mode(opts, state, hooks, &lifecycle_started) != 0) {
            rc = 1;
        }
    }

ENGINE_OUT:
    /* The run leaves its carrier: nothing it decoded says the receiver is on a two-slot carrier any more. */
    state->tdma_carrier = 0U;
    if (lifecycle_started.decoding) {
        engine_end_decoding(opts, state, hooks, &lifecycle_started);
    }
    engine_cleanup(opts, state, dsd_input_processing_started());
    /* The watchdog has stopped: what this session published and noted goes with it. */
    dsd_frame_sync_off_thread_tunes_reset(NULL);
    /* The stream has stopped: the next session's decode time is the system's again. */
    dsd_engine_decode_clock_leave_replay(opts, state);
    /* A run that never started drops what its set-up and cleanup logged; a started one wrote it already. */
    dsd_staged_text_discard();
    engine_forget_output_requests(opts);
    dsd_engine_set_decoder_thread(0);
    if (engine_input_failure_fails_run(opts)) {
        rc = 1;
    }
    return rc;
}

int
dsd_engine_run_with_lifecycle(dsd_opts* opts, dsd_state* state, const dsd_engine_lifecycle_hooks* hooks) {
    if (!opts || !state) {
        return -1;
    }
    /* The run's floating-point mode on this (decoder) thread for the run, and the host thread's own mode back when it
       returns: a host that runs one session after another on this thread starts each from its own mode. */
    dsd_fp_mode_scope host_fp_mode;
    dsd_bootstrap_apply_fp_mode(&host_fp_mode);
    /* The decoder thread opens and closes the session's audio devices (the output a device switch moves, a Pulse input),
       so it is prepared for audio for the run (on Windows a COM apartment, which a blocking WASAPI stream needs on the
       thread that opens it), whichever thread initialized the audio backend: the terminal's device chooser can list
       the devices first, on its own thread. Left after the session closed its streams. */
    const int audio_thread = dsd_thread_audio_enter();
    /* The interrupt latch is this run's: cleared before any set-up that can wait (an input's connect, a receiver's
       start), and again once the run ended, so an earlier run's stop never makes this run's first Ctrl-C a second, and
       no second Ctrl-C ends the process outside a run. */
    engine_signal_run_begin();
    const int rc = engine_run_session(opts, state, hooks);
    engine_signal_run_end();
    dsd_thread_audio_leave(audio_thread);
    dsd_runtime_fp_mode_scope_leave(&host_fp_mode);
    return rc;
}
