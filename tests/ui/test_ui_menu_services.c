// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * Deterministic contracts for terminal UI menu service helpers.
 */

#include <dsd-neo/app_control/radio_source_view.h>
#include <dsd-neo/core/airspy_config.h>
#include <dsd-neo/core/audio.h>
#include <dsd-neo/core/audio_input_switch.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/channel_mode.h>
#include <dsd-neo/core/constants.h>
#include <dsd-neo/core/csv_import.h>
#include <dsd-neo/core/csv_validate.h>
#include <dsd-neo/core/events.h>
#include <dsd-neo/core/file_io.h>
#include <dsd-neo/core/iq_replay_checkpoint.h>
#include <dsd-neo/core/key_set.h>
#include <dsd-neo/core/nxdn_channel_access.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/power.h>
#include <dsd-neo/core/receive_types.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/source_alias.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/talkgroup_policy.h>
#include <dsd-neo/dsp/demod_pipeline.h>
#include <dsd-neo/dsp/frame_sync.h>
#include <dsd-neo/dsp/symbol.h>
#include <dsd-neo/engine/analog_call.h>
#include <dsd-neo/engine/channel_scan.h>
#include <dsd-neo/engine/frame_processing.h>
#include <dsd-neo/engine/manual_tune.h>
#include <dsd-neo/engine/p25_bandplan_export.h>
#include <dsd-neo/engine/scan_entry.h>
#include <dsd-neo/engine/trunk_scan.h>
#include <dsd-neo/engine/trunk_tuning.h>
#include <dsd-neo/io/control.h>
#include <dsd-neo/io/rtl_stream_c.h>
#include <dsd-neo/io/udp_socket_connect.h>
#include <dsd-neo/platform/audio.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/input_backlog.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/protocol/dmr/dmr_trunk_sm.h>
#include <dsd-neo/protocol/p25/p25_cc_candidates.h>
#include <dsd-neo/protocol/p25/p25_sm_watchdog.h>
#include <dsd-neo/protocol/p25/p25_trunk_sm.h>
#include <dsd-neo/runtime/analog_channel.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/input_failure.h>
#include <dsd-neo/runtime/input_spec.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/receive_policy.h>
#include <dsd-neo/runtime/rtl_stream_metrics_hooks.h>
#include <dsd-neo/runtime/scan_mode.h>
#include <dsd-neo/runtime/scan_options.h>
#include <dsd-neo/runtime/squelch.h>
#include <math.h>
#include <sndfile.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "channel_scan_stubs.h"
#include "commands_internal.h"
#include "services.h"

#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/io/rtl_stream_fwd.h>
#include <dsd-neo/platform/sockets.h>

/* LOG_INFO lines saying an I/Q replay restarted on the system clock (svc_rtl_stop_locked()). */
static int g_replay_restart_notices;

/* The input switch the services ask for (issue #634), recorded rather than run: CORE_AUDIO_INPUT_SWITCH tests it. */
static int g_switch_calls;
static int g_switch_result;
static dsd_audio_input_kind g_switch_kind;
static int g_switch_path_null;
static char g_switch_path[256];
static char g_switch_host[256];
static int g_switch_port;
static dsd_audio_input_kind g_path_kind = DSD_AUDIO_INPUT_PCM_FILE;

int
dsd_audio_switch_input(dsd_opts* opts, dsd_state* state, const dsd_audio_input_request* req) {
    (void)opts;
    (void)state;
    g_switch_calls++;
    g_switch_kind = req->kind;
    g_switch_path_null = req->path == NULL;
    DSD_SNPRINTF(g_switch_path, sizeof g_switch_path, "%s", req->path ? req->path : "");
    DSD_SNPRINTF(g_switch_host, sizeof g_switch_host, "%s", req->host ? req->host : "");
    g_switch_port = req->port;
    return g_switch_result;
}

/* The output device switch the Pulse output service asks for (issue #1020), recorded rather than run:
   CORE_AUDIO_SWITCH_OUTPUT tests it. */
static int g_output_switch_calls;
static int g_output_switch_result;
static char g_output_switch_name[DSD_AUDIO_DEVICE_NAME_MAX + 1];

int
dsd_audio_switch_output_device(dsd_opts* opts, const char* name) {
    (void)opts;
    g_output_switch_calls++;
    DSD_SNPRINTF(g_output_switch_name, sizeof g_output_switch_name, "%s", name ? name : "");
    return g_output_switch_result;
}

int
dsd_audio_switch_input_check(const dsd_opts* opts, const dsd_audio_input_request* req) {
    (void)opts;
    (void)req;
    return 0;
}

dsd_audio_input_kind
dsd_audio_path_input_kind(const char* path) {
    (void)path;
    return g_path_kind;
}

static void
reset_switch_stub(int result) {
    g_switch_calls = 0;
    g_switch_result = result;
    g_switch_kind = DSD_AUDIO_INPUT_PCM_FILE;
    g_switch_path_null = 0;
    g_switch_path[0] = '\0';
    g_switch_host[0] = '\0';
    g_switch_port = 0;
    g_path_kind = DSD_AUDIO_INPUT_PCM_FILE;
}

void
dsd_neo_log_write(dsd_neo_log_level_t level, const char* format, ...) {
    if (level == LOG_LEVEL_INFO && format && strstr(format, "IQ replay restarted mid-run") != NULL) {
        g_replay_restart_notices++;
    }
}

/* The save and the trunk-scan start rules svc_check_next_start() holds an import to (runtime; APP_COMMAND_QUEUE runs
   the real ones): the save is empty, plus the change; it passes unless g_next_start_why is set, and records the paths
   the change leaves. */
static const char* g_next_start_why;
static char g_next_start_chan_csv[1024];
static char g_next_start_plan_csv[1024];

void
dsd_snapshot_opts_to_user_config(const dsd_opts* opts, const dsd_state* state, dsdneoUserConfig* cfg) {
    (void)opts;
    (void)state;
    DSD_MEMSET(cfg, 0, sizeof *cfg);
}

void
dsd_snapshot_opts_to_user_config_as_run(const dsd_opts* opts, const dsd_state* state, dsdneoUserConfig* cfg) {
    dsd_snapshot_opts_to_user_config(opts, state, cfg);
}

void
dsd_user_config_turn_off_beside_fixed_stream(dsdneoUserConfig* cfg) {
    (void)cfg;
}

int
dsd_user_config_check_trunk_scan_startable(const dsdneoUserConfig* cfg, const dsdneoUserConfig* before, char* why,
                                           size_t why_size) {
    (void)before;
    DSD_SNPRINTF(g_next_start_chan_csv, sizeof g_next_start_chan_csv, "%s", cfg->trunk_chan_csv);
    DSD_SNPRINTF(g_next_start_plan_csv, sizeof g_next_start_plan_csv, "%s", cfg->trunk_p25_bandplan_csv);
    if (!g_next_start_why) {
        return 0;
    }
    DSD_SNPRINTF(why, why_size, "%s", g_next_start_why);
    return -1;
}

FILE*
dsd_fopen_existing_regular_file(const char* path, const char* mode) {
    (void)path;
    (void)mode;
    return NULL;
}

int
dsd_fileno(FILE* fp) {
    (void)fp;
    return -1;
}

int
dsd_fstat(int fd, dsd_stat_t* st) {
    (void)fd;
    (void)st;
    return -1;
}

int
dsd_stat_path(const char* path, dsd_stat_t* st) {
    (void)path;
    (void)st;
    return -1;
}

int
dsd_stat_is_regular(const dsd_stat_t* st) {
    (void)st;
    return 0;
}

int
dsd_remove_file(const char* path) {
    return remove(path);
}

int
dsd_mkdir(const char* path, int mode) {
    (void)path;
    (void)mode;
    return -1;
}

int
parse_audio_output_string(dsd_opts* opts, const char* input) {
    (void)opts;
    (void)input;
    return 0;
}

int
parse_audio_input_string(dsd_opts* opts, const char* input) {
    (void)opts;
    (void)input;
    return 0;
}

/* A per-call slot file that opens: svc_enable_per_call_wav() keeps what it opens only when both slots open. */
static int g_fake_wav_handle;

SNDFILE*
open_wav_file(char* dir, char* temp_filename, size_t temp_filename_size, uint16_t sample_rate, uint8_t ext) {
    (void)sample_rate;
    (void)ext;
    DSD_SNPRINTF(temp_filename, temp_filename_size, "%s/TEMP_stub", dir);
    return (SNDFILE*)&g_fake_wav_handle;
}

SNDFILE*
close_wav_file(SNDFILE* wav_file) {
    (void)wav_file;
    return NULL;
}

SNDFILE*
close_and_publish_call_wav(SNDFILE* wav_file, const dsd_opts* opts, dsd_state* state, uint8_t slot,
                           const char* wav_out_filename, const char* dir, time_t opened) {
    (void)wav_file;
    (void)opts;
    (void)state;
    (void)slot;
    (void)wav_out_filename;
    (void)dir;
    (void)opened;
    return NULL;
}

void
dsd_engine_analog_call_stop_recording(const dsd_opts* opts, dsd_state* state) {
    (void)opts;
    (void)state;
}

int
openSymbolOutFile(dsd_opts* opts, dsd_state* state) {
    (void)opts;
    (void)state;
    return -1;
}

void
closeSymbolOutFile(dsd_opts* opts, dsd_state* state) {
    if (opts) {
        opts->symbol_out_f = NULL;
    }
    (void)state;
}

SNDFILE*
open_static_wav_file(const char* path) {
    (void)path;
    return NULL;
}

SNDFILE*
open_raw_wav_file(const dsd_opts* opts, const char* path) {
    (void)opts;
    (void)path;
    return NULL;
}

/*
 * Controllable importer stub: fills whichever state it is handed, the way the
 * real importer does, so the service's replace-vs-append behavior is observable.
 */
static int g_chan_import_result = -1;
static int g_chan_import_count = 0;
static uint32_t g_chan_import_chan[4];
static long int g_chan_import_freq[4];
/* Per-row names, NULL for a row the file leaves unnamed. */
static const char* g_chan_import_name[4];
static dsd_scan_mode g_chan_import_mode[4];
/* Per-row key seed: set entries load a one-slot key set into the row. */
static int g_chan_import_has_key[4];
static unsigned long long g_chan_import_key[4];
/* A name stored with no row to go with it, so the refused-adopt path can be driven with a
 * name store live in the throwaway import state: the service still owes exactly one free of
 * it and no change to the live map. */
static const char* g_chan_import_name_without_row = NULL;

int
csvChanImport(const dsd_opts* opts, dsd_state* state) {
    (void)opts;
    if (g_chan_import_result != 0 || !state) {
        return g_chan_import_result;
    }
    if (g_chan_import_name_without_row != NULL) {
        (void)dsd_state_trunk_lcn_name_set(state, 0U, g_chan_import_name_without_row);
    }
    for (int i = 0; i < g_chan_import_count; i++) {
        dsd_state_set_trunk_chan_freq(state, g_chan_import_chan[i], g_chan_import_freq[i]);
        // Names are positional: the row index is the slot the frequency just took.
        const size_t row = (size_t)state->lcn_freq_count;
        state->trunk_lcn_freq[state->lcn_freq_count++] = g_chan_import_freq[i];
        (void)dsd_channel_mode_set(state, row, g_chan_import_mode[i]);
        if (g_chan_import_name[i] != NULL) {
            (void)dsd_state_trunk_lcn_name_set(state, row, g_chan_import_name[i]);
        }
        if (g_chan_import_has_key[i]) {
            dsd_key_set ks;
            DSD_MEMSET(&ks, 0, sizeof(ks));
            ks.entries = (dsd_key_set_entry*)calloc(1U, sizeof(*ks.entries));
            if (ks.entries != NULL) {
                ks.count = 1U;
                ks.present = 1;
                ks.keyloader = 1;
                ks.entries[0].index = 9U;
                ks.entries[0].value = g_chan_import_key[i];
                ks.entries[0].loaded = 1U;
                (void)dsd_state_trunk_lcn_keys_set(state, row, &ks);
            }
        }
    }
    return 0;
}

/* What the channel-map import last asked to be warned about (issue #637): the rows, and whether the policies they were
   judged over had the DCC filter on. */
static int g_chan_warn_calls;
static const dsd_state* g_chan_warn_rows;
static int g_chan_warn_dcc_enabled;

void
csvChanWarnUnreachableNames(const dsd_state* rows, const struct dsd_scan_option_baseline* baseline) {
    g_chan_warn_calls++;
    g_chan_warn_rows = rows;
    g_chan_warn_dcc_enabled = baseline ? baseline->receive.filters[DSD_RECEIVE_DCC].enabled : -1;
}

static int g_key_import_result = -1;

int
csvKeyImportDec(const dsd_opts* opts, dsd_state* state) {
    (void)opts;
    (void)state;
    return g_key_import_result;
}

int
csvKeyImportHex(const dsd_opts* opts, dsd_state* state) {
    (void)opts;
    (void)state;
    return g_key_import_result;
}

int
csvKeyImportHexPath(const char* path, int show_keys, dsd_state* state, dsd_csv_validation* stats) {
    (void)path;
    (void)show_keys;
    (void)state;
    (void)stats;
    return g_key_import_result;
}

int
csvKeyImportDecPath(const char* path, int show_keys, dsd_state* state, dsd_csv_validation* stats) {
    (void)path;
    (void)show_keys;
    (void)state;
    (void)stats;
    return g_key_import_result;
}

/* The live key import the svc_import_keys_*() services run (dsd_scan_keys_import_csv(), in key_set.c) reads through
   this, with the result the case sets. */
int
csvKeyImportPathQuiet(const char* path, int hex, int silent, dsd_state* state, dsd_csv_validation* stats) {
    (void)path;
    (void)hex;
    (void)silent;
    (void)state;
    (void)stats;
    return g_key_import_result;
}

/* P25 band plan: the service owes a dry run before the live import, the live
 * import only when the dry run accepted a row, and the export a pass-through of
 * the engine's row count. Each stub records what it was handed. */
static int g_bandplan_validate_result = 0;
static unsigned int g_bandplan_validate_accepted = 0;
static int g_bandplan_validate_calls = 0;
static int g_bandplan_import_result = -1;
static int g_bandplan_import_calls = 0;
static char g_bandplan_import_path[1024];
static int g_bandplan_resolve_calls = 0;
static int g_bandplan_export_result = -1;
static int g_bandplan_export_calls = 0;
static char g_bandplan_export_path[1024];

/* p25_update_system_identity() hands a system change to the registration table (p25_trunk_sm.c, not built here). */
void
p25_aff_drop_foreign_owners(dsd_state* state) {
    (void)state;
}

int
dsd_csv_validate_p25_bandplan_file(const char* path, dsd_csv_validation* out) {
    (void)path;
    g_bandplan_validate_calls++;
    if (out) {
        out->accepted = g_bandplan_validate_accepted;
        out->skipped = 0U;
        out->total = g_bandplan_validate_accepted;
    }
    return g_bandplan_validate_result;
}

int
csvP25BandplanImportPath(const char* path, dsd_state* state) {
    g_bandplan_import_calls++;
    DSD_SNPRINTF(g_bandplan_import_path, sizeof g_bandplan_import_path, "%s", path ? path : "");
    if (g_bandplan_import_result == 0 && state) {
        state->p25_bandplan_row_count = 1;
    }
    return g_bandplan_import_result;
}

void
p25_resolve_pending_announcements(const dsd_opts* opts, dsd_state* state) {
    (void)opts;
    (void)state;
    g_bandplan_resolve_calls++;
}

int
dsd_engine_p25_bandplan_export(const dsd_opts* opts, const dsd_state* state, const char* path) {
    (void)opts;
    (void)state;
    g_bandplan_export_calls++;
    DSD_SNPRINTF(g_bandplan_export_path, sizeof g_bandplan_export_path, "%s", path ? path : "");
    return g_bandplan_export_result;
}

/* One candidate must be adopted without a second load. */
struct dsd_source_alias_store {
    int marker;
};

static dsd_source_alias_store g_src_candidate;
static int g_src_load_result, g_src_load_calls, g_src_install_calls, g_src_free_calls, g_src_clear_calls;
static size_t g_src_count;
static dsd_source_alias_store* g_src_installed;

int
dsd_source_alias_load(const char* path, dsd_source_alias_store** out) {
    (void)path;
    g_src_load_calls++;
    if (g_src_load_result != 0) {
        return g_src_load_result;
    }
    *out = &g_src_candidate;
    return 0;
}

size_t
dsd_source_alias_store_count(const dsd_source_alias_store* store) {
    return store == &g_src_candidate ? g_src_count : 0;
}

void
dsd_source_alias_install(dsd_state* state, dsd_source_alias_store* store) {
    (void)state;
    g_src_install_calls++;
    g_src_installed = store;
}

void
dsd_source_alias_store_free(dsd_source_alias_store* store) {
    if (store == &g_src_candidate) {
        g_src_free_calls++;
    }
}

int
dsd_source_alias_clear(dsd_state* state) {
    (void)state;
    g_src_clear_calls++;
    return 0;
}

int
dsd_tg_policy_load_group_file(const char* path, dsd_tg_policy_store** out, dsd_tg_policy_load_report* report) {
    (void)path;
    (void)out;
    if (report) {
        *report = (dsd_tg_policy_load_report){.not_found = 1};
    }
    return -1;
}

size_t
dsd_tg_policy_session_avoid_count(const dsd_state* state, uint32_t start, uint32_t end) {
    (void)state;
    (void)start;
    (void)end;
    return 0;
}

int
dsd_tg_policy_call_skip_empty(const dsd_state* state) {
    (void)state;
    return 1;
}

void
dsd_tg_policy_adopt_group_file(dsd_state* state, dsd_tg_policy_store* loaded) {
    (void)state;
    (void)loaded;
}

/* Counts calls rather than returning a canned value: what svc_clear_group_list()
 * owes the caller is that the policy was asked to empty itself, and the emptying
 * itself belongs to CORE_TALKGROUP_POLICY. */
static int g_tg_policy_clear_calls = 0;
static int g_tg_policy_clear_result = 0;

int
dsd_tg_policy_clear(dsd_state* state) {
    (void)state;
    g_tg_policy_clear_calls++;
    return g_tg_policy_clear_result;
}

int
dsd_config_expand_path(const char* input, char* output, size_t output_size) {
    if (!input || !output || output_size == 0) {
        return -1;
    }
    DSD_SNPRINTF(output, output_size, "%s", input);
    return 0;
}

void
init_event_history(Event_History_I* event_struct, uint8_t start, uint8_t stop) {
    if (!event_struct) {
        return;
    }
    for (uint8_t i = start; i < stop; i++) {
        DSD_MEMSET(&event_struct->Event_History_Items[i], 0, sizeof(event_struct->Event_History_Items[i]));
        event_struct->Event_History_Items[i].color_pair = 4;
        event_struct->Event_History_Items[i].systype = -1;
        event_struct->Event_History_Items[i].subtype = -1;
    }
}

// Stands in for the core implementation, which also clears the per-slot commit bookkeeping
// (covered by CORE_CALL_ALERT_HISTORY). This test only asserts the service delegates the reset.
void
dsd_event_history_reset(dsd_state* state) {
    if (!state || !state->event_history_s) {
        return;
    }
    for (uint8_t slot = 0; slot < 2U; slot++) {
        init_event_history(&state->event_history_s[slot], 0, 255);
    }
}

/* The UDP output target change (issue #1020 B3): recorded rather than run; IO_UDP_SOCKET_BACKENDS tests it. */
static int g_retarget_calls = 0;
static int g_retarget_result = -1;
static char g_retarget_host[256];
static int g_retarget_port = 0;

int
udp_audio_retarget(dsd_opts* opts, const char* host, int port) {
    (void)opts;
    g_retarget_calls++;
    DSD_SNPRINTF(g_retarget_host, sizeof g_retarget_host, "%s", host ? host : "");
    g_retarget_port = port;
    return g_retarget_result;
}

/* The local device streams a switch to UDP closes. */
static int g_close_output_calls = 0;

void
closeAudioOutput(dsd_opts* opts) {
    (void)opts;
    g_close_output_calls++;
}

static int g_io_control_set_freq_result = -1;
/* A failed rigctl request whose reply was lost: the real leg takes the client's confirmation (0) as sent. */
static int g_io_control_reply_lost = 0;
/* The ID a timed-out tune hands back (issue #671). */
static uint64_t g_io_control_pending_id = 0U;

int
io_control_set_freq_tagged(dsd_opts* opts, const dsd_state* state, uint32_t freq_hz, uint64_t* out_pending_id,
                           dsd_input_cut* rigctl_mark) {
    if (rigctl_mark) {
        dsd_input_backlog_mark(rigctl_mark); /* as the real rigctl leg marks, immediately before the frequency */
    }
    (void)state;
    if (out_pending_id) {
        *out_pending_id = g_io_control_set_freq_result == RTL_STREAM_TUNE_TIMEOUT ? g_io_control_pending_id : 0U;
    }
    /* As the real one: an applied or accepted tune caches its target. */
    if (opts
        && (g_io_control_set_freq_result == RTL_STREAM_TUNE_OK
            || g_io_control_set_freq_result == RTL_STREAM_TUNE_TIMEOUT)) {
        opts->rtlsdr_center_freq = freq_hz;
    }
    if (opts && g_io_control_reply_lost) {
        opts->rigctl_sent_freq_hz = 0U;
    }
    return g_io_control_set_freq_result;
}

/* The pending manual tune svc_rtl_tune() notes (issue #671), recorded. */
static int g_note_pending_calls = 0;
static int g_note_pending_kind = 0;
static uint64_t g_note_pending_id = 0U;
static uint32_t g_note_pending_requested_hz = 0U;
static uint32_t g_note_pending_prior_hz = 0U;
static int g_note_pending_row = 0;

void
dsd_engine_manual_tune_note_pending(dsd_state* state, dsd_manual_tune_kind kind, uint64_t id, uint32_t requested_hz,
                                    uint32_t prior_applied_hz, int row, uint32_t scan_session, uint64_t list_rev) {
    (void)state;
    (void)scan_session;
    (void)list_rev;
    g_note_pending_calls++;
    g_note_pending_kind = (int)kind;
    g_note_pending_id = id;
    g_note_pending_requested_hz = requested_hz;
    g_note_pending_prior_hz = prior_applied_hz;
    g_note_pending_row = row;
}

/* The engine's carrier boundary and the stream-start source note (issue #575), recorded: these services call them at
   their success points, and the engine and config-apply tests run the real ones. */
static int g_carrier_boundary_calls = 0;
static int g_carrier_boundary_kind = -1;
static int g_carrier_boundary_guarded = -1;
static int g_stream_source_notes = 0;
static int g_stream_source_guarded = -1;

void
dsd_engine_carrier_boundary(dsd_opts* opts, dsd_state* state, dsd_carrier_boundary_kind kind, int guard_held) {
    (void)opts;
    (void)state;
    g_carrier_boundary_calls++;
    g_carrier_boundary_kind = (int)kind;
    g_carrier_boundary_guarded = guard_held;
}

/* DMR's receiver attribution, which a rigctl tune whose reply was lost forgets: the DMR machine is not this test's. */
dmr_sm_ctx_t*
dmr_sm_get_ctx(void) {
    return NULL;
}

static int g_dmr_receiver_unknown_calls = 0;

void
dmr_sm_note_receiver_unknown(dmr_sm_ctx_t* ctx) {
    (void)ctx;
    g_dmr_receiver_unknown_calls++;
}

/* A rigctl peer's confirmed move (issue #834): the engine's timeline is not this test's. */
void
dsd_engine_note_rigctl_retune(const dsd_opts* opts, dsd_state* state, uint32_t sent_before_hz, long int freq_hz,
                              const dsd_input_cut* mark) {
    (void)opts;
    (void)state;
    (void)sent_before_hz;
    (void)freq_hz;
    (void)mark;
}

/* Whether a readback contradicted the frequency last sent: the engine's reading is then unknown. */
static int g_rigctl_contradicted = 0;

uint32_t
dsd_engine_rigctl_peer_before_tune(const dsd_opts* opts) {
    return (opts && !g_rigctl_contradicted) ? opts->rigctl_sent_freq_hz : 0U;
}

void
dsd_engine_note_stream_source(dsd_opts* opts, dsd_state* state, int guard_held) {
    (void)opts;
    (void)state;
    g_stream_source_notes++;
    g_stream_source_guarded = guard_held;
}

/* No restart of these cases is during a Phase 2 call or after a tune of another's (issue #1072): UI_CONFIG_LIVE_RADIO
   covers those. */
uint64_t
dsd_engine_stream_source_key(const dsd_opts* opts) {
    (void)opts;
    return 1U;
}

int
dsd_engine_manual_tune_unlanded(void) {
    return 0;
}

int
rtl_stream_tune_outstanding(void) {
    return 0;
}

p25_sm_ctx_t*
p25_sm_get_ctx(void) {
    return NULL;
}

void
dsd_symbol_note_timing_rate(int rate_hz) {
    (void)rate_hz;
}

void
dsd_frame_sync_reset_mod_state(void) {}

uint32_t
rtl_stream_receive_request_seq(void) {
    return 0U;
}

int
rtl_stream_receive_request_outcome(uint32_t seq) {
    (void)seq;
    return RTL_STREAM_RX_REQUEST_SETTLED;
}

void
dsd_frame_sync_sps_hunt_restart_dwell(dsd_state* state) {
    (void)state;
}

int
rtl_stream_get_symbol_profile_full(int* out_symbol_rate_hz, int* out_levels, int* out_channel_profile) {
    (void)out_symbol_rate_hz;
    (void)out_levels;
    (void)out_channel_profile;
    return -1;
}

int
rtl_stream_get_cqpsk_status(int* out_cqpsk_enable, int* out_timing_active) {
    (void)out_cqpsk_enable;
    (void)out_timing_active;
    return -1;
}

int
rtl_stream_get_last_applied_freq(uint32_t* out_freq_hz) {
    (void)out_freq_hz;
    return -1;
}

uint32_t
rtl_stream_output_rate(const RtlSdrContext* ctx) {
    (void)ctx;
    return 0U;
}

void
dsd_engine_note_iq_stream_tetra(const dsd_opts* opts) {
    (void)opts;
}

static int g_p25_tick_guard_depth = 0;
static int g_p25_tick_guard_enter_calls = 0;
static int g_p25_tick_guard_leave_calls = 0;
static int g_p25_tick_guard_errors = 0;
static int g_rtl_lifecycle_outside_guard = 0;
static int g_rtl_stop_calls = 0;
static int g_rtl_destroy_calls = 0;
static int g_rtl_create_calls = 0;
static int g_rtl_start_calls = 0;
static int g_rtl_create_result = -1;
/* The dongle the last stream create opened (its index, and its serial when chosen by one), and a serial no dongle has:
   a create naming it fails whatever g_rtl_create_result says. */
static int g_rtl_opened_index = -1;
static char g_rtl_opened_serial[DSD_RTL_SERIAL_MAX + 1];
static char g_rtl_missing_serial[DSD_RTL_SERIAL_MAX + 1];
static int g_rtl_start_result = -1;
/* Issue #578: a device failure (this native code; 0: none) the next start latches as an open's before it returns, as
   a device that does not open does (an Airspy's airspy_source_open(), an RTL-SDR's USB open). One-shot. */
static int g_rtl_start_latches_code = 0;
/* Issue #1027: a device failure (this native code; 0: none) the next start latches after its device opened, a failure
   that is not an open's, as an Airspy's monitor thread does when the device stops right after the start launched it
   (airspy_monitor()). One-shot. */
static int g_rtl_start_ends_code = 0;
/* Issue #578: 1 has the next start's device open first (dsd_input_failure_open_succeeded(): every radio open takes back
   an earlier open's failure, issue #1027), whether the start then fails or latches a failure after it. One-shot. A
   start that succeeds opens its device whatever this says. */
static int g_rtl_start_clears_latch = 0;
/* Issue #1027: a receiver ending (this native code; 0: none) the next stop publishes, as a USB receiver's verdict that
   races the stop does (rtl_device_end_for_receiver()). One-shot. */
static int g_rtl_stop_ends_code = 0;
/* A newer open's failure (TIMEOUT with this code) the stop writes, and the latch's write count after it. */
static int g_rtl_stop_opens_code = 0;
static unsigned int g_rtl_stop_opens_generation = 0U;
/* Issue #578: whether the last create was handed an I/Q capture request, and how many creates were. */
static int g_rtl_create_capture = -1;
static int g_rtl_create_captures = 0;
/* The squelch the last create opened on: the setting and whether it was the analog default (issue #899). */
static int g_rtl_create_squelch_default = -1;
static int g_rtltcp_autotune_result = 0;

/* No rigctl peer is asked anything here (issue #621): the width and -B services' follow finds none, and
   APP_CONTROL_RIGCTL_PASSBAND and APP_COMMAND_QUEUE drive the peer. */
int
dsd_engine_scan_rigctl_apply_modulation(const dsd_opts* opts, const dsd_state* state) {
    (void)opts;
    (void)state;
    return -1;
}

void
p25_sm_tick_guard_enter(void) {
    g_p25_tick_guard_enter_calls++;
    if (g_p25_tick_guard_depth != 0) {
        g_p25_tick_guard_errors++;
    }
    g_p25_tick_guard_depth++;
}

void
p25_sm_tick_guard_leave(void) {
    g_p25_tick_guard_leave_calls++;
    if (g_p25_tick_guard_depth != 1) {
        g_p25_tick_guard_errors++;
    }
    g_p25_tick_guard_depth--;
}

static void
note_rtl_lifecycle_call(void) {
    if (g_p25_tick_guard_depth != 1) {
        g_rtl_lifecycle_outside_guard++;
    }
}

/* Issue #644: the scans told a stream stops (they note a pending tune) and the stop count each saw; then told where it
   reopened, with the start count then and what each was told. */
static int g_scan_stream_stopping_calls = 0;
static int g_scan_stream_stopping_before_stop = 0;
static int g_scan_stream_reopened_calls = 0;
static int g_scan_stream_reopened_after_starts = 0;
static int g_scan_stream_reopened_opened = -1;

void
dsd_engine_manual_tune_stream_stopping(const dsd_opts* opts, const dsd_state* state) {
    (void)opts;
    (void)state;
    g_scan_stream_stopping_calls++;
}

void
dsd_engine_channel_scan_stream_stopping(const dsd_opts* opts, const dsd_state* state) {
    (void)opts;
    (void)state;
    g_scan_stream_stopping_calls++;
}

static void
note_scan_stream_reopened(int opened) {
    g_scan_stream_reopened_calls++;
    g_scan_stream_reopened_after_starts = g_rtl_start_calls;
    g_scan_stream_reopened_opened = opened;
}

void
dsd_engine_manual_tune_stream_reopened(const dsd_opts* opts, const dsd_state* state, int opened) {
    (void)opts;
    (void)state;
    note_scan_stream_reopened(opened);
}

void
dsd_engine_channel_scan_stream_reopened(const dsd_opts* opts, const dsd_state* state, int opened) {
    (void)opts;
    (void)state;
    note_scan_stream_reopened(opened);
}

void
dsd_engine_trunk_scan_stream_stopping(const dsd_opts* opts, const dsd_state* state) {
    (void)opts;
    (void)state;
    g_scan_stream_stopping_calls++;
}

void
dsd_engine_trunk_scan_stream_reopened(const dsd_opts* opts, dsd_state* state, int opened) {
    (void)opts;
    (void)state;
    note_scan_stream_reopened(opened);
}

int
rtl_stream_stop(RtlSdrContext* ctx) {
    (void)ctx;
    note_rtl_lifecycle_call();
    g_rtl_stop_calls++;
    g_scan_stream_stopping_before_stop = g_scan_stream_stopping_calls;
    if (g_rtl_stop_ends_code != 0) {
        dsd_input_failure_report_receiver_end(DSD_INPUT_FAILURE_DEVICE, g_rtl_stop_ends_code);
        g_rtl_stop_ends_code = 0;
    }
    if (g_rtl_stop_opens_code != 0) {
        dsd_input_failure_report_open(DSD_INPUT_FAILURE_TIMEOUT, g_rtl_stop_opens_code);
        g_rtl_stop_opens_code = 0;
        dsd_input_failure_record now;
        dsd_input_failure_get_record(&now);
        g_rtl_stop_opens_generation = now.generation;
    }
    return 0;
}

int
rtl_stream_destroy(RtlSdrContext* ctx) {
    (void)ctx;
    note_rtl_lifecycle_call();
    g_rtl_destroy_calls++;
    return 0;
}

/* The app-control latch of a sealed I/Q capture (issue #806 X9), which every stream start takes; none is posted here. */
void
dsd_app_take_capture_stopped(dsd_opts* opts, dsd_state* state) {
    (void)opts;
    (void)state;
}

/* The notice a restart that turned the I/Q capture off posts (issue #743 B16); APP_COMMAND_QUEUE covers it. */
void
dsd_app_note_capture_stopped_at_restart(void) {}

int
rtl_stream_create(dsd_opts* opts, RtlSdrContext** out_ctx) {
    note_rtl_lifecycle_call();
    g_rtl_create_calls++;
    g_rtl_create_capture = opts ? opts->iq_capture_requested : -1;
    g_rtl_create_captures += g_rtl_create_capture == 1;
    if (opts) {
        g_rtl_create_squelch_default = opts->squelch_default_state == DSD_SQUELCH_DEFAULT_APPLIED;
        /* The dongle the open selects is the one its spec names (handed back to the options); a serial the test made
           missing opens nothing. */
        int index = 0;
        char serial[DSD_RTL_SERIAL_MAX + 1];
        serial[0] = '\0';
        const dsd_rtl_dev_kind kind = dsd_rtl_spec_device(opts->audio_in_dev, &index, serial, sizeof serial);
        if (kind == DSD_RTL_DEV_SERIAL && g_rtl_missing_serial[0] != '\0'
            && strcmp(serial, g_rtl_missing_serial) == 0) {
            if (out_ctx) {
                *out_ctx = NULL;
            }
            return -1;
        }
        if (g_rtl_create_result == 0) {
            (void)dsd_rtl_spec_select_device(opts, opts->audio_in_dev);
        }
        g_rtl_opened_index = opts->rtl_dev_index;
        DSD_SNPRINTF(g_rtl_opened_serial, sizeof g_rtl_opened_serial, "%s", opts->rtl_dev_serial);
    }
    if (out_ctx) {
        *out_ctx = g_rtl_create_result == 0 ? (RtlSdrContext*)out_ctx : NULL;
    }
    return g_rtl_create_result;
}

int
rtl_stream_start_gated(RtlSdrContext* ctx, const rtl_stream_start_gate* start_gate) {
    (void)ctx;
    (void)start_gate;
    note_rtl_lifecycle_call();
    g_rtl_start_calls++;
    if (g_rtl_start_clears_latch || (g_rtl_start_result == 0 && g_rtl_start_latches_code == 0)) {
        dsd_input_failure_open_succeeded();
        g_rtl_start_clears_latch = 0;
    }
    if (g_rtl_start_latches_code != 0) {
        dsd_input_failure_report_open(DSD_INPUT_FAILURE_DEVICE, g_rtl_start_latches_code);
        g_rtl_start_latches_code = 0;
    }
    if (g_rtl_start_ends_code != 0) {
        dsd_input_failure_report(DSD_INPUT_FAILURE_DEVICE, g_rtl_start_ends_code);
        g_rtl_start_ends_code = 0;
    }
    return g_rtl_start_result;
}

/* No replay stream runs here: a replay's run-time re-plan (issue #701) is APP_COMMAND_QUEUE's. */
int
rtl_stream_replay_replan_check(const dsd_opts* opts, uint32_t* out_dsp_rate_hz, int* out_resampled, char* why,
                               size_t why_size) {
    (void)opts;
    (void)out_dsp_rate_hz;
    (void)out_resampled;
    (void)why;
    (void)why_size;
    return RTL_STREAM_REPLAN_NO_REPLAY;
}

int
rtl_stream_replay_replan_check_request(const dsd_opts* opts, const rtl_stream_replay_request* req,
                                       uint32_t* out_dsp_rate_hz, int* out_resampled, char* why, size_t why_size) {
    (void)opts;
    (void)req;
    (void)out_dsp_rate_hz;
    (void)out_resampled;
    (void)why;
    (void)why_size;
    return RTL_STREAM_REPLAN_NO_REPLAY;
}

int
rtl_stream_replay_checkpoint(dsd_iq_replay_checkpoint* out) {
    (void)out;
    return -1;
}

/* What the last start recorded when its analog channel check refused it (issue #578): set by each case. */
static int g_start_refused;
static int g_start_refused_kind;
static int g_start_refused_width_hz;
static int g_start_refused_rate_hz;

/* Whether the last start opened the I/Q capture writer (issue #578): the wording of a recovery restart's log follows
   it, which APP_COMMAND_QUEUE checks. */
int
rtl_stream_start_opened_capture(void) {
    return 0;
}

int
rtl_stream_start_analog_refusal(int* out_kind, int* out_width_hz, int* out_rate_hz) {
    if (!g_start_refused) {
        return 0;
    }
    if (out_kind) {
        *out_kind = g_start_refused_kind;
    }
    if (out_width_hz) {
        *out_width_hz = g_start_refused_width_hz;
    }
    if (out_rate_hz) {
        *out_rate_hz = g_start_refused_rate_hz;
    }
    return 1;
}

int
rtl_stream_airspy_controls(const dsd_airspy_config* config) {
    (void)config;
    return 0;
}

int
rtl_stream_airspy_info(dsd_airspy_info* info) {
    (void)info;
    return 0;
}

int
rtl_stream_request_ppm(dsd_opts* opts, int ppm) {
    if (!opts) {
        return -1;
    }
    if (ppm < -200) {
        ppm = -200;
    }
    if (ppm > 200) {
        ppm = 200;
    }
    opts->rtlsdr_ppm_error = ppm;
    return 0;
}

/* A restart under a trunk scan puts its configured tuner autogain on the stream (issue #518 follow-up); none runs here. */
void
rtl_stream_enforce_tuner_autogain(int onoff) {
    (void)onoff;
}

/* The squelch the services hand the demod: a level, or an auto squelch whole (issue #518 follow-up). */
static int g_squelch_level_pushes;
static float g_squelch_level_pushed;
static int g_squelch_setting_pushes;
static dsd_squelch_setting g_squelch_setting_pushed;

void
rtl_stream_set_channel_squelch(float level) {
    g_squelch_level_pushes++;
    g_squelch_level_pushed = level;
}

void
rtl_stream_set_channel_squelch_setting(const dsd_squelch_setting* setting) {
    g_squelch_setting_pushes++;
    g_squelch_setting_pushed = *setting;
}

/* The stream hook's level setter, as the engine installs it: the demod keeps the threshold as a float. */
static void
push_channel_squelch_level(double mean_power) {
    rtl_stream_set_channel_squelch((float)mean_power);
}

/* The retune's new-channel mark (issue #899), which no case here reads: these services retune through the stubs
   above. */
void
rtl_stream_prepare_retune_new_channel_for_target(uint32_t target_freq_hz, int new_channel) {
    (void)target_freq_hz;
    (void)new_channel;
}

void
rtl_stream_clear_pending_retune_profile(void) {}

int
rtl_stream_set_bias_tee(int on) {
    (void)on;
    return 0;
}

/* The receiver can always take a control here (issue #518 D6: no reset, no lost rtl_tcp server). */
int
rtl_stream_control_unavailable(void) {
    return 0;
}

int
rtl_stream_set_rtltcp_autotune(int onoff) {
    (void)onoff;
    return g_rtltcp_autotune_result;
}

static int g_auto_ppm_asked = -1;
static int g_iq_balance_asked = -1;
static int g_iq_dc_asked = -1;

void
rtl_stream_set_auto_ppm(int onoff) {
    g_auto_ppm_asked = onoff;
}

void
rtl_stream_set_iq_front_end(int iq_balance, int iq_dc_block) {
    g_iq_balance_asked = iq_balance;
    g_iq_dc_asked = iq_dc_block;
}

/* The front-end calls the NFM width services make (issue #525), answered and recorded here: the running front end's
   check, the demod rate it publishes, and the publish of an accepted width (symbol_profile.c, which holds the record
   of queued receive requests and is covered by APP_COMMAND_QUEUE). */
static int g_analog_check_result;
static int g_analog_check_calls;
static int g_demod_rate_hz;
static int g_nfm_publish_calls;
static int g_nfm_publish_width_hz;
/* The analog kind of the last width published, and what the running front end's check was asked (issue #524). */
static int g_width_publish_kind;
static int g_analog_check_kind;
static int g_analog_check_width_hz;
/* What the publish answers: -1 is a front end that refused the request after all (a retune moved its rate). */
static int g_nfm_publish_result;

int
rtl_stream_check_analog_profile(int family, int kind, int width_hz) {
    (void)family;
    g_analog_check_kind = kind;
    g_analog_check_width_hz = width_hz;
    g_analog_check_calls++;
    return g_analog_check_result;
}

int
rtl_stream_get_demod_rate_hz(void) {
    return g_demod_rate_hz;
}

/* The stopped IF audio input's band check (issue #1027): what it was asked, and its answer (0: refused). */
static int g_fits_band_calls;
static int g_fits_band_kind;
static int g_fits_band_width_hz;
static int g_fits_band_rate_hz;
static int g_fits_band_band_hz;
static int g_fits_band_live;
static int g_fits_band_result = 1;

int
rtl_stream_analog_fits_band(int kind, int width_hz, int rate_hz, int band_hz, int live, char* err, size_t err_size) {
    g_fits_band_calls++;
    g_fits_band_kind = kind;
    g_fits_band_width_hz = width_hz;
    g_fits_band_rate_hz = rate_hz;
    g_fits_band_band_hz = band_hz;
    g_fits_band_live = live;
    if (!g_fits_band_result && err && err_size > 0U) {
        DSD_SNPRINTF(err, err_size, "%s", "NFM bandwidth 16 kHz is wider than the 15 kHz of channel; set it lower");
    }
    return g_fits_band_result;
}

/* The request rate when a case sets one apart from the metrics rate (a retune the metrics have not caught up with);
   -1 follows g_demod_rate_hz. */
static int g_request_rate_hz = -1;

/* The rate a running stream holds analog requests to, which a channel-map import holds its nfm rows to. */
int
rtl_stream_get_request_rate_hz(void) {
    return g_request_rate_hz >= 0 ? g_request_rate_hz : g_demod_rate_hz;
}

/* The analog width view's reading of the unset NFM default where the channel filter runs but the rate cannot realize
   the default: the legacy WIDE plan's passband, which no rate these cases run at falls back on. */
int
dsd_channel_lpf_legacy_wide_width_hz(int rate_hz) {
    (void)rate_hz;
    return 0;
}

int
svc_publish_analog_bandwidth(const dsd_opts* opts, const dsd_state* state, int kind, int configured_before_hz) {
    (void)state;
    (void)configured_before_hz;
    g_nfm_publish_calls++;
    g_width_publish_kind = kind;
    g_nfm_publish_width_hz =
        opts ? (kind == DSD_ANALOG_DEMOD_AM ? opts->analog_am_bandwidth_hz : opts->analog_nfm_bandwidth_hz) : -1;
    return g_nfm_publish_result;
}

/* A channel-map adopt or clear leaves the scan through app-control's record of the leave (symbol_profile.c, not linked
   here, which APP_COMMAND_QUEUE drives): the engine's leave, as the stubs run it. */
int
svc_leave_channel_scan(dsd_opts* opts, dsd_state* state) {
    return dsd_engine_channel_scan_leave(opts, state);
}

/* Nor its record of a trunk-scan pause or resume (issue #671): the engine's, as the stubs run them. */
int
svc_trunk_scan_pause_and_record(dsd_opts* opts, dsd_state* state, dsd_trunk_scan_pause_kind kind,
                                dsd_trunk_scan_leave_report* out) {
    return dsd_engine_trunk_scan_pause_ex_locked(opts, state, kind, out);
}

int
svc_trunk_scan_resume_and_record(dsd_opts* opts, dsd_state* state, dsd_trunk_scan_leave_report* out) {
    return dsd_engine_trunk_scan_resume_ex_locked(opts, state, out);
}

dsd_scan_goto_result
svc_trunk_scan_goto_and_record(dsd_opts* opts, dsd_state* state, int index, dsd_trunk_scan_goto_report* out) {
    return dsd_engine_trunk_scan_goto_locked(opts, state, index, out);
}

static int
expect_int(const char* tag, int got, int want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "%s: got %d want %d\n", tag, got, want);
        return 1;
    }
    return 0;
}

static int
expect_uint(const char* tag, unsigned got, unsigned want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "%s: got %u want %u\n", tag, got, want);
        return 1;
    }
    return 0;
}

static int
expect_ull(const char* tag, unsigned long long got, unsigned long long want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "%s: got %llu want %llu\n", tag, got, want);
        return 1;
    }
    return 0;
}

static int
expect_double(const char* tag, double got, double want) {
    if (fabs(got - want) > 1.0e-9) {
        DSD_FPRINTF(stderr, "%s: got %.3f want %.3f\n", tag, got, want);
        return 1;
    }
    return 0;
}

static int
expect_str(const char* tag, const char* got, const char* want) {
    if (strcmp(got, want) != 0) {
        DSD_FPRINTF(stderr, "%s: got '%s' want '%s'\n", tag, got, want);
        return 1;
    }
    return 0;
}

/* The input failure the session has latched (dsd_input_failure_get()) is @p kind with @p code. */
static int
expect_input_failure(const char* tag, int kind, int code) {
    dsd_input_failure failure;
    dsd_input_failure_get(&failure);
    return expect_int(tag, failure.kind, kind) | expect_int(tag, failure.native_code, code);
}

static int
test_mute_and_protocol_inversion_toggles(void) {
    int rc = 0;
    static dsd_opts opts;
    DSD_MEMSET(&opts, 0, sizeof(opts));

    rc |= expect_int("all mutes null guard", svc_toggle_all_mutes(NULL), -1);
    opts.unmute_encrypted_p25 = 0;
    opts.dmr_mute_encL = 1;
    opts.dmr_mute_encR = 0;
    rc |= expect_int("all mutes toggle success", svc_toggle_all_mutes(&opts), 0);
    rc |= expect_int("p25 unmute toggled", opts.unmute_encrypted_p25, 1);
    rc |= expect_int("dmr left mute toggled", opts.dmr_mute_encL, 0);
    rc |= expect_int("dmr right mute toggled", opts.dmr_mute_encR, 1);

    opts.inverted_dmr = 0;
    opts.inverted_dpmr = 1;
    opts.inverted_x2tdma = 1;
    opts.inverted_ysf = 0;
    opts.inverted_m17 = 1;
    svc_toggle_inv_dmr(&opts);
    svc_toggle_inv_dpmr(&opts);
    svc_toggle_inv_x2(&opts);
    svc_toggle_inv_m17(&opts);
    rc |= expect_int("dmr protocol inversion toggled independently", opts.inverted_dmr, 1);
    rc |= expect_int("dpmr protocol inversion toggled independently", opts.inverted_dpmr, 0);
    rc |= expect_int("x2 protocol inversion toggled independently", opts.inverted_x2tdma, 0);
    rc |= expect_int("m17 protocol inversion toggled independently", opts.inverted_m17, 0);
    rc |= expect_int("ysf inversion unchanged by specific toggles", opts.inverted_ysf, 0);

    return rc;
}

// Per-call WAV switched on mid-call holds only what follows, so each recording is stamped with the decode time it was
// opened; the rdio-scanner sidecar starts there rather than at the call's start (#673).
static int
test_enable_per_call_wav_stamps_open_time(void) {
    static dsd_opts opts;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_SNPRINTF(opts.wav_out_dir, sizeof(opts.wav_out_dir), "%s", ".");
    const time_t opened = (time_t)1700000123;
    dsd_decode_clock_use_test((uint64_t)opened * UINT64_C(1000000000));
    (void)svc_enable_per_call_wav(&opts, NULL);
    int rc = expect_int("slot 1 per-call WAV stamped with its open time", opts.wav_out_open_time == opened, 1);
    rc |= expect_int("slot 2 per-call WAV stamped with its open time", opts.wav_out_open_timeR == opened, 1);
    dsd_decode_clock_use_system();
    return rc;
}

static int
test_lrrp_event_log_and_history_state(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    static Event_History_I histories[2];
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(histories, 0, sizeof(histories));

    rc |= expect_int("lrrp home null opts", svc_lrrp_set_home(NULL), -1);
    rc |= expect_int("lrrp home success", svc_lrrp_set_home(&opts), 0);
    rc |= expect_int("lrrp home enables output", opts.lrrp_file_output, 1);
    rc |= expect_str("lrrp home path expanded", opts.lrrp_out_file, "~/lrrp.txt");
    rc |= expect_int("lrrp custom null opts", svc_lrrp_set_custom(NULL, "x.lrrp"), -1);
    rc |= expect_int("lrrp custom empty path", svc_lrrp_set_custom(&opts, ""), -1);
    rc |= expect_int("lrrp dsdp success", svc_lrrp_set_dsdp(&opts), 0);
    rc |= expect_int("lrrp dsdp enables output", opts.lrrp_file_output, 1);
    rc |= expect_str("lrrp dsdp path", opts.lrrp_out_file, "DSDPlus.LRRP");
    rc |= expect_int("lrrp custom success", svc_lrrp_set_custom(&opts, "custom.lrrp"), 0);
    rc |= expect_str("lrrp custom path", opts.lrrp_out_file, "custom.lrrp");
    svc_lrrp_disable(&opts);
    rc |= expect_int("lrrp disable clears flag", opts.lrrp_file_output, 0);
    rc |= expect_int("lrrp disable clears path", opts.lrrp_out_file[0], '\0');

    rc |= expect_int("event log null opts", svc_set_event_log(NULL, "events.log"), -1);
    rc |= expect_int("event log empty path", svc_set_event_log(&opts, ""), -1);
    rc |= expect_int("event log valid path", svc_set_event_log(&opts, "events.log"), 0);
    rc |= expect_str("event log stores path", opts.event_out_file, "events.log");
    svc_disable_event_log(&opts);
    rc |= expect_int("event log disable clears path", opts.event_out_file[0], '\0');

    DSD_SNPRINTF(histories[0].Event_History_Items[0].event_string,
                 sizeof(histories[0].Event_History_Items[0].event_string), "%s", "slot0");
    histories[0].Event_History_Items[0].source_id = 1234U;
    DSD_SNPRINTF(histories[1].Event_History_Items[254].event_string,
                 sizeof(histories[1].Event_History_Items[254].event_string), "%s", "slot1");
    histories[1].Event_History_Items[254].source_id = 5678U;
    state.event_history_s = histories;
    svc_reset_event_history(&state);
    rc |= expect_int("history slot0 event reset", histories[0].Event_History_Items[0].event_string[0], '\0');
    rc |= expect_uint("history slot0 source reset", histories[0].Event_History_Items[0].source_id, 0U);
    rc |= expect_int("history slot1 event reset", histories[1].Event_History_Items[254].event_string[0], '\0');
    rc |= expect_uint("history slot1 source reset", histories[1].Event_History_Items[254].source_id, 0U);

    return rc;
}

static int
test_p2_trunking_and_slot_controls(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));

    svc_set_p2_params(&state, 0xFFFFFFULL, 0xFFFFULL, 0xFFFFULL);
    rc |= expect_ull("p2 wacn clamps to 20 bits", state.p2_wacn, 0xFFFFFULL);
    rc |= expect_ull("p2 sysid clamps to 12 bits", state.p2_sysid, 0xFFFULL);
    rc |= expect_ull("p2 cc clamps to 12 bits", state.p2_cc, 0xFFFULL);
    rc |= expect_int("p2 hardset enabled when all fields nonzero", state.p2_hardset, 1);
    svc_set_p2_params(&state, 0, 1, 1);
    rc |= expect_int("p2 hardset disabled when any field zero", state.p2_hardset, 0);

    svc_set_tg_hold(&state, 65535U);
    rc |= expect_uint("tg hold stored", state.tg_hold, 65535U);
    svc_set_hangtime(&opts, -2.5);
    rc |= expect_double("negative hangtime clamps to zero", opts.trunk_hangtime, 0.0);
    svc_set_hangtime(&opts, 3.25);
    rc |= expect_double("positive hangtime stored", opts.trunk_hangtime, 3.25);

    svc_set_rigctl_setmod_bw(&opts, -10);
    rc |= expect_int("negative setmod bandwidth clamps low", opts.setmod_bw, 0);
    svc_set_rigctl_setmod_bw(&opts, 99999);
    rc |= expect_int("setmod bandwidth clamps high", opts.setmod_bw, 25000);
    svc_set_rigctl_setmod_bw(&opts, 12500);
    rc |= expect_int("setmod bandwidth stores in range", opts.setmod_bw, 12500);
    /* Issue #621: the -B command's service stores and clamps the same way with no rigctl peer to ask, and says why it
       cannot store without options. */
    {
        char why[96];
        rc |= expect_int("setmod apply without a peer",
                         svc_apply_rigctl_setmod_bw(&opts, &state, 30000, 0, why, sizeof why), 0);
        rc |= expect_int("setmod apply clamps", opts.setmod_bw, 25000);
        rc |= expect_str("setmod apply leaves no reason", why, "");
        rc |= expect_int("setmod apply without options",
                         svc_apply_rigctl_setmod_bw(NULL, &state, 12500, 0, why, sizeof why), -1);
        rc |= expect_str("setmod apply without options says why", why,
                         "Rigctl setmod BW: no decoder options to set it in");
        svc_set_rigctl_setmod_bw(&opts, 12500);
    }

    svc_toggle_reverse_mute(&opts);
    svc_toggle_lcw_retune(&opts);
    svc_toggle_dmr_le(&opts);
    rc |= expect_int("reverse mute toggled", opts.reverse_mute, 1);
    rc |= expect_int("lcw retune toggled", opts.p25_lcw_retune, 1);
    rc |= expect_int("dmr little-endian toggled", opts.dmr_le, 1);

    svc_set_slot_pref(&opts, -1);
    rc |= expect_int("slot preference clamps low", opts.slot_preference, 0);
    svc_set_slot_pref(&opts, 2);
    rc |= expect_int("slot preference stores auto", opts.slot_preference, 2);
    svc_set_slot_pref(&opts, 42);
    rc |= expect_int("slot preference clamps high", opts.slot_preference, 2);
    svc_set_slots_onoff(&opts, 1);
    rc |= expect_int("slot mask enables slot1", opts.slot1_on, 1);
    rc |= expect_int("slot mask disables slot2", opts.slot2_on, 0);
    svc_set_slots_onoff(&opts, 2);
    rc |= expect_int("slot mask disables slot1", opts.slot1_on, 0);
    rc |= expect_int("slot mask enables slot2", opts.slot2_on, 1);
    svc_set_slots_onoff(&opts, 3);
    rc |= expect_int("slot mask enables both slot1", opts.slot1_on, 1);
    rc |= expect_int("slot mask enables both slot2", opts.slot2_on, 1);

    return rc;
}

static int
test_payload_symbol_and_pulse_state(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));

    /* The Pulse output moves through the output switch (issue #1020), which writes the options itself; the service
       writes nothing of its own, so a device that does not open leaves them as they were. */
    g_output_switch_calls = 0;
    rc |= expect_int("pulse output null opts", svc_set_pulse_output(NULL, "1"), -1);
    rc |= expect_int("pulse output null opts asks nothing", g_output_switch_calls, 0);
    static char long_name[DSD_AUDIO_DEVICE_NAME_MAX + 2];
    DSD_MEMSET(long_name, 'n', DSD_AUDIO_DEVICE_NAME_MAX + 1);
    rc |= expect_int("pulse output name too long", svc_set_pulse_output(&opts, long_name), -1);
    rc |= expect_int("pulse output name too long asks nothing", g_output_switch_calls, 0);
    DSD_SNPRINTF(opts.audio_out_dev, sizeof opts.audio_out_dev, "%s", "udp:127.0.0.1:23456");
    opts.audio_out_type = 8;
    g_output_switch_result = 0;
    rc |= expect_int("pulse output valid index", svc_set_pulse_output(&opts, "2"), 0);
    rc |= expect_int("pulse output switches", g_output_switch_calls, 1);
    rc |= expect_str("pulse output device asked for", g_output_switch_name, "2");
    g_output_switch_result = -1;
    rc |= expect_int("pulse output that does not open", svc_set_pulse_output(&opts, ":USB"), -1);
    rc |= expect_str("a ':'-led name goes whole", g_output_switch_name, ":USB");
    rc |= expect_str("a failed switch leaves the spec", opts.audio_out_dev, "udp:127.0.0.1:23456");
    rc |= expect_int("a failed switch leaves the output type", opts.audio_out_type, 8);
    g_output_switch_result = 0;
    rc |= expect_int("pulse output default device", svc_set_pulse_output(&opts, ""), 0);
    rc |= expect_str("the default device is asked for as \"\"", g_output_switch_name, "");
    opts.audio_out_type = 0;

    /* Pulse input is an input switch (issue #634): the device asked for, "" for the default. */
    reset_switch_stub(DSD_AUDIO_INPUT_SWITCHED);
    rc |= expect_int("pulse input null opts", svc_set_pulse_input(NULL, &state, "1"), DSD_AUDIO_INPUT_KEPT);
    rc |= expect_int("pulse input null device", svc_set_pulse_input(&opts, &state, NULL), DSD_AUDIO_INPUT_KEPT);
    rc |= expect_int("pulse input asks nothing when refused", g_switch_calls, 0);
    rc |= expect_int("pulse input valid index", svc_set_pulse_input(&opts, &state, "3"), DSD_AUDIO_INPUT_SWITCHED);
    rc |= expect_int("pulse input switches", g_switch_calls, 1);
    rc |= expect_int("pulse input kind", (int)g_switch_kind, (int)DSD_AUDIO_INPUT_PULSE);
    rc |= expect_str("pulse input device", g_switch_path, "3");
    reset_switch_stub(DSD_AUDIO_INPUT_KEPT);
    rc |= expect_int("pulse input failure", svc_set_pulse_input(&opts, &state, ""), DSD_AUDIO_INPUT_KEPT);
    rc |= expect_str("pulse input default device", g_switch_path, "");
    rc |= expect_int("pulse input default device given", g_switch_path_null, 0);

    /* Stop replay goes to the configured Pulse device. */
    reset_switch_stub(DSD_AUDIO_INPUT_SWITCHED);
    rc |= expect_int("stop playback switches", svc_stop_playback(&opts, &state), DSD_AUDIO_INPUT_SWITCHED);
    rc |= expect_int("stop playback kind", (int)g_switch_kind, (int)DSD_AUDIO_INPUT_PULSE);
    rc |= expect_int("stop playback configured device", g_switch_path_null, 1);
    return rc;
}

/* The input switch requests the menu services build (issue #634). */
static int
test_input_switch_requests(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));

    reset_switch_stub(DSD_AUDIO_INPUT_SWITCHED);
    g_path_kind = DSD_AUDIO_INPUT_SYMBOL_FLT;
    rc |= expect_int("file in follows -i", svc_open_audio_file_in(&opts, &state, "c.raw"), DSD_AUDIO_INPUT_SWITCHED);
    rc |= expect_int("file in kind is the path's", (int)g_switch_kind, (int)DSD_AUDIO_INPUT_SYMBOL_FLT);
    rc |= expect_str("file in path", g_switch_path, "c.raw");
    reset_switch_stub(DSD_AUDIO_INPUT_SWITCHED);
    rc |= expect_int("file in empty path", svc_open_audio_file_in(&opts, &state, ""), DSD_AUDIO_INPUT_KEPT);
    rc |= expect_int("file in null path", svc_open_audio_file_in(&opts, &state, NULL), DSD_AUDIO_INPUT_KEPT);
    rc |= expect_int("file in asks nothing for no path", g_switch_calls, 0);

    rc |= expect_int("symbol stream", svc_open_symbol_stream_in(&opts, &state, "s.sym"), DSD_AUDIO_INPUT_SWITCHED);
    rc |= expect_int("symbol stream kind", (int)g_switch_kind, (int)DSD_AUDIO_INPUT_SYMBOL_FLT);
    rc |= expect_int("symbol bin", svc_open_symbol_in(&opts, &state, "cap.bin"), DSD_AUDIO_INPUT_SWITCHED);
    rc |= expect_int("symbol bin kind", (int)g_switch_kind, (int)DSD_AUDIO_INPUT_SYMBOL_BIN);
    rc |= expect_str("symbol bin path", g_switch_path, "cap.bin");
    reset_switch_stub(DSD_AUDIO_INPUT_KEPT);
    rc |= expect_int("symbol bin missing file", svc_open_symbol_in(&opts, &state, "missing.bin"), DSD_AUDIO_INPUT_KEPT);
    rc |= expect_int("symbol bin empty path", svc_open_symbol_in(&opts, &state, ""), DSD_AUDIO_INPUT_KEPT);
    rc |= expect_int("symbol bin empty path asks nothing", g_switch_calls, 1);

    reset_switch_stub(DSD_AUDIO_INPUT_RESTARTED);
    rc |= expect_int("udp input", svc_udp_input_config(&opts, &state, "0.0.0.0", 7360), DSD_AUDIO_INPUT_RESTARTED);
    rc |= expect_int("udp kind", (int)g_switch_kind, (int)DSD_AUDIO_INPUT_UDP);
    rc |= expect_str("udp bind", g_switch_host, "0.0.0.0");
    rc |= expect_int("udp port", g_switch_port, 7360);
    rc |= expect_int("udp null opts", svc_udp_input_config(NULL, &state, "0.0.0.0", 7360), DSD_AUDIO_INPUT_KEPT);
    rc |= expect_int("udp null state", svc_udp_input_config(&opts, NULL, "0.0.0.0", 7360), DSD_AUDIO_INPUT_KEPT);
    return rc;
}

/* The engine modes that read no input a switch would open (issue #634). */
static int
test_input_switch_unsupported_modes(void) {
    int rc = 0;
    static dsd_opts opts;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    rc |= expect_int("live decoding switches", svc_input_switch_unsupported(&opts) == NULL, 1);
    rc |= expect_int("no session", svc_input_switch_unsupported(NULL) != NULL, 1);
    opts.playfiles = 1;
    rc |= expect_int("mbe playback", svc_input_switch_unsupported(&opts) != NULL, 1);
    opts.playfiles = 0;
    opts.m17decoderip = 1;
    rc |= expect_int("m17 ip frames", svc_input_switch_unsupported(&opts) != NULL, 1);
    opts.m17decoderip = 0;
    opts.m17encoderbrt = 1;
    rc |= expect_int("m17 bert", svc_input_switch_unsupported(&opts) != NULL, 1);
    opts.m17encoderbrt = 0;
    opts.m17encoderpkt = 1;
    rc |= expect_int("m17 packet", svc_input_switch_unsupported(&opts) != NULL, 1);
    opts.m17encoderpkt = 0;
    opts.m17encoder = 1;
    rc |= expect_int("m17 stream encoder", svc_input_switch_unsupported(&opts) != NULL, 1);

    DSD_MEMSET(&opts, 0, sizeof(opts));
    const int playback_types[] = {AUDIO_IN_WAV, AUDIO_IN_SYMBOL_BIN, AUDIO_IN_SYMBOL_FLT};
    for (size_t i = 0; i < sizeof playback_types / sizeof playback_types[0]; i++) {
        opts.audio_in_type = playback_types[i];
        rc |= expect_int("a file is a playback", svc_playback_running(&opts), 1);
    }
    const int live_types[] = {AUDIO_IN_PULSE, AUDIO_IN_UDP, AUDIO_IN_TCP, AUDIO_IN_RTL, AUDIO_IN_STDIN};
    for (size_t i = 0; i < sizeof live_types / sizeof live_types[0]; i++) {
        opts.audio_in_type = live_types[i];
        rc |= expect_int("a live input is no playback", svc_playback_running(&opts), 0);
    }
    rc |= expect_int("no options, no playback", svc_playback_running(NULL), 0);
    return rc;
}

/* The device Input > Switch source > RTL-SDR opens (issue #634). */
static int
test_rtl_row_destination(void) {
    int rc = 0;
    static dsd_opts opts;
    char dev[64];
    DSD_MEMSET(&opts, 0, sizeof(opts));

    DSD_SNPRINTF(opts.audio_in_dev, sizeof opts.audio_in_dev, "%s", "soapy:driver=x");
    svc_rtl_row_destination(&opts, dev, sizeof dev);
    rc |= expect_str("a running soapy spec stays", dev, "soapy:driver=x");
    DSD_SNPRINTF(opts.audio_in_dev, sizeof opts.audio_in_dev, "%s", "airspy");
    DSD_SNPRINTF(opts.radio_in_dev, sizeof opts.radio_in_dev, "%s", "soapy:driver=x");
    svc_rtl_row_destination(&opts, dev, sizeof dev);
    rc |= expect_str("from airspy, the remembered radio", dev, "soapy:driver=x");
    opts.radio_in_dev[0] = '\0';
    svc_rtl_row_destination(&opts, dev, sizeof dev);
    rc |= expect_str("from airspy with nothing remembered: rtl", dev, "rtl");
    DSD_SNPRINTF(opts.radio_in_dev, sizeof opts.radio_in_dev, "%s", "soapy:driver=x");
    DSD_SNPRINTF(opts.audio_in_dev, sizeof opts.audio_in_dev, "%s", "pulse");
    svc_rtl_row_destination(&opts, dev, sizeof dev);
    rc |= expect_str("pcm goes back to the remembered radio", dev, "soapy:driver=x");
    DSD_SNPRINTF(opts.radio_in_dev, sizeof opts.radio_in_dev, "%s", "rtltcp:host:1234");
    DSD_SNPRINTF(opts.audio_in_dev, sizeof opts.audio_in_dev, "%s", "udp:127.0.0.1:7355");
    svc_rtl_row_destination(&opts, dev, sizeof dev);
    rc |= expect_str("pcm goes back to rtl_tcp", dev, "rtltcp:host:1234");
    DSD_SNPRINTF(opts.radio_in_dev, sizeof opts.radio_in_dev, "%s", "airspy:serial=1");
    svc_rtl_row_destination(&opts, dev, sizeof dev);
    rc |= expect_str("a remembered airspy is not the rtl row's", dev, "rtl");
    opts.radio_in_dev[0] = '\0';
    svc_rtl_row_destination(&opts, dev, sizeof dev);
    rc |= expect_str("no radio ran: rtl", dev, "rtl");
    svc_rtl_row_destination(NULL, dev, sizeof dev);
    rc |= expect_str("no options: rtl", dev, "rtl");
    return rc;
}

#ifdef USE_RADIO
static void
reset_rtl_restart_stubs(void) {
    g_p25_tick_guard_depth = 0;
    g_p25_tick_guard_enter_calls = 0;
    g_p25_tick_guard_leave_calls = 0;
    g_p25_tick_guard_errors = 0;
    g_rtl_lifecycle_outside_guard = 0;
    g_rtl_stop_calls = 0;
    g_rtl_destroy_calls = 0;
    g_rtl_create_calls = 0;
    g_rtl_start_calls = 0;
    g_rtl_create_result = -1;
    g_rtl_start_result = -1;
    g_rtl_start_latches_code = 0;
    g_rtl_start_ends_code = 0;
    g_rtl_start_clears_latch = 0;
    g_rtl_stop_ends_code = 0;
    g_rtl_create_capture = -1;
    g_rtl_create_captures = 0;
    g_rtl_opened_index = -1;
    g_rtl_opened_serial[0] = '\0';
    g_rtl_missing_serial[0] = '\0';
}

static int
test_rtl_restart_quiesces_p25_retunes(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    reset_rtl_restart_stubs();

    opts.audio_in_type = AUDIO_IN_RTL;
    opts.rtl_started = 1;
    opts.rtl_needs_restart = 1;
    state.rtl_ctx = (RtlSdrContext*)&state;

    rc |= expect_int("guarded rtl restart reports create failure", svc_rtl_restart(&opts, &state), -1);
    rc |= expect_int("rtl restart enters P25 tune guard", g_p25_tick_guard_enter_calls, 1);
    rc |= expect_int("rtl restart leaves P25 tune guard", g_p25_tick_guard_leave_calls, 1);
    rc |= expect_int("rtl restart balances P25 tune guard", g_p25_tick_guard_depth, 0);
    rc |= expect_int("rtl restart uses P25 tune guard correctly", g_p25_tick_guard_errors, 0);
    rc |= expect_int("rtl lifecycle stays inside P25 tune guard", g_rtl_lifecycle_outside_guard, 0);
    rc |= expect_int("guarded rtl restart stops old stream", g_rtl_stop_calls, 1);
    rc |= expect_int("guarded rtl restart destroys old stream", g_rtl_destroy_calls, 1);
    rc |= expect_int("guarded rtl restart attempts replacement", g_rtl_create_calls, 1);
    rc |= expect_int("guarded rtl restart does not start failed replacement", g_rtl_start_calls, 0);
    rc |= expect_int("failed guarded rtl restart clears context", state.rtl_ctx == NULL, 1);

    reset_rtl_restart_stubs();
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.audio_in_type = AUDIO_IN_RTL;
    g_rtl_create_result = 0;
    g_rtl_start_result = -1;

    rc |= expect_int("guarded rtl restart reports start failure", svc_rtl_restart(&opts, &state), -1);
    rc |= expect_int("start failure leaves P25 tune guard", g_p25_tick_guard_leave_calls, 1);
    rc |= expect_int("start failure balances P25 tune guard", g_p25_tick_guard_depth, 0);
    rc |= expect_int("start failure lifecycle stays guarded", g_rtl_lifecycle_outside_guard, 0);
    rc |= expect_int("start failure destroys replacement", g_rtl_destroy_calls, 1);
    rc |= expect_int("start failure clears replacement context", state.rtl_ctx == NULL, 1);

    reset_rtl_restart_stubs();
    return rc;
}

/* Issue #671: a frequency entry's tune that timed out is noted with the ID it handed back, the frequency asked for and
   the centre cached before the tune; one applied notes nothing pending (ID 0), which supersedes an older record; a
   refused or deferred tune decides nothing about where the receiver goes and leaves the record alone (issue #644). */
static int
test_tune_notes_a_timed_out_tune(void) {
    static dsd_opts opts;
    static dsd_state state;
    int rc = 0;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.audio_in_type = AUDIO_IN_RTL;
    opts.rtlsdr_center_freq = 851000000U;
    g_io_control_pending_id = UINT64_C(0x8000000000000005);

    g_note_pending_calls = 0;
    g_io_control_set_freq_result = RTL_STREAM_TUNE_TIMEOUT;
    rc |= expect_int("pending tune", svc_rtl_set_freq(&opts, &state, 853000000U), RTL_STREAM_TUNE_TIMEOUT);
    rc |= expect_int("a pending tune is noted", g_note_pending_calls, 1);
    rc |= expect_int("as an entry", g_note_pending_kind, DSD_MANUAL_TUNE_ENTRY);
    rc |= expect_int("under the ID it handed back", g_note_pending_id == g_io_control_pending_id, 1);
    rc |= expect_int("naming the frequency asked for", g_note_pending_requested_hz == 853000000U, 1);
    rc |= expect_int("and the centre before the tune", g_note_pending_prior_hz == 851000000U, 1);
    rc |= expect_int("with no row", g_note_pending_row, -1);

    g_note_pending_calls = 0;
    g_note_pending_id = UINT64_MAX;
    g_io_control_set_freq_result = RTL_STREAM_TUNE_OK;
    (void)svc_rtl_set_freq(&opts, &state, 855000000U);
    rc |= expect_int("a tune applied supersedes", g_note_pending_calls, 1);
    rc |= expect_int("with nothing pending", g_note_pending_id == 0U, 1);

    g_note_pending_calls = 0;
    g_io_control_set_freq_result = RTL_STREAM_TUNE_FAILED;
    rc |= expect_int("refused tune", svc_rtl_set_freq(&opts, &state, 856000000U), RTL_STREAM_TUNE_FAILED);
    rc |= expect_int("a refused tune leaves the record", g_note_pending_calls, 0);

    g_note_pending_calls = 0;
    g_io_control_set_freq_result = RTL_STREAM_TUNE_DEFERRED;
    rc |= expect_int("deferred tune", svc_rtl_set_freq(&opts, &state, 857000000U), RTL_STREAM_TUNE_DEFERRED);
    rc |= expect_int("a deferred tune leaves the record", g_note_pending_calls, 0);
    g_io_control_set_freq_result = -1;
    g_io_control_pending_id = 0U;
    return rc;
}

/* Issue #575: the tune and the stream start are where the carrier changes, so they run the carrier boundary there: an
   accepted tune (applied or pending) runs it, unguarded or under the caller's guard, a refused one does not; and every
   stream start notes its source, under the restart's guard, which a start that fails never reaches. */
/* A rigctl manual tune whose reply was lost leaves where the receiver is uncertain: DMR forgets where it put it, also
   after a readback had contradicted the frequency last sent. A complete refusal leaves the attribution as it was. */
static int
test_lost_rigctl_reply_marks_the_dmr_receiver_unknown(void) {
    int rc = 0;
    for (int contradicted = 0; contradicted < 2; contradicted++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
        if (!opts || !state) {
            free(opts);
            free(state);
            return 1;
        }
        opts->use_rigctl = 1;
        opts->rigctl_sent_freq_hz = 851000000U;
        g_rigctl_contradicted = contradicted;
        g_dmr_receiver_unknown_calls = 0;
        g_io_control_set_freq_result = -1;
        g_io_control_reply_lost = 1;
        rc |= expect_int("lost reply", svc_io_control_tune(opts, state, 852000000U, NULL), -1);
        rc |= expect_int(contradicted ? "a lost reply after a contradicting readback marks DMR's receiver unknown"
                                      : "a lost reply marks DMR's receiver unknown",
                         g_dmr_receiver_unknown_calls, 1);
        g_io_control_reply_lost = 0;
        opts->rigctl_sent_freq_hz = 851000000U;
        g_dmr_receiver_unknown_calls = 0;
        rc |= expect_int("refused", svc_io_control_tune(opts, state, 852000000U, NULL), -1);
        rc |= expect_int("a refusal keeps DMR's attribution", g_dmr_receiver_unknown_calls, 0);
        free(state);
        free(opts);
    }
    g_rigctl_contradicted = 0;
    return rc;
}

static int
test_tune_and_start_run_the_carrier_boundary(void) {
    static dsd_opts opts;
    static dsd_state state;
    int rc = 0;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.audio_in_type = AUDIO_IN_RTL;

    g_carrier_boundary_calls = 0;
    g_io_control_set_freq_result = -1;
    rc |= expect_int("refused tune", svc_rtl_set_freq(&opts, &state, 851000000U), -1);
    rc |= expect_int("a refused tune is no boundary", g_carrier_boundary_calls, 0);
    g_io_control_set_freq_result = RTL_STREAM_TUNE_OK;
    rc |= expect_int("applied tune", svc_rtl_set_freq(&opts, &state, 851000000U), RTL_STREAM_TUNE_OK);
    rc |= expect_int("an applied tune is a boundary", g_carrier_boundary_calls, 1);
    rc |= expect_int("a tune's boundary", g_carrier_boundary_kind, (int)DSD_CARRIER_BOUNDARY_TUNE);
    rc |= expect_int("an unguarded tune's boundary takes the guard", g_carrier_boundary_guarded, 0);
    g_io_control_set_freq_result = RTL_STREAM_TUNE_TIMEOUT;
    rc |= expect_int("pending tune", svc_rtl_set_freq_locked(&opts, &state, 851000000U), RTL_STREAM_TUNE_TIMEOUT);
    rc |= expect_int("a pending tune is a boundary", g_carrier_boundary_calls, 2);
    rc |= expect_int("a guarded tune's boundary holds the guard", g_carrier_boundary_guarded, 1);
    g_io_control_set_freq_result = -1;

    reset_rtl_restart_stubs();
    g_stream_source_notes = 0;
    g_scan_stream_reopened_calls = 0;
    g_scan_stream_reopened_opened = -1;
    rc |= expect_int("failed start", svc_rtl_restart(&opts, &state), -1);
    rc |= expect_int("a failed start notes no source", g_stream_source_notes, 0);
    /* Issue #644: a failed start tells the scans nothing: the recovery a failed change runs next decides, once its
       own start ran (its stream opened, or nothing did). */
    rc |= expect_int("a failed start leaves the scans' note", g_scan_stream_reopened_calls, 0);
    rc |=
        expect_int("the recovery's failed start", svc_rtl_restart_recovery_locked(&opts, &state, 0, 0, NULL, NULL), -1);
    rc |= expect_int("tells the scans after its start", g_scan_stream_reopened_calls, 3);
    rc |= expect_int("that nothing opened", g_scan_stream_reopened_opened, 0);
    g_rtl_create_result = 0;
    g_rtl_start_result = 0;
    rc |= expect_int("started stream", svc_rtl_restart(&opts, &state), 0);
    rc |= expect_int("a start notes its source", g_stream_source_notes, 1);
    rc |= expect_int("under the restart's guard", g_stream_source_guarded, 1);
    /* Issue #644: a restart of a running stream tells the scans before it stops, so they note a pending tune, and once
       the new stream started, so a tune it reopened on lands. */
    g_scan_stream_stopping_calls = 0;
    g_scan_stream_stopping_before_stop = -1;
    g_scan_stream_reopened_calls = 0;
    g_scan_stream_reopened_opened = -1;
    const int starts = g_rtl_start_calls;
    rc |= expect_int("restarted stream", svc_rtl_restart(&opts, &state), 0);
    rc |= expect_int("the scans are told before the stop", g_scan_stream_stopping_before_stop, 3);
    rc |= expect_int("and after the start", g_scan_stream_reopened_calls, 3);
    rc |= expect_int("once the stream started", g_scan_stream_reopened_after_starts, starts + 1);
    rc |= expect_int("that it opened", g_scan_stream_reopened_opened, 1);
    /* A recovery whose start opens the input again tells them it opened, once its stream started. */
    g_scan_stream_reopened_calls = 0;
    g_scan_stream_reopened_opened = -1;
    const int recovery_starts = g_rtl_start_calls;
    rc |= expect_int("recovered stream", svc_rtl_restart_recovery_locked(&opts, &state, 1, 0, NULL, NULL), 0);
    rc |= expect_int("the scans are told after the recovery's start", g_scan_stream_reopened_calls, 3);
    rc |= expect_int("once its stream started", g_scan_stream_reopened_after_starts, recovery_starts + 1);
    rc |= expect_int("that it opened again", g_scan_stream_reopened_opened, 1);
    state.rtl_ctx = NULL;
    reset_rtl_restart_stubs();
    return rc;
}

/* Issue #899: a failed change's recovery under a suspended -Y scope reopens the stream, which on the analog family
 * starts closed ("analog starts closed", round 6), and the decoder commits its channel, whose gate resolves to the row's,
 * from the profile restored, not the configured one the suspend put back: an nfm row with no squelch of its own on a
 * DMR session resolves to the analog default (Noise +10), one with its own level to that level. The configured standing
 * stays in the options, for the resume to put the row over. A change that ended the default while the scope was
 * suspended (@p end_default: a failed config reopen whose squelch keys ended it, review round 3) leaves the inheriting
 * row on the session's Off beneath it, not on the default the row ran before the change. No stream open can carry a
 * row's standing out of the scope: the default's standing in the options is the session's throughout. */
static int
recovery_opens_on_the_row_squelch(const char* label, const dsd_scan_option_values* row, dsd_squelch_setting want,
                                  int end_default) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return expect_int(label, 0, 1);
    }
    reset_rtl_restart_stubs();
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->frame_dmr = 1;
    opts->squelch_default_mode = DSD_SQUELCH_MODE_NOISE;
    opts->squelch_default_margin_db = 10;
    int rc = expect_int(label, dsd_scan_mode_enter(opts, state, DSD_SCAN_MODE_NFM), 0);
    rc |= expect_int(label, dsd_scan_mode_options(opts, state, row), 0);
    rc |= expect_int(label, dsd_scan_mode_suspend(opts, state), 1);
    if (end_default) {
        dsd_squelch_analog_default_end(opts);
    }
    const dsd_squelch_setting configured = dsd_squelch_setting_of_opts(opts);
    rc |= expect_int(label, dsd_squelch_setting_is_off(&configured), 1);
    g_rtl_create_result = 0;
    g_rtl_start_result = 0;
    g_rtl_create_squelch_default = -1;
    const int default_state_before = opts->squelch_default_state;
    (void)dsd_test_channel_scan_gates_due(opts, state, NULL);
    rc |= expect_int(label, svc_rtl_restart_recovery_locked(opts, state, 1, 0, NULL, NULL), 0);
    dsd_squelch_setting committed;
    const int opens = dsd_test_channel_scan_gates_due(NULL, NULL, &committed);
    if (opens != 1 || !dsd_squelch_setting_equal(&committed, &want) || g_rtl_create_squelch_default != 0) {
        DSD_FPRINTF(
            stderr,
            "%s: %d opens with a gate due, the last resolving to mode %d margin %d level %g (the default applied in "
            "the options at the open: %d), want 1 resolving to mode %d margin %d level %g with the session's "
            "standing\n",
            label, opens, committed.mode, committed.margin_db, committed.level, g_rtl_create_squelch_default, want.mode,
            want.margin_db, want.level);
        rc |= 1;
    }
    rc |= expect_int(label, opts->squelch_default_state, default_state_before);
    const dsd_squelch_setting after = dsd_squelch_setting_of_opts(opts);
    rc |= expect_int(label, dsd_squelch_setting_equal(&after, &configured), 1);
    rc |= expect_int(label, opts->squelch_default_state == DSD_SQUELCH_DEFAULT_APPLIED, 0);
    rc |= expect_int(label, opts->squelch_default_state == DSD_SQUELCH_DEFAULT_ENDED, end_default);
    (void)dsd_scan_mode_resume(opts, state);
    dsd_scan_mode_leave(opts, state);
    state->rtl_ctx = NULL;
    reset_rtl_restart_stubs();
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return rc;
}

static int
test_recovery_under_a_suspended_scope_opens_on_the_row_squelch(void) {
    int rc = recovery_opens_on_the_row_squelch("inheriting nfm row", NULL,
                                               dsd_squelch_setting_dynamic(DSD_SQUELCH_MODE_NOISE, 10), 0);
    dsd_scan_option_values own = {0};
    own.present = DSD_SCAN_OPT_SQUELCH;
    own.squelch_db = -60;
    const dsd_squelch_setting own_level = dsd_squelch_setting_of_level(dsd_squelch_level_from_sql(-60.0));
    rc |= recovery_opens_on_the_row_squelch("nfm row with its own level", &own, own_level, 0);
    rc |= recovery_opens_on_the_row_squelch("inheriting nfm row, the default ended", NULL,
                                            dsd_squelch_setting_of_level(0.0), 1);
    rc |= recovery_opens_on_the_row_squelch("nfm row with its own level, the default ended", &own, own_level, 1);
    return rc;
}

/*
 * Issue #899 (review round 5, P2): a squelch edit hands the receiver the gates of the channels it may produce, resolved
 * by the engine for each (dsd_engine_receiver_gate_settle(); a -Y row whose retune landed before its commit is one of
 * them), whether or not the row on air keeps its own squelch over the edit. With the row on air at its own -40 dB, a
 * configured -20 dB edit (by level, then by setting) settles the receiver, which here, with no row staged, runs the row
 * on air's -40 dB. Before the fix the edit decided from the row on air alone: shadowed by the row's own squelch, it
 * handed the receiver nothing, so a landed row that inherits the edit kept the old level until its commit.
 */
static int
test_shadowed_squelch_edit_settles_the_receiver(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return 1;
    }
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->scanner_mode = 1;
    int rc = expect_int("shadowed edit: scope", dsd_scan_mode_enter(opts, state, DSD_SCAN_MODE_NFM), 0);
    dsd_scan_option_values own = {0};
    own.present = DSD_SCAN_OPT_SQUELCH;
    own.squelch_db = -40;
    rc |= expect_int("shadowed edit: the row's own", dsd_scan_mode_options(opts, state, &own), 0);
    const dsd_squelch_setting minus20 = dsd_squelch_setting_of_level(dsd_squelch_level_from_sql(-20.0));
    for (int by_setting = 0; by_setting < 2; by_setting++) {
        g_squelch_level_pushes = 0;
        g_squelch_level_pushed = -1.0f;
        if (by_setting) {
            rc |= expect_int("shadowed edit by setting", svc_rtl_set_sql_setting(opts, state, &minus20), 0);
        } else {
            rc |= expect_int("shadowed edit by level", svc_rtl_set_sql_db(opts, state, -20.0), 0);
        }
        rc |= expect_int("shadowed edit: the receiver is settled", g_squelch_level_pushes >= 1, 1);
        rc |= expect_double("shadowed edit: the row on air keeps its own", (double)g_squelch_level_pushed,
                            (double)(float)dsd_squelch_level_from_sql(-40.0));
    }
    dsd_scan_mode_leave(opts, state);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return rc;
}

/* A restart that leaves an I/Q replay's decode clock while the input is still that replay replays it on the system
 * clock, which is logged once, at the leave (issue #572). No notice when the clock is not the replay's, or when the
 * input is no longer the replay. The engine's leave is a stub here, so the source stays REPLAY between restarts. */
static int
test_replay_restart_notice(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.audio_in_type = AUDIO_IN_RTL;
    opts.iq_replay_requested = 1;
    DSD_SNPRINTF(opts.audio_in_dev, sizeof(opts.audio_in_dev), "%s", "iqreplay:capture.iq.json");
    reset_rtl_restart_stubs();
    g_rtl_create_result = 0;
    g_rtl_start_result = 0;

    g_replay_restart_notices = 0;
    dsd_decode_clock_use_replay(1788245497LL);
    int rc = expect_int("replay restart starts", svc_rtl_restart_locked(&opts, &state), 0);
    rc |= expect_int("replay restart: one notice", g_replay_restart_notices, 1);

    g_replay_restart_notices = 0;
    opts.iq_replay_requested = 0;
    DSD_SNPRINTF(opts.audio_in_dev, sizeof(opts.audio_in_dev), "%s", "rtl:0:851.0125M");
    rc |= expect_int("restart onto another input starts", svc_rtl_restart_locked(&opts, &state), 0);
    rc |= expect_int("restart onto another input: no notice", g_replay_restart_notices, 0);

    g_replay_restart_notices = 0;
    opts.iq_replay_requested = 1;
    DSD_SNPRINTF(opts.audio_in_dev, sizeof(opts.audio_in_dev), "%s", "iqreplay:capture.iq.json");
    dsd_decode_clock_use_system();
    rc |= expect_int("replay restart on the system clock starts", svc_rtl_restart_locked(&opts, &state), 0);
    rc |= expect_int("replay restart on the system clock: no notice", g_replay_restart_notices, 0);

    state.rtl_ctx = NULL;
    reset_rtl_restart_stubs();
    return rc;
}

/* Issue #575: every stop clears the replay centre the decoder last read (svc_rtl_stop_locked()), so once a live radio
 * replaces the replay the tuned-frequency reading is the centre DSD-neo tuned it to again, not the capture's. A restart
 * whose start fails has stopped the replay all the same. */
static int
test_stop_clears_the_replay_centre(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.audio_in_type = AUDIO_IN_RTL;
    opts.iq_replay_requested = 1;
    opts.rtlsdr_center_freq = 851012500U;
    DSD_SNPRINTF(opts.audio_in_dev, sizeof(opts.audio_in_dev), "%s", "iqreplay:capture.iq.json");
    opts.iq_replay_center_freq = 851500000U;
    reset_rtl_restart_stubs();
    g_rtl_create_result = 0;
    g_rtl_start_result = 0;
    int rc = expect_int("the replay reads its centre", (int)dsd_opts_tuned_freq_hz(&opts), 851500000);

    opts.iq_replay_requested = 0;
    DSD_SNPRINTF(opts.audio_in_dev, sizeof(opts.audio_in_dev), "%s", "rtl:0:851.0125M");
    rc |= expect_int("restart onto a live radio starts", svc_rtl_restart_locked(&opts, &state), 0);
    rc |= expect_int("the stop clears the replay centre", (int)opts.iq_replay_center_freq, 0);
    rc |= expect_int("the live radio reads its tuned centre", (int)dsd_opts_tuned_freq_hz(&opts), 851012500);

    opts.iq_replay_center_freq = 851500000U;
    g_rtl_start_result = -1;
    rc |= expect_int("a restart whose start fails", svc_rtl_restart_locked(&opts, &state), -1);
    rc |= expect_int("a failed restart's stop clears the replay centre too", (int)opts.iq_replay_center_freq, 0);

    state.rtl_ctx = NULL;
    reset_rtl_restart_stubs();
    return rc;
}

static const dsd_input_failure_record k_failure_before = {DSD_INPUT_FAILURE_REFUSED, 111, 1, 0U};

/* test_locked_restarts(): the recovery restart and the I/Q capture. */
static int
locked_restart_recovery_capture(dsd_opts* opts, dsd_state* state) {
    int rc = 0;
    /* The recovery restart itself: under the caller's hold, without the capture on a radio input, and with it left
       alone on any other (nothing starts there). */
    reset_rtl_restart_stubs();
    DSD_MEMSET(opts, 0, sizeof(*opts));
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->iq_capture_requested = 1;
    g_p25_tick_guard_depth = 1;
    g_rtl_create_result = 0;
    g_rtl_start_result = 0;
    int stopped = -1;
    rc |= expect_int("recovery restart starts", svc_rtl_restart_recovery_locked(opts, state, 1, 1, NULL, &stopped), 0);
    rc |= expect_int("recovery restart stops the capture", stopped == 1 && opts->iq_capture_requested == 0, 1);
    rc |= expect_int("recovery restart opens without it", g_rtl_create_capture, 0);
    rc |= expect_int("recovery restart under the caller's hold",
                     g_p25_tick_guard_enter_calls == 0 && g_rtl_lifecycle_outside_guard == 0, 1);
    rc |= expect_int("recovery restart with the capture off",
                     svc_rtl_restart_recovery_locked(opts, state, 1, 0, NULL, &stopped), 0);
    rc |= expect_int("recovery restart: nothing to stop", stopped, 0);
    /* The capture the change found on was turned off by its restart, before the start that failed (issue #743 B16):
       the recovery reports that stop. */
    rc |= expect_int("recovery after a restart that stopped the capture",
                     svc_rtl_restart_recovery_locked(opts, state, 1, 1, NULL, &stopped), 0);
    rc |= expect_int("recovery after a restart that stopped the capture: reported",
                     stopped == 1 && opts->iq_capture_requested == 0, 1);
    opts->audio_in_type = AUDIO_IN_PULSE;
    opts->iq_capture_requested = 1;
    (void)svc_rtl_restart_recovery_locked(opts, state, 0, 1, NULL, NULL);
    rc |= expect_int("recovery restart of PCM leaves the capture", opts->iq_capture_requested, 1);
    /* A radio stream that ran behind PCM, recording, was stopped by the change: nothing restarts it, but the capture
       stops all the same, so the next radio start of the session does not write over what it recorded. */
    rc |= expect_int("recovery of PCM over a stopped stream",
                     svc_rtl_restart_recovery_locked(opts, state, 1, 1, NULL, &stopped), 0);
    rc |= expect_int("recovery of PCM over a stopped stream stops the capture",
                     stopped == 1 && opts->iq_capture_requested == 0, 1);
    rc |= expect_int("recovery restart null options",
                     svc_rtl_restart_recovery_locked(NULL, state, 1, 1, NULL, &stopped), -1);
    rc |= expect_int("recovery restart null options: nothing stopped", stopped, 0);

    return rc;
}

/* test_locked_restarts(): the input failure a recovery puts back, part 1. */
static int
locked_restart_recovery_latch(dsd_opts* opts, dsd_state* state) {
    int rc = 0;
    const dsd_input_failure_record failure_before = k_failure_before;
    /* Issue #578: once the input that ran runs again, the input failure the session had latched before the change comes
       back over the one the failed start latched (an Airspy that did not open), for a radio input started again and a
       PCM input alike; a restart that fails leaves the latch as it is, and so does one given nothing to put back. Issue
       #1027: a radio input that opens again takes back an open failure put back (it is stale: the input opened), never
       one that is not an open's, which nothing written after it replaces. */
    for (int pcm = 0; pcm <= 1; ++pcm) {
        const char* label = pcm ? "recovery of PCM puts back the latch" : "recovery restart discards a stale failure";
        opts->audio_in_type = pcm ? AUDIO_IN_PULSE : AUDIO_IN_RTL;
        g_rtl_start_result = 0;
        dsd_input_failure_clear();
        dsd_input_failure_report_open(DSD_INPUT_FAILURE_DEVICE, -5);
        rc |= expect_int(label, svc_rtl_restart_recovery_locked(opts, state, 1, 0, &failure_before, NULL), 0);
        rc |= pcm ? expect_input_failure(label, DSD_INPUT_FAILURE_REFUSED, 111)
                  : expect_input_failure(label, DSD_INPUT_FAILURE_NONE, 0);
    }
    opts->audio_in_type = AUDIO_IN_RTL;
    /* A failure that is not an open's from before the change (a replay that could not be read) held through the change
       (its failed open was refused), and holds through the recovery's open. */
    dsd_input_failure_clear();
    dsd_input_failure_report(DSD_INPUT_FAILURE_FILE, -5);
    dsd_input_failure_record file_before;
    dsd_input_failure_get_record(&file_before);
    dsd_input_failure_report_open(DSD_INPUT_FAILURE_DEVICE, -5);
    g_rtl_start_result = 0;
    rc |= expect_int("recovery over a failure that is not an open's",
                     svc_rtl_restart_recovery_locked(opts, state, 1, 0, &file_before, NULL), 0);
    rc |= expect_input_failure("recovery keeps a failure that is not an open's", DSD_INPUT_FAILURE_FILE, -5);
    dsd_input_failure_clear();
    g_rtl_start_result = -1;
    dsd_input_failure_report_open(DSD_INPUT_FAILURE_DEVICE, -5);
    rc |= expect_int("recovery restart that fails",
                     svc_rtl_restart_recovery_locked(opts, state, 1, 0, &failure_before, NULL) != 0, 1);
    rc |= expect_input_failure("recovery restart that fails keeps the latch", DSD_INPUT_FAILURE_DEVICE, -5);
    g_rtl_start_result = 0;
    dsd_input_failure_clear();
    dsd_input_failure_report(DSD_INPUT_FAILURE_DEVICE, -5);
    rc |= expect_int("recovery restart with nothing to put back",
                     svc_rtl_restart_recovery_locked(opts, state, 1, 0, NULL, NULL), 0);
    rc |=
        expect_input_failure("recovery restart with nothing to put back keeps the latch", DSD_INPUT_FAILURE_DEVICE, -5);
    /* A failure the recovery stream latches itself stands, whether its start then returns success (an Airspy whose
       monitor thread sees the device stop before the start returns) or fails (a device that again does not open): the
       failure from before the change is put back before the start, not over what the start latched. */
    for (int starts = 1; starts >= 0; --starts) {
        const char* label =
            starts ? "recovery start that latches a failure keeps it" : "recovery that fails with its own failure";
        dsd_input_failure_clear();
        g_rtl_start_result = starts ? 0 : -1;
        if (starts) {
            g_rtl_start_ends_code = -7;
        } else {
            g_rtl_start_latches_code = -7;
        }
        dsd_input_failure_report_open(DSD_INPUT_FAILURE_DEVICE, -5);
        rc |= expect_int(label, svc_rtl_restart_recovery_locked(opts, state, 1, 0, &failure_before, NULL) == 0, starts);
        rc |= expect_input_failure(label, DSD_INPUT_FAILURE_DEVICE, -7);
    }
    return rc;
}

/* test_locked_restarts(): the input failure a recovery puts back, part 2. */
static int
locked_restart_recovery_latch_races(dsd_opts* opts, dsd_state* state) {
    int rc = 0;
    const dsd_input_failure_record failure_before = k_failure_before;
    /* A recovery that fails latching the very failure that was put back (an Airspy that again does not open, with the
       code it had before the change) latched it itself: it stands over the change's, here none (the Airspy the change
       opened cleared the latch before a later step failed). */
    const dsd_input_failure_record device_before = {DSD_INPUT_FAILURE_DEVICE, -7, 1, 0U};
    g_rtl_start_result = -1;
    g_rtl_start_latches_code = -7;
    dsd_input_failure_clear();
    rc |= expect_int("recovery that fails with the failure put back",
                     svc_rtl_restart_recovery_locked(opts, state, 1, 0, &device_before, NULL) != 0, 1);
    rc |= expect_input_failure("recovery that fails with the failure put back keeps it", DSD_INPUT_FAILURE_DEVICE, -7);
    /* A recovery that clears the latch (an Airspy that opens) and then fails latched no failure of its own: the change's
       comes back, whether the one put back was a failure or none. */
    const dsd_input_failure_record none_before = {DSD_INPUT_FAILURE_NONE, 0, 0, 0U};
    for (int none = 0; none <= 1; ++none) {
        const char* label = none ? "recovery that clears, then fails, over none" : "recovery that clears, then fails";
        dsd_input_failure_clear();
        g_rtl_start_result = -1;
        g_rtl_start_clears_latch = 1;
        dsd_input_failure_report_open(DSD_INPUT_FAILURE_DEVICE, -5);
        rc |= expect_int(
            label, svc_rtl_restart_recovery_locked(opts, state, 1, 0, none ? &none_before : &failure_before, NULL) != 0,
            1);
        rc |= expect_input_failure(label, DSD_INPUT_FAILURE_DEVICE, -5);
    }
    /* A receiver ending published while the recovery stops the stream the change left (a verdict that raced the stop)
       wins over the put-back, and over the change's failure when the restart then fails: it is the run's. */
    for (int starts = 1; starts >= 0; --starts) {
        const char* label =
            starts ? "an ending during the recovery's stop beats the put-back" : "and the failed restart's fallback";
        dsd_input_failure_clear();
        g_rtl_start_result = starts ? 0 : -1;
        g_rtl_stop_ends_code = -19;
        state->rtl_ctx = (RtlSdrContext*)state;
        dsd_input_failure_report_open(DSD_INPUT_FAILURE_DEVICE, -5);
        rc |= expect_int(label, svc_rtl_restart_recovery_locked(opts, state, 1, 0, &failure_before, NULL) == 0, starts);
        rc |= expect_input_failure(label, DSD_INPUT_FAILURE_DEVICE, -19);
        rc |= expect_int(label, dsd_input_failure_receiver_ended(), 1);
    }
    /* A newer open's failure written while the recovery stops the stream (an open failure, which a put-back could
       replace, unlike a receiver ending): the recovery back to a PCM input, which opens nothing, leaves it with its
       write count. Only the record read before the stop tells it from the change's own failure. */
    dsd_input_failure_clear();
    g_rtl_start_result = 0;
    g_rtl_stop_opens_code = 110;
    state->rtl_ctx = (RtlSdrContext*)state;
    opts->audio_in_type = AUDIO_IN_PULSE;
    dsd_input_failure_report_open(DSD_INPUT_FAILURE_DEVICE, -5);
    rc |= expect_int("a newer open failure during the stop: recovered",
                     svc_rtl_restart_recovery_locked(opts, state, 1, 0, &failure_before, NULL), 0);
    rc |= expect_input_failure("a newer open failure during the stop stays", DSD_INPUT_FAILURE_TIMEOUT, 110);
    {
        dsd_input_failure_record now;
        dsd_input_failure_get_record(&now);
        rc |= expect_int("a newer open failure during the stop: its write count stays", (int)now.generation,
                         (int)g_rtl_stop_opens_generation);
    }
    opts->audio_in_type = AUDIO_IN_RTL;
    g_rtl_start_result = 0;
    dsd_input_failure_clear();
    state->rtl_ctx = NULL;

    return rc;
}

/* test_locked_restarts(): the locked Airspy reopen and the bandwidth reopen. */
static int
locked_restart_airspy_and_bandwidth(dsd_opts* opts, dsd_state* state) {
    int rc = 0;
    /* Issue #578: svc_airspy_reopen_locked() selects the Airspy and restarts once, under the caller's hold, and leaves
       a failed start as it is for the caller to roll back. */
    reset_rtl_restart_stubs();
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    opts->audio_in_type = AUDIO_IN_RTL;
    DSD_SNPRINTF(opts->audio_in_dev, sizeof(opts->audio_in_dev), "%s", "rtl:0:851.375M:0:0:48");
    dsd_airspy_config_defaults(&opts->airspy);
    dsd_airspy_config next = opts->airspy;
    next.sample_rate = 2500000;
    DSD_SNPRINTF(next.serial, sizeof next.serial, "%s", "123456789ABCDEF0");
    g_p25_tick_guard_depth = 1;
    g_rtl_create_result = 0;
    rc |= expect_int("Airspy locked reopen reports start failure", svc_airspy_reopen_locked(opts, state, &next), -1);
    rc |= expect_int("Airspy locked reopen starts once", g_rtl_start_calls, 1);
    rc |= expect_int("Airspy locked reopen never enters", g_p25_tick_guard_enter_calls, 0);
    rc |= expect_int("Airspy locked reopen lifecycle guarded", g_rtl_lifecycle_outside_guard, 0);
    rc |= expect_int("Airspy locked reopen keeps the new rate", (int)opts->airspy.sample_rate, 2500000);
    rc |= expect_str("Airspy locked reopen selects the Airspy", opts->audio_in_dev, "airspy:serial=123456789ABCDEF0");
    rc |= expect_int("Airspy locked reopen leaves no stream", state->rtl_ctx == NULL, 1);
    g_rtl_start_result = 0;
    rc |= expect_int("Airspy locked reopen that starts", svc_airspy_reopen_locked(opts, state, &next), 0);
    rc |= expect_int("Airspy locked reopen runs", state->rtl_ctx != NULL && opts->rtl_started == 1, 1);
    next.sample_rate = 1234;
    rc |= expect_int("Airspy locked reopen refuses invalid settings", svc_airspy_reopen_locked(opts, state, &next), -1);
    rc |= expect_int("invalid settings left the running stream", state->rtl_ctx != NULL && g_rtl_start_calls == 2, 1);
    state->rtl_ctx = NULL;

    /* Issue #578: a DSP bandwidth is stored and reopened inside one hold (the caller's, for the locked form), and a
       start that fails is left with no stream and no reason, for the caller that knows the input that ran to roll
       back. */
    for (int locked = 0; locked <= 1; ++locked) {
        reset_rtl_restart_stubs();
        DSD_MEMSET(opts, 0, sizeof(*opts));
        DSD_MEMSET(state, 0, sizeof(*state));
        opts->audio_in_type = AUDIO_IN_RTL;
        DSD_SNPRINTF(opts->audio_in_dev, sizeof(opts->audio_in_dev), "%s", "rtl:0:851.375M:0:0:48");
        opts->rtl_dsp_bw_khz = 48;
        g_p25_tick_guard_depth = locked;
        g_rtl_create_result = 0;
        char why[64];
        const int result = locked ? svc_rtl_set_bandwidth_locked(opts, state, 24, why, sizeof why)
                                  : svc_rtl_set_bandwidth(opts, state, 24, why, sizeof why);
        rc |= expect_int("bandwidth reopen reports the start failure", result, -1);
        rc |= expect_str("bandwidth reopen that fails gives no reason", why, "");
        rc |= expect_int("bandwidth reopen left as it failed",
                         opts->rtl_dsp_bw_khz == 24 && state->rtl_ctx == NULL && g_rtl_start_calls == 1, 1);
        rc |= expect_int("bandwidth reopen enter count", g_p25_tick_guard_enter_calls, locked ? 0 : 1);
        rc |= expect_int("bandwidth reopen leave count", g_p25_tick_guard_leave_calls, locked ? 0 : 1);
        rc |= expect_int("bandwidth reopen preserves caller depth", g_p25_tick_guard_depth, locked);
        rc |= expect_int("bandwidth reopen does not nest", g_p25_tick_guard_errors, 0);
        rc |= expect_int("bandwidth reopen lifecycle guarded", g_rtl_lifecycle_outside_guard, 0);
    }
    return rc;
}

static int
test_locked_restarts(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.audio_in_type = AUDIO_IN_RTL;
    reset_rtl_restart_stubs();
    g_p25_tick_guard_depth = 1;
    g_rtl_create_result = 0;
    int rc = expect_int("locked RTL restart reports start failure", svc_rtl_restart_locked(&opts, &state), -1);
    rc |= expect_int("locked RTL restart never enters", g_p25_tick_guard_enter_calls, 0);
    rc |= expect_int("locked RTL restart never leaves", g_p25_tick_guard_leave_calls, 0);
    rc |= expect_int("locked RTL restart retains caller hold", g_p25_tick_guard_depth, 1);
    rc |= expect_int("locked RTL lifecycle guarded", g_rtl_lifecycle_outside_guard, 0);
    rc |= expect_int("locked RTL destroys failed stream", g_rtl_destroy_calls, 1);

    for (int locked = 0; locked <= 1; ++locked) {
        reset_rtl_restart_stubs();
        g_p25_tick_guard_depth = locked;
        g_rtl_create_result = 0;
        dsd_airspy_config_defaults(&opts.airspy);
        DSD_SNPRINTF(opts.audio_in_dev, sizeof(opts.audio_in_dev), "airspy");
        opts.iq_capture_requested = 1;
        dsd_airspy_config next = opts.airspy;
        next.sample_rate = 2500000;
        const svc_airspy_tuning tuning = {851000000,
                                          12,
                                          0.0,
                                          2,
                                          DSD_SQUELCH_MODE_LEVEL,
                                          0,
                                          DSD_RTL_DSP_BW_SOURCE_DEFAULT,
                                          0,
                                          {0.0, 0.0, 0, 0, 0, 0, 0, 0}};
        const int result = locked ? svc_airspy_apply_config_locked(&opts, &state, &next, &tuning)
                                  : svc_airspy_apply_config(&opts, &state, &next, &tuning);
        rc |= expect_int("Airspy reopen reports start failure", result, -1);
        rc |= expect_int("Airspy candidate and rollback both restart", g_rtl_start_calls, 2);
        rc |= expect_int("Airspy candidate and rollback both destroyed", g_rtl_destroy_calls, 2);
        /* Issue #578: the reopen and the restart of the settings it replaced run inside one hold, so the watchdog
           never reads the Airspy selection or the tuning half put back. */
        rc |= expect_int("Airspy restart enter count", g_p25_tick_guard_enter_calls, locked ? 0 : 1);
        rc |= expect_int("Airspy restart leave count", g_p25_tick_guard_leave_calls, locked ? 0 : 1);
        rc |= expect_int("Airspy restart preserves caller depth", g_p25_tick_guard_depth, locked);
        rc |= expect_int("Airspy restart does not nest", g_p25_tick_guard_errors, 0);
        rc |= expect_int("Airspy lifecycle guarded", g_rtl_lifecycle_outside_guard, 0);
        rc |= expect_int("Airspy restores previous rate", (int)opts.airspy.sample_rate, 0);
        rc |= expect_int("Airspy restores previous frequency", (int)opts.rtlsdr_center_freq, 851000000);
        /* Issue #578: the reopen records, the restart of the settings it replaced does not write over that. */
        rc |= expect_int("Airspy rollback keeps the I/Q capture",
                         g_rtl_create_captures == 1 && g_rtl_create_capture == 0, 1);
        rc |= expect_int("Airspy rollback leaves the capture off", opts.iq_capture_requested, 0);
    }

    rc |= locked_restart_recovery_capture(&opts, &state);
    rc |= locked_restart_recovery_latch(&opts, &state);
    rc |= locked_restart_recovery_latch_races(&opts, &state);
    rc |= locked_restart_airspy_and_bandwidth(&opts, &state);
    reset_rtl_restart_stubs();
    return rc;
}

/* Issue #578: what a failed stream start is reported as, from the refusal the start recorded (the width, the rate the
 * device delivered and the fix for what sets it), or, with none, which input did not start. */
static int
test_describe_start_failure(void) {
    static dsd_opts opts;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    char why[160];
    int rc = 0;

    g_start_refused = 1;
    g_start_refused_kind = DSD_ANALOG_DEMOD_FM;
    g_start_refused_width_hz = 25000;
    /* Issue #806: an Airspy runs at its DSP bandwidth (its capture rate is stepped to it), so its fix names the
       bandwidths that fit, as an RTL-SDR's does (it said "raise the DSP bandwidth or narrow the NFM width" for a
       halved rate such as 19.531 kHz before). */
    g_start_refused_rate_hz = 24000;
    DSD_SNPRINTF(opts.audio_in_dev, sizeof(opts.audio_in_dev), "%s", "airspy");
    rc |= expect_int("airspy refusal", svc_describe_start_failure(&opts, why, sizeof why), 1);
    rc |= expect_str("airspy refusal names the delivered rate and the DSP bandwidths that fit", why,
                     "NFM 25 kHz does not fit the 24 kHz DSP rate (max 20.4 kHz); use a 48 or 72 kHz DSP bandwidth");

    g_start_refused_rate_hz = 24000;
    DSD_SNPRINTF(opts.audio_in_dev, sizeof(opts.audio_in_dev), "%s", "rtl:0:851.375M:0:0:24");
    rc |= expect_int("rtl refusal", svc_describe_start_failure(&opts, why, sizeof why), 1);
    rc |= expect_str("rtl refusal names the DSP bandwidths that fit", why,
                     "NFM 25 kHz does not fit the 24 kHz DSP rate (max 20.4 kHz); use a 48 or 72 kHz DSP bandwidth");

    /* A width the rate fits, refused for a reason the log names (a replay that decimates after the demodulator). */
    g_start_refused_width_hz = 12500;
    g_start_refused_rate_hz = 48000;
    DSD_SNPRINTF(opts.audio_in_dev, sizeof(opts.audio_in_dev), "%s", "iqreplay:capture.json");
    rc |= expect_int("replay refusal", svc_describe_start_failure(&opts, why, sizeof why), 1);
    rc |= expect_str("replay refusal points at the log", why, "the I/Q replay input refused NFM 12.5 kHz (see log)");
    /* Issue #1027 (B2): the fixed streams by their kind, never "input input". */
    DSD_SNPRINTF(opts.audio_in_dev, sizeof(opts.audio_in_dev), "%s", "ifaudio:851375000:Receiver");
    rc |= expect_int("if audio refusal", svc_describe_start_failure(&opts, why, sizeof why), 1);
    rc |= expect_str("if audio refusal names the input once", why, "the IF audio input refused NFM 12.5 kHz (see log)");
    DSD_SNPRINTF(opts.audio_in_dev, sizeof(opts.audio_in_dev), "%s", "iqtcp:127.0.0.1:1234:240000:cs16");
    rc |= expect_int("i/q stream refusal", svc_describe_start_failure(&opts, why, sizeof why), 1);
    rc |= expect_str("i/q stream refusal", why, "the I/Q stream input refused NFM 12.5 kHz (see log)");
    DSD_SNPRINTF(opts.audio_in_dev, sizeof(opts.audio_in_dev), "%s", "iqreplay:capture.json");
    /* The unset AM default is refused as the 6 kHz it runs. */
    g_start_refused_kind = DSD_ANALOG_DEMOD_AM;
    g_start_refused_width_hz = 0;
    g_start_refused_rate_hz = 7500;
    rc |= expect_int("AM default refusal", svc_describe_start_failure(&opts, why, sizeof why), 1);
    rc |=
        expect_str("AM default refusal names its 6 kHz", why,
                   "AM 6 kHz does not fit the 7.5 kHz DSP rate (max 5.55 kHz); use an 8, 12, 16, 24, 48 or 72 kHz DSP "
                   "bandwidth");
    /* (The DSD_NEO_CHANNEL_LPF=0 text is covered by APP_COMMAND_QUEUE.) */

    /* No refusal recorded: the input that did not start, as the stream classifies its device string. */
    g_start_refused = 0;

    static const struct {
        const char* dev;
        const char* why;
    } k_inputs[] = {
        {"airspy:serial=123456789ABCDEF0", "the Airspy input did not start (see log)"},
        {"soapy:driver=rtlsdr", "the SoapySDR input did not start (see log)"},
        {"rtltcp:127.0.0.1:1234", "the rtl_tcp input did not start (see log)"},
        {"iqreplay:capture.json", "the I/Q replay input did not start (see log)"},
        {"ifaudio:851375000:Receiver", "the IF audio input did not start (see log)"},
        {"iqudp:127.0.0.1:1234:240000:cs16", "the I/Q stream input did not start (see log)"},
        {"rtl:0:851.375M", "the RTL-SDR input did not start (see log)"},
        {"pulse", "the RTL-SDR input did not start (see log)"},
    };

    for (size_t i = 0; i < sizeof k_inputs / sizeof k_inputs[0]; i++) {
        DSD_SNPRINTF(opts.audio_in_dev, sizeof(opts.audio_in_dev), "%s", k_inputs[i].dev);
        rc |= expect_int(k_inputs[i].dev, svc_describe_start_failure(&opts, why, sizeof why), 0);
        rc |= expect_str(k_inputs[i].dev, why, k_inputs[i].why);
    }

    /* A stream that started, asked for an analog monitor it did not start on (the scan row a config's reopen resumes):
       held to the rate it published, and a refusal worded as a start's own. */
    DSD_SNPRINTF(opts.audio_in_dev, sizeof(opts.audio_in_dev), "%s", "airspy");
    g_analog_check_calls = 0;
    g_analog_check_result = -1;
    g_demod_rate_hz = 24000;
    rc |= expect_int("started stream refuses the monitor",
                     svc_check_started_stream_analog(&opts, DSD_ANALOG_DEMOD_FM, 25000, why, sizeof why), -1);
    rc |= expect_int(
        "started stream asked for the monitor",
        g_analog_check_calls == 1 && g_analog_check_kind == DSD_ANALOG_DEMOD_FM && g_analog_check_width_hz == 25000, 1);
    rc |= expect_str("started stream refusal names the rate it runs", why,
                     "NFM 25 kHz does not fit the 24 kHz DSP rate (max 20.4 kHz); use a 48 or 72 kHz DSP bandwidth");
    g_analog_check_result = 0;
    rc |= expect_int("started stream takes the monitor",
                     svc_check_started_stream_analog(&opts, DSD_ANALOG_DEMOD_FM, 12500, why, sizeof why), 0);
    rc |= expect_str("started stream that takes it gives no reason", why, "");
    g_demod_rate_hz = 0;
    return rc;
}

/* Issue #578, #806: Input > Switch source > Airspy is held to the DSP bandwidth, as Input > Switch source > RTL-SDR is:
 * the live rate step lands the Airspy's capture rate on it (before #806 the device set its own rate and only the rules
 * every rate shares were asked). DSD_NEO_CHANNEL_LPF=0 against an explicit width or the AM default is
 * APP_COMMAND_QUEUE's. D5: the Airspy's limits are the RTL-SDR's: NFM 12.5 kHz does not fit 12 kHz, AM 10 kHz does not
 * fit 8 kHz. */
static int
test_airspy_input_analog_width(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.audio_in_type = AUDIO_IN_PULSE;
    DSD_SNPRINTF(opts.audio_in_dev, sizeof(opts.audio_in_dev), "%s", "pulse");
    opts.analog_only = 1;
    opts.analog_demod = DSD_ANALOG_DEMOD_FM;
    opts.analog_nfm_bandwidth_hz = 25000;
    opts.rtl_dsp_bw_khz = 12;
    char why[160];
    int rc = expect_int("rtl input holds the width to 12 kHz",
                        svc_check_rtl_input_analog_width(&opts, &state, why, sizeof why), -1);
    rc |= expect_int("airspy input holds the width to 12 kHz",
                     svc_check_airspy_input_analog_width(&opts, &state, why, sizeof why), -1);
    rc |= expect_str("airspy input: the reason names the bandwidths that fit", why,
                     "NFM 25 kHz does not fit the 12 kHz DSP rate (max 9.6 kHz); use a 48 or 72 kHz DSP bandwidth");
    opts.analog_nfm_bandwidth_hz = 12500;
    rc |= expect_int("airspy input at 12 kHz refuses NFM 12.5 kHz",
                     svc_check_airspy_input_analog_width(&opts, &state, why, sizeof why), -1);
    opts.rtl_dsp_bw_khz = 16;
    rc |= expect_int("airspy input at 16 kHz takes NFM 12.5 kHz",
                     svc_check_airspy_input_analog_width(&opts, &state, why, sizeof why), 0);
    rc |= expect_str("airspy input: no reason", why, "");
    /* AM at 10 kHz on a running RTL-SDR at 8 kHz, which its DSP bandwidth cannot filter: nor can an Airspy's. */
    opts.audio_in_type = AUDIO_IN_RTL;
    DSD_SNPRINTF(opts.audio_in_dev, sizeof(opts.audio_in_dev), "%s", "rtl:0:118.1M:0:0:8");
    opts.rtl_dsp_bw_khz = 8;
    opts.analog_demod = DSD_ANALOG_DEMOD_AM;
    opts.analog_am_bandwidth_hz = 10000;
    rc |= expect_int("AM: rtl input holds the width to 8 kHz",
                     svc_check_rtl_input_analog_width(&opts, &state, why, sizeof why), -1);
    rc |= expect_int("AM: airspy input holds the width to 8 kHz",
                     svc_check_airspy_input_analog_width(&opts, &state, why, sizeof why), -1);
    opts.rtl_dsp_bw_khz = 16;
    rc |= expect_int("AM: airspy input at 16 kHz takes it",
                     svc_check_airspy_input_analog_width(&opts, &state, why, sizeof why), 0);
    rc |= expect_int("null options", svc_check_airspy_input_analog_width(NULL, &state, why, sizeof why), -1);
    return rc;
}

static int
test_rtl_gain_scan_contracts(void) {
    int rc = 0;
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    if (!opts || !state) {
        free(state);
        free(opts);
        return 1;
    }
    /* The coordinator returns -1 with no scan, 0 while a target overrides the gain, and 1 when it applies now. */
    for (int outcome = -1; outcome <= 1; ++outcome) {
        DSD_MEMSET(opts, 0, sizeof(*opts));
        DSD_MEMSET(state, 0, sizeof(*state));
        reset_rtl_restart_stubs();
        g_rtl_create_result = g_rtl_start_result = 0;
        opts->audio_in_type = AUDIO_IN_RTL;
        opts->rtl_gain_value = 7;
        state->trunk_scan_target_count = outcome < 0 ? 0 : 1;
        state->trunk_scan_gain_override = outcome == 0;
        state->trunk_scan_configured_gain = 20;

        rc |= expect_int("gain service accepts the edit", svc_rtl_set_gain(opts, state, 99), 0);
        rc |= expect_int("gain service keeps a target override", opts->rtl_gain_value, outcome == 0 ? 7 : 49);
        rc |= expect_int("gain service stores the clamped scan default", state->trunk_scan_configured_gain,
                         outcome < 0 ? 20 : 49);
        rc |= expect_int("only an effective gain restarts the receiver", g_rtl_create_calls, outcome != 0);
        rc |= expect_int("only an effective gain starts the replacement", g_rtl_start_calls, outcome != 0);
        rc |= expect_int("shadowed gain leaves no pending restart", opts->rtl_needs_restart, 0);
        rc |= expect_int("gain service releases the guard", g_p25_tick_guard_depth, 0);
        rc |= expect_int("gain service never nests the restart guard", g_p25_tick_guard_errors, 0);
        rc |= expect_int("gain restart holds the guard", g_rtl_lifecycle_outside_guard, 0);
    }
    reset_rtl_restart_stubs();
    free(state);
    free(opts);
    return rc;
}

/* The dongle the options and the spec name: @p serial (when non-empty) or @p index, and the spec @p spec. */
static int
expect_rtl_device(const char* what, const dsd_opts* opts, const char* spec_field, int index, const char* serial,
                  const char* spec) {
    const int ok = strcmp(opts->rtl_dev_serial, serial) == 0 && (serial[0] != '\0' || opts->rtl_dev_index == index)
                   && strcmp(spec_field, spec) == 0;
    if (!ok) {
        DSD_FPRINTF(stderr, "  %s: index %d serial '%s' spec '%s'; want index %d serial '%s' spec '%s'\n", what,
                    opts->rtl_dev_index, opts->rtl_dev_serial, spec_field, index, serial, spec);
    }
    return expect_int(what, ok, 1);
}

/*
 * The device change selects the RTL-SDR by serial or by index (svc_rtl_set_device()): the running stream restarts on
 * it inside one hold of the P25 SM tick guard, and the spec a save reads names it (B2: the change used to leave the old
 * index in the spec, so a save wrote the device that ran before; APP_COMMAND_QUEUE saves through the real snapshot). A start that fails puts the serial, the spec and the
 * running dongle back, without the I/Q capture the stream that ran recorded. An rtl_tcp source has no local dongle to
 * select: refused, the server not reconnected. With PCM running, the spec a switch back opens is rewritten, keeping
 * its tuning, so the switch opens the dongle staged. A serial the rule refuses changes nothing.
 */
static int
test_rtl_set_device_selects_and_rolls_back(void) {
    int rc = 0;
    /* Heap fixtures for this case alone (AGENTS.md: dsd_opts and dsd_state live on the heap). */
    dsd_opts* opts = (dsd_opts*)calloc(1U, sizeof *opts);
    dsd_state* state = (dsd_state*)calloc(1U, sizeof *state);
    if (!opts || !state) {
        free(state);
        free(opts);
        return 1;
    }
    reset_rtl_restart_stubs();
    g_rtl_create_result = g_rtl_start_result = 0;
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->rtl_dev_index = 2;
    DSD_SNPRINTF(opts->rtl_dev_serial, sizeof opts->rtl_dev_serial, "%s", "AAAA");
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "rtl:serial=AAAA:851375000:22:0:24");
    state->rtl_ctx = (RtlSdrContext*)state;

    int stopped = -1;
    rc |= expect_int("serial A to B", svc_rtl_set_device(opts, state, 0, "BBBB", &stopped), 0);
    rc |= expect_rtl_device("serial A to B", opts, opts->audio_in_dev, 2, "BBBB", "rtl:serial=BBBB:851375000:22:0:24");
    rc |= expect_int("serial B opened", strcmp(g_rtl_opened_serial, "BBBB") == 0 && stopped == 0, 1);
    rc |= expect_int(
        "the change holds the guard once",
        g_p25_tick_guard_enter_calls == 1 && g_p25_tick_guard_depth == 0 && g_rtl_lifecycle_outside_guard == 0, 1);

    rc |= expect_int("serial B to index 0", svc_rtl_set_device(opts, state, 0, NULL, NULL), 0);
    rc |= expect_rtl_device("serial B to index 0", opts, opts->audio_in_dev, 0, "", "rtl:0:851375000:22:0:24");
    rc |= expect_int("index 0 opened", g_rtl_opened_index == 0 && g_rtl_opened_serial[0] == '\0', 1);

    rc |= expect_int("index 0 to index 1", svc_rtl_set_device(opts, state, 1, NULL, NULL), 0);
    rc |= expect_rtl_device("the spec names index 1, not the stale 0 (B2)", opts, opts->audio_in_dev, 1, "",
                            "rtl:1:851375000:22:0:24");

    rc |= expect_int("index 1 to serial A", svc_rtl_set_device(opts, state, 0, "AAAA", NULL), 0);
    /* A dongle that is not plugged in: the start fails, serial A comes back and runs again, its capture off. */
    DSD_SNPRINTF(g_rtl_missing_serial, sizeof g_rtl_missing_serial, "%s", "CCCC");
    opts->iq_capture_requested = 1;
    DSD_SNPRINTF(opts->iq_capture_path, sizeof opts->iq_capture_path, "%s", "cap.iq");
    g_rtl_create_calls = 0;
    g_p25_tick_guard_enter_calls = 0;
    rc |= expect_int("a missing serial fails", svc_rtl_set_device(opts, state, 0, "CCCC", &stopped), -1);
    rc |= expect_rtl_device("a missing serial puts A back", opts, opts->audio_in_dev, 1, "AAAA",
                            "rtl:serial=AAAA:851375000:22:0:24");
    rc |= expect_int("serial A runs again",
                     g_rtl_create_calls == 2 && state->rtl_ctx != NULL && strcmp(g_rtl_opened_serial, "AAAA") == 0, 1);
    rc |= expect_int("the rollback reports the capture it stopped", stopped == 1 && opts->iq_capture_requested == 0, 1);
    rc |= expect_int(
        "the rollback runs inside the one hold",
        g_p25_tick_guard_enter_calls == 1 && g_p25_tick_guard_depth == 0 && g_rtl_lifecycle_outside_guard == 0, 1);

    /* A serial the rule refuses changes nothing and starts nothing. */
    g_rtl_create_calls = 0;
    rc |= expect_int("a refused serial", svc_rtl_set_device(opts, state, 0, "A:B", NULL), -1);
    rc |= expect_rtl_device("a refused serial changes nothing", opts, opts->audio_in_dev, 1, "AAAA",
                            "rtl:serial=AAAA:851375000:22:0:24");
    rc |= expect_int("a refused serial starts nothing", g_rtl_create_calls, 0);

    /* A bare `rtl` names the device it opens. */
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "rtl");
    rc |= expect_int("a bare rtl", svc_rtl_set_device(opts, state, 0, "1090", NULL), 0);
    rc |= expect_rtl_device("a bare rtl names the serial", opts, opts->audio_in_dev, 1, "1090", "rtl:serial=1090");

    /* rtl_tcp: the server chose its dongle. Nothing changes, nothing reconnects. */
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "rtltcp:127.0.0.1:1234:851375000");
    g_rtl_create_calls = 0;
    g_rtl_stop_calls = 0;
    rc |= expect_int("rtl_tcp is not supported", svc_rtl_set_device(opts, state, 3, NULL, NULL), DSD_ERR_NOT_SUPPORTED);
    rc |= expect_int("rtl_tcp keeps its stream and selector",
                     g_rtl_create_calls == 0 && g_rtl_stop_calls == 0 && strcmp(opts->rtl_dev_serial, "1090") == 0, 1);

    /* PCM running: the RTL-SDR spec a switch back opens is rewritten, its tuning kept; nothing starts. */
    opts->audio_in_type = AUDIO_IN_PULSE;
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "pulse");
    DSD_SNPRINTF(opts->radio_in_dev, sizeof opts->radio_in_dev, "%s", "rtl:serial=AAAA:851375000:22:0:24");
    state->rtl_ctx = NULL;
    rc |= expect_int("staged on PCM", svc_rtl_set_device(opts, state, 0, "BBBB", NULL), 0);
    /* Staged, the spec alone names the dongle: the options keep the one that last opened until a start opens it. */
    rc |= expect_str("staged serial", opts->radio_in_dev, "rtl:serial=BBBB:851375000:22:0:24");
    rc |= expect_int("staged starts nothing", g_rtl_create_calls == 0 && opts->rtl_needs_restart == 1, 1);
    char dest[sizeof opts->radio_in_dev];
    dsd_app_radio_row_destination(opts, dest, sizeof dest);
    rc |= expect_str("the switch back opens the staged serial", dest, "rtl:serial=BBBB:851375000:22:0:24");
    rc |= expect_int("staged index", svc_rtl_set_device(opts, state, 2, NULL, NULL), 0);
    rc |= expect_str("staged index", opts->radio_in_dev, "rtl:2:851375000:22:0:24");
    rc |= expect_str("PCM input untouched", opts->audio_in_dev, "pulse");

    /* A config applied on PCM staged its RTL-SDR spec in audio_in_dev, which the switch back opens before radio_in_dev
       (dsd_app_radio_row_source_field()): the change rewrites that spec, not the one the switch would pass over. */
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "rtl:serial=AAAA:851375000:22:0:24");
    DSD_SNPRINTF(opts->radio_in_dev, sizeof opts->radio_in_dev, "%s", "rtl:serial=CCCC:460125000:22:0:24");
    rc |= expect_int("staged over a config's spec", svc_rtl_set_device(opts, state, 0, "BBBB", NULL), 0);
    rc |= expect_str("the config's spec names B", opts->audio_in_dev, "rtl:serial=BBBB:851375000:22:0:24");
    rc |=
        expect_str("the spec the switch passes over is left", opts->radio_in_dev, "rtl:serial=CCCC:460125000:22:0:24");
    dsd_app_radio_row_destination(opts, dest, sizeof dest);
    rc |= expect_str("the switch back opens B", dest, "rtl:serial=BBBB:851375000:22:0:24");

    /* The RTL-SDR row would open another radio (an rtl_tcp server a switch to PCM left): no local dongle to select. */
    opts->audio_in_type = AUDIO_IN_PULSE;
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "pulse");
    DSD_SNPRINTF(opts->radio_in_dev, sizeof opts->radio_in_dev, "%s", "rtltcp:127.0.0.1:1234:851375000");
    DSD_SNPRINTF(opts->rtl_dev_serial, sizeof opts->rtl_dev_serial, "%s", "BBBB");
    rc |= expect_int("PCM over a remembered rtl_tcp: not supported", svc_rtl_set_device(opts, state, 1, NULL, NULL),
                     DSD_ERR_NOT_SUPPORTED);
    rc |= expect_int("PCM over a remembered rtl_tcp: nothing changes",
                     strcmp(opts->rtl_dev_serial, "BBBB") == 0
                         && strcmp(opts->radio_in_dev, "rtltcp:127.0.0.1:1234:851375000") == 0,
                     1);

    /* No receiver running (an RTL-SDR input whose last start failed): a change whose start fails puts the options back
       and opens nothing in their place. */
    opts->audio_in_type = AUDIO_IN_RTL;
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "rtl:serial=AAAA:851375000:22:0:24");
    DSD_SNPRINTF(opts->rtl_dev_serial, sizeof opts->rtl_dev_serial, "%s", "AAAA");
    state->rtl_ctx = NULL;
    DSD_SNPRINTF(g_rtl_missing_serial, sizeof g_rtl_missing_serial, "%s", "DDDD");
    g_rtl_create_calls = 0;
    g_rtl_opened_serial[0] = '\0';
    rc |= expect_int("no receiver: the change fails", svc_rtl_set_device(opts, state, 0, "DDDD", &stopped), -1);
    rc |= expect_rtl_device("no receiver: the options come back", opts, opts->audio_in_dev, 2, "AAAA",
                            "rtl:serial=AAAA:851375000:22:0:24");
    rc |= expect_int(
        "no receiver: nothing else opens",
        g_rtl_create_calls == 1 && state->rtl_ctx == NULL && g_rtl_opened_serial[0] == '\0' && stopped == 0, 1);
    reset_rtl_restart_stubs();
    free(state);
    free(opts);
    return rc;
}

static int
test_rtl_service_option_contracts(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));

    /* Issue #578: the switch holds the P25 SM tick guard across its rewrite, its start and any rollback, so the
       service restarts under the caller's hold. */
    reset_rtl_restart_stubs();
    g_p25_tick_guard_depth = 1;
    rc |= expect_int("rtl enable null opts", svc_rtl_enable_input_locked(NULL, &state), -1);
    rc |= expect_int("rtl enable null state", svc_rtl_enable_input_locked(&opts, NULL), -1);
    rc |= expect_int("rtl enable restart failure", svc_rtl_enable_input_locked(&opts, &state), -1);
    rc |= expect_int("rtl enable selects rtl input before restart", opts.audio_in_type, AUDIO_IN_RTL);
    rc |= expect_int("rtl enable leaves stream stopped after create failure", opts.rtl_started, 0);
    rc |= expect_int(
        "rtl enable restarts under the caller's hold",
        g_p25_tick_guard_enter_calls == 0 && g_p25_tick_guard_depth == 1 && g_rtl_lifecycle_outside_guard == 0, 1);
    reset_rtl_restart_stubs();

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_SNPRINTF(opts.audio_in_dev, sizeof opts.audio_in_dev, "%s", "soapy:driver=rtlsdr");
    rc |= expect_int("soapy dev index is unsupported", svc_rtl_set_device(&opts, &state, 2, NULL, NULL),
                     DSD_ERR_NOT_SUPPORTED);

    DSD_SNPRINTF(opts.audio_in_dev, sizeof opts.audio_in_dev, "%s", "rtl");
    rc |= expect_int("rtl dev index clamps low", svc_rtl_set_device(&opts, &state, -3, NULL, NULL), 0);
    rc |= expect_int("rtl dev index stored", opts.rtl_dev_index, 0);
    rc |= expect_int("rtl dev index marks restart", opts.rtl_needs_restart, 1);

    /* A failed start puts the device that ran back and starts it again (both fail here). */
    opts.audio_in_type = AUDIO_IN_RTL;
    rc |= expect_int("active rtl dev index returns restart failure", svc_rtl_set_device(&opts, &state, 4, NULL, NULL),
                     -1);
    rc |= expect_int("active rtl dev index puts the index that ran back", opts.rtl_dev_index, 0);
    rc |= expect_int("active rtl restart clears pending flag before create failure", opts.rtl_needs_restart, 0);

    opts.audio_in_type = 0;
    rc |= expect_int("rtl gain clamps high", svc_rtl_set_gain(&opts, &state, 99), 0);
    rc |= expect_int("rtl gain stored", opts.rtl_gain_value, 49);
    char why[160];
    rc |= expect_int("rtl bandwidth invalid defaults", svc_rtl_set_bandwidth(&opts, &state, 7, why, sizeof why), 0);
    rc |= expect_int("rtl bandwidth default stored", opts.rtl_dsp_bw_khz, 48);
    rc |= expect_int("rtl bandwidth 72 stored", svc_rtl_set_bandwidth(&opts, &state, 72, why, sizeof why), 0);
    rc |= expect_int("rtl bandwidth 72 kept", opts.rtl_dsp_bw_khz, 72);
    rc |= expect_int("rtl bandwidth valid stored", svc_rtl_set_bandwidth(&opts, &state, 12, why, sizeof why), 0);
    rc |= expect_int("rtl bandwidth exact stored", opts.rtl_dsp_bw_khz, 12);
    /* Issue #806: an Airspy runs 72 kHz exactly (the live rate step lands its capture rate on it), so it takes it as an
       RTL-SDR does, with the reopen marked (it was refused: "no Airspy sample rate halves to it"). */
    DSD_SNPRINTF(opts.audio_in_dev, sizeof opts.audio_in_dev, "%s", "airspy:serial=0123456789abcdef");
    opts.rtl_needs_restart = 0;
    rc |= expect_int("airspy takes 72 kHz", svc_rtl_set_bandwidth(&opts, &state, 72, why, sizeof why), 0);
    rc |= expect_int("airspy 72 kHz stored", opts.rtl_dsp_bw_khz == 72 && opts.rtl_needs_restart == 1, 1);
    rc |= expect_str("airspy 72 kHz gives no reason", why, "");
    rc |= expect_int("airspy takes 48 kHz", svc_rtl_set_bandwidth(&opts, &state, 48, why, sizeof why), 0);
    rc |= expect_int("airspy 48 kHz stored", opts.rtl_dsp_bw_khz, 48);
    opts.audio_in_dev[0] = '\0';
    rc |= expect_int("rtl bandwidth back to 12", svc_rtl_set_bandwidth(&opts, &state, 12, why, sizeof why), 0);

    /* Issue #524: under AM an RTL-SDR or rtl_tcp input's DSP bandwidth is the rate the AM width has to fit, the 6 kHz
     * default included (8 kHz is the narrowest bandwidth that fits it). A bandwidth that cannot is refused before
     * anything changes, instead of a restart whose stream start refuses it and leaves no input. */
    opts.analog_only = 1;
    opts.monitor_input_audio = 1;
    opts.analog_demod = DSD_ANALOG_DEMOD_AM;
    opts.rtl_needs_restart = 0;
    DSD_SNPRINTF(opts.audio_in_dev, sizeof opts.audio_in_dev, "%s", "rtl:0:118.1M:22:0:12");
    rc |= expect_int("am default refuses a 6 kHz bandwidth", svc_rtl_set_bandwidth(&opts, &state, 6, why, sizeof why),
                     -1);
    rc |= expect_int("refused bandwidth not stored", opts.rtl_dsp_bw_khz, 12);
    rc |= expect_int("refused bandwidth marks no restart", opts.rtl_needs_restart, 0);
    rc |= expect_int("refusal names the bandwidth, the width and the fix",
                     strcmp(why, "DSP BW 6 kHz cannot filter AM 6 kHz (max 4.2 kHz); no AM width fits it; keep a "
                                 "wider DSP bandwidth")
                         == 0,
                     1);
    rc |= expect_int("am default fits an 8 kHz bandwidth", svc_rtl_set_bandwidth(&opts, &state, 8, why, sizeof why), 0);
    rc |= expect_int("fitting bandwidth stored", opts.rtl_dsp_bw_khz, 8);
    opts.analog_am_bandwidth_hz = 10000;
    rc |= expect_int("explicit am width refuses a bandwidth that cannot filter it",
                     svc_rtl_set_bandwidth(&opts, &state, 12, why, sizeof why), -1);
    rc |= expect_int("an explicit width that narrowing fixes says so",
                     strcmp(why, "DSP BW 12 kHz cannot filter AM 10 kHz (max 9.6 kHz); narrow the AM width first") == 0,
                     1);
    rc |= expect_int("explicit am width fits 16 kHz", svc_rtl_set_bandwidth(&opts, &state, 16, why, sizeof why), 0);
    /* Issue #806: a SoapySDR or Airspy device runs at its DSP bandwidth too (its capture rate is stepped to it), so a
       bandwidth that cannot filter the width is refused up front there as well, with nothing changed (before, it was
       left to the stream start's check against the rate the device delivered). */
    static const char* const devices[] = {"airspy", "soapy:driver=sdrplay"};
    for (size_t d = 0; d < sizeof devices / sizeof devices[0]; d++) {
        DSD_SNPRINTF(opts.audio_in_dev, sizeof opts.audio_in_dev, "%s", devices[d]);
        opts.rtl_needs_restart = 0;
        rc |= expect_int(devices[d], svc_rtl_set_bandwidth(&opts, &state, 4, why, sizeof why), -1);
        rc |= expect_int(devices[d], opts.rtl_dsp_bw_khz == 16 && opts.rtl_needs_restart == 0, 1);
        rc |= expect_str(devices[d], why,
                         "DSP BW 4 kHz cannot filter AM 10 kHz (max 2.4 kHz); no AM width fits it; "
                         "keep a wider DSP bandwidth");
        rc |= expect_int(devices[d], svc_rtl_set_bandwidth(&opts, &state, 24, why, sizeof why), 0);
        rc |= expect_int(devices[d], opts.rtl_dsp_bw_khz, 24);
        rc |= expect_int(devices[d], svc_rtl_set_bandwidth(&opts, &state, 16, why, sizeof why), 0);
    }
    /* FM (the unset NFM default, which no rate refuses) and digital modes hold no bandwidth. */
    DSD_SNPRINTF(opts.audio_in_dev, sizeof opts.audio_in_dev, "%s", "rtl");
    opts.analog_demod = DSD_ANALOG_DEMOD_FM;
    rc |= expect_int("fm default takes any bandwidth", svc_rtl_set_bandwidth(&opts, &state, 4, why, sizeof why), 0);
    opts.analog_only = 0;
    opts.monitor_input_audio = 0;
    opts.analog_am_bandwidth_hz = 0;
    opts.rtl_dsp_bw_khz = 12;

    rc |= expect_int("rtl squelch stores converted threshold", svc_rtl_set_sql_db(&opts, &state, -12.5), 0);
    rc |= expect_double("rtl squelch level stored", opts.rtl_squelch_level, pow(10.0, -1.25));

    /* 0 dB is full scale: as a threshold it closes the gate forever, so it is the
     * natural spelling of "off" and matches what 0 means in the CLI and config.
     * Without it neither UI could switch the squelch off at all. */
    rc |= expect_int("rtl squelch accepts zero", svc_rtl_set_sql_db(&opts, &state, 0.0), 0);
    rc |= expect_double("rtl squelch zero switches off", opts.rtl_squelch_level, 0.0);
    rc |= expect_int("rtl squelch accepts positive", svc_rtl_set_sql_db(&opts, &state, 3.0), 0);
    rc |= expect_double("rtl squelch positive switches off", opts.rtl_squelch_level, 0.0);
    /* A level from the menu puts a level squelch in force in place of an auto one, and the demod hears the whole
       setting (issue #518 follow-up), on the radio input it gates (issue #899: a receiver hears its channel's gate). */
    opts.audio_in_type = AUDIO_IN_RTL;
    opts.rtl_squelch_mode = DSD_SQUELCH_MODE_AUTO;
    opts.rtl_squelch_margin_db = 6;
    g_squelch_setting_pushes = 0;
    g_squelch_level_pushes = 0;
    rc |= expect_int("rtl squelch level over auto", svc_rtl_set_sql_db(&opts, &state, -60.0), 0);
    rc |= expect_int("rtl squelch level over auto: mode", opts.rtl_squelch_mode, DSD_SQUELCH_MODE_LEVEL);
    rc |= expect_int("rtl squelch level over auto: pushed", g_squelch_level_pushes, 1);
    rc |= expect_double("rtl squelch level over auto: pushed level", (double)g_squelch_level_pushed, 1e-6);
    /* svc_rtl_push_channel_squelch(): a level as a level, an auto squelch whole (issue #899: the engine's settle writes
       it for the channel on air). */
    opts.rtl_squelch_mode = DSD_SQUELCH_MODE_AUTO;
    svc_rtl_push_channel_squelch(&opts, &state);
    rc |= expect_int("auto squelch pushed whole", g_squelch_setting_pushes, 1);
    rc |= expect_int("auto squelch pushed margin", g_squelch_setting_pushed.margin_db, 6);
    rc |= expect_int("auto squelch pushed no level", g_squelch_level_pushes, 1);
    opts.rtl_squelch_mode = DSD_SQUELCH_MODE_LEVEL;
    svc_rtl_push_channel_squelch(&opts, &state);
    rc |= expect_int("level squelch pushed as a level", g_squelch_level_pushes, 2);
    svc_rtl_push_channel_squelch(NULL, &state);
    opts.audio_in_type = 0;
    rc |= expect_int("rtl volume invalid defaults", svc_rtl_set_volume_mult(&opts, -1), 0);
    rc |= expect_int("rtl volume default stored", opts.rtl_volume_multiplier, 1);
    rc |= expect_int("rtl volume valid stored", svc_rtl_set_volume_mult(&opts, 3), 0);
    rc |= expect_int("rtl volume exact stored", opts.rtl_volume_multiplier, 3);

    state.rtl_ctx = (RtlSdrContext*)&state;
    rc |= expect_int("rtl bias tee live apply", svc_rtl_set_bias_tee(&opts, &state, 7), 0);
    rc |= expect_int("rtl bias tee boolean stored", opts.rtl_bias_tee, 1);
    g_rtltcp_autotune_result = -1;
    rc |= expect_int("rtltcp autotune live failure", svc_rtltcp_set_autotune(&opts, &state, 1), -1);
    rc |= expect_int("rtltcp autotune failure preserves state", opts.rtltcp_autotune, 0);
    g_rtltcp_autotune_result = 0;
    rc |= expect_int("rtltcp autotune live apply", svc_rtltcp_set_autotune(&opts, &state, 1), 0);
    rc |= expect_int("rtltcp autotune stored", opts.rtltcp_autotune, 1);
    rc |= expect_int("rtl auto ppm live apply", svc_rtl_set_auto_ppm(&opts, &state, 0), 0);
    rc |= expect_int("rtl auto ppm stored", opts.rtl_auto_ppm, 0);
    opts.rtl_auto_ppm = 1;
    opts.rtl_iq_balance = 1;
    opts.rtl_iq_dc_block = 1;
    svc_rtl_hand_over_front_end(&opts, &state);
    rc |= expect_int("handed over: auto ppm", g_auto_ppm_asked, 1);
    rc |= expect_int("handed over: iq balance", g_iq_balance_asked, 1);
    rc |= expect_int("handed over: iq dc block", g_iq_dc_asked, 1);
    state.rtl_ctx = NULL;
    opts.rtl_auto_ppm = 0;
    svc_rtl_hand_over_front_end(&opts, &state);
    rc |= expect_int("no stream, nothing handed over", g_auto_ppm_asked, 1);
    state.rtl_ctx = (RtlSdrContext*)&state;

    return rc;
}
#endif

#ifdef USE_RADIO
/* Issue #526: RTL_SET_BW is unscoped, so the stream it reopens starts on the settings in force: while an nfm scan row
 * with its own width is on air, that width. A start refuses a width its DSP rate cannot filter, which would leave the
 * session with no radio input, so a bandwidth that cannot run the width is refused before anything changes, and the
 * running stream is kept. One that can reopens as before, and so does any bandwidth once the row has left. */
static int
test_rtl_bandwidth_holds_the_analog_width_in_force(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    reset_rtl_restart_stubs();
    opts.audio_in_type = AUDIO_IN_RTL;
    DSD_SNPRINTF(opts.audio_in_dev, sizeof opts.audio_in_dev, "%s", "rtl:0:154430000:0:0:24");
    opts.rtl_dsp_bw_khz = 24;
    RtlSdrContext* const running = (RtlSdrContext*)&state;
    state.rtl_ctx = running;

    dsd_scan_option_values row = {0};
    row.present = DSD_SCAN_OPT_BANDWIDTH;
    row.channel_bw_hz = 12500;
    rc |= expect_int("nfm row entered", dsd_scan_mode_enter(&opts, &state, DSD_SCAN_MODE_NFM), 0);
    rc |= expect_int("nfm row options", dsd_scan_mode_options(&opts, &state, &row), 0);
    rc |= expect_int("nfm row width in force", dsd_opts_analog_width_hz(&opts), 12500);

    /* 12 kHz filters at most 9.6 kHz. The toast names the row's width, which the width controls do not edit. */
    char why[128];
    rc |= expect_int("unfit bandwidth refused", svc_rtl_set_bandwidth(&opts, &state, 12, why, sizeof why), -1);
    rc |= expect_int("unfit bandwidth reason",
                     strcmp(why, "DSP BW 12 kHz cannot filter the scan row's NFM 12.5 kHz (max 9.6 kHz); keep a wider "
                                 "DSP bandwidth")
                         == 0,
                     1);
    rc |= expect_int("refused bandwidth keeps the DSP bandwidth", opts.rtl_dsp_bw_khz, 24);
    rc |= expect_int("refused bandwidth keeps the running stream", state.rtl_ctx == running, 1);
    rc |= expect_int("refused bandwidth never reopens",
                     g_rtl_stop_calls + g_rtl_destroy_calls + g_rtl_create_calls + g_rtl_start_calls, 0);

    /* 16 kHz filters up to 13.2 kHz. */
    g_rtl_create_result = 0;
    g_rtl_start_result = 0;
    rc |= expect_int("fitting bandwidth applied", svc_rtl_set_bandwidth(&opts, &state, 16, why, sizeof why), 0);
    rc |= expect_int("fitting bandwidth stored", opts.rtl_dsp_bw_khz, 16);
    rc |= expect_int("fitting bandwidth reopens", g_rtl_start_calls, 1);

    /* The row has left: nothing in force holds the bandwidth. */
    dsd_scan_mode_leave(&opts, &state);
    rc |= expect_int("configured width after the row", dsd_opts_analog_width_hz(&opts), 0);
    rc |= expect_int("bandwidth after the row applied", svc_rtl_set_bandwidth(&opts, &state, 12, why, sizeof why), 0);
    rc |= expect_int("bandwidth after the row stored", opts.rtl_dsp_bw_khz, 12);

    /* An nfm row without a width of its own runs the configured width, which the digital session holds nowhere else:
       held the same way, with the width's own fix. */
    opts.rtl_dsp_bw_khz = 24;
    opts.analog_nfm_bandwidth_hz = 12500;
    rc |= expect_int("configured width row entered", dsd_scan_mode_enter(&opts, &state, DSD_SCAN_MODE_NFM), 0);
    rc |= expect_int("configured width row options", dsd_scan_mode_options(&opts, &state, NULL), 0);
    rc |= expect_int("configured width row refused", svc_rtl_set_bandwidth(&opts, &state, 12, why, sizeof why), -1);
    rc |= expect_int(
        "configured width row reason",
        strcmp(why, "DSP BW 12 kHz cannot filter NFM 12.5 kHz (max 9.6 kHz); narrow the NFM width first") == 0, 1);
    dsd_scan_mode_leave(&opts, &state);

    /* An AM session, as the AM preset leaves it: an nfm row runs FM at a width of its own meanwhile, and its leave
       returns to the configured AM width. A reopen that could not filter that width would leave the session, once the
       row leaves, asking the front end for a monitor it refuses, so the AM width is held to the rate too, both by the
       bandwidth command and by a switch onto the RTL input. */
    opts.analog_nfm_bandwidth_hz = 0;
    opts.analog_only = 1;
    opts.analog_demod = DSD_ANALOG_DEMOD_AM;
    opts.analog_am_bandwidth_hz = 10000;
    row.channel_bw_hz = 8000;
    rc |= expect_int("am session nfm row entered", dsd_scan_mode_enter(&opts, &state, DSD_SCAN_MODE_NFM), 0);
    rc |= expect_int("am session nfm row options", dsd_scan_mode_options(&opts, &state, &row), 0);
    rc |= expect_int("am session row runs its own nfm width",
                     opts.analog_demod == DSD_ANALOG_DEMOD_FM && dsd_opts_analog_width_hz(&opts) == 8000, 1);
    rc |= expect_int("am width held", svc_rtl_set_bandwidth(&opts, &state, 12, why, sizeof why), -1);
    rc |= expect_int("am width reason",
                     strcmp(why, "DSP BW 12 kHz cannot filter AM 10 kHz (max 9.6 kHz); narrow the AM width first") == 0,
                     1);
    rc |= expect_int("am width keeps the DSP bandwidth", opts.rtl_dsp_bw_khz, 24);
    opts.rtl_dsp_bw_khz = 12;
    rc |= expect_int("am width held on a switch onto the rtl input",
                     svc_check_rtl_input_analog_width(&opts, &state, why, sizeof why), -1);
    opts.rtl_dsp_bw_khz = 24;
    rc |= expect_int("am session fitting bandwidth applied", svc_rtl_set_bandwidth(&opts, &state, 16, why, sizeof why),
                     0);
    dsd_scan_mode_leave(&opts, &state);
    rc |= expect_int("am session back after the row",
                     opts.analog_demod == DSD_ANALOG_DEMOD_AM && dsd_opts_analog_width_hz(&opts) == 10000, 1);

    reset_rtl_restart_stubs();
    dsd_state_ext_free_all(&state);
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    return rc;
}
#endif

static int
test_file_network_and_import_failure_contracts(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    opts.udp_sockfdA = DSD_INVALID_SOCKET; /* as dsd_init() leaves it: no analog socket */
    DSD_MEMSET(&state, 0, sizeof(state));

    rc |= expect_int("symbol out empty path", svc_open_symbol_out(&opts, &state, ""), -1);
    rc |= expect_int("symbol out failed open", svc_open_symbol_out(&opts, &state, "capture.sym"), -1);
    rc |= expect_str("symbol out path still stored", opts.symbol_out_file, "capture.sym");

    rc |= expect_int("static wav invalid path", svc_open_static_wav(&opts, &state, ""), -1);
    /* A file that does not open changes nothing (issue #708): the path and the mode stay as they were. */
    rc |= expect_int("static wav failed open", svc_open_static_wav(&opts, &state, "static.wav"), -1);
    rc |= expect_str("static wav failed open keeps the path", opts.wav_out_file, "");
    rc |= expect_int("static wav failed open keeps the mode", opts.static_wav_file, 0);
    rc |= expect_int("raw wav failed open", svc_open_raw_wav(&opts, &state, "raw.wav"), -1);
    rc |= expect_str("raw wav failed open keeps the path", opts.wav_out_file_raw, "");

    rc |= expect_int("dsp output empty name", svc_set_dsp_output_file(&opts, ""), -1);
    rc |= expect_int("dsp output valid name", svc_set_dsp_output_file(&opts, "symbols.dsp"), 0);
    rc |= expect_str("dsp output path uses DSP directory", opts.dsp_out_file, "./DSP/symbols.dsp");
    rc |= expect_int("dsp output flag set", opts.use_dsp_output, 1);

    rc |= expect_int("udp output invalid port", svc_udp_output_config(&opts, &state, "127.0.0.1", 0), -1);

    g_chan_import_result = -1;
    rc |= expect_int("channel import failure", svc_import_channel_map(&opts, &state, "channels.csv"), -1);
    rc |= expect_str("failed channel import keeps path", opts.chan_in_file, "");
    svc_group_list_result group_result;
    rc |= expect_int("group import failure", svc_import_group_list(&opts, &state, "groups.csv", &group_result), -1);
    rc |= expect_str("failed group import keeps path", opts.group_in_file, "");
    rc |= expect_int("group import failure names a missing file", (int)group_result.status, SVC_GROUP_LIST_NOT_FOUND);
    rc |= expect_int("keys dec import failure", svc_import_keys_dec(&opts, &state, "keys.csv"), -1);
    rc |= expect_str("keys dec import path stored", opts.key_in_file, "keys.csv");
    rc |= expect_int("keys hex import failure", svc_import_keys_hex(&opts, &state, "keys.hex"), -1);
    rc |= expect_str("keys hex import path stored", opts.key_in_file, "keys.hex");

    return rc;
}

/* The UDP output change (issue #1020 B3-B6): the target goes to udp_audio_retarget(), which makes both sockets for it
 * before the old ones close (IO_UDP_SOCKET_BACKENDS tests that). A target it refuses changes nothing here either: the
 * output type stays and the local streams play on. Once UDP is in force the local device streams close, and a trunked
 * EDACS session turns the -8 monitor off as at startup. While the M17 UDP/IP frame receiver runs, which reads its
 * frames from the UDP output's socket, the change is refused before anything is asked; the flag left beside MBE
 * playback or an M17 encoder, which the engine runs instead, does not refuse it. */
static int
test_udp_output_change(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.audio_out_type = 0;
    g_retarget_calls = 0;
    g_close_output_calls = 0;

    g_retarget_result = -1;
    rc |= expect_int("a refused udp target", svc_udp_output_config(&opts, &state, "bad.invalid", 23456), -1);
    rc |= expect_int("the target is asked for", g_retarget_calls, 1);
    rc |= expect_str("its host", g_retarget_host, "bad.invalid");
    rc |= expect_int("its port", g_retarget_port, 23456);
    rc |= expect_int("the output type stays", opts.audio_out_type, 0);
    rc |= expect_int("the local streams play on", g_close_output_calls, 0);

    g_retarget_result = 0;
    rc |= expect_int("a udp target", svc_udp_output_config(&opts, &state, "127.0.0.1", 23456), 0);
    rc |= expect_int("udp output in force", opts.audio_out_type, 8);
    rc |= expect_int("the local streams close", g_close_output_calls, 1);

    /* A trunked EDACS session (-fh -T -8): the -8 monitor goes off, as `-o udp` at startup turns it off. */
    opts.frame_provoice = 1;
    state.ea_mode = 0;
    opts.trunk_enable = 1;
    opts.monitor_input_audio = 1;
    rc |=
        expect_int("a trunked EDACS session's udp target", svc_udp_output_config(&opts, &state, "127.0.0.1", 23456), 0);
    rc |= expect_int("turns the -8 monitor off", opts.monitor_input_audio, 0);
    opts.frame_provoice = 0;
    opts.trunk_enable = 0;

    /* The M17 UDP/IP receiver owns the socket. */
    opts.m17decoderip = 1;
    g_retarget_calls = 0;
    rc |= expect_int("refused while the M17 receiver runs", svc_udp_output_config(&opts, &state, "127.0.0.1", 23456),
                     SVC_UDP_OUTPUT_M17_RECEIVER);
    rc |= expect_int("nothing asked", g_retarget_calls, 0);
    opts.playfiles = 1;
    rc |= expect_int("MBE playback runs instead", svc_udp_output_config(&opts, &state, "127.0.0.1", 23456), 0);
    opts.playfiles = 0;
    opts.m17encoder = 1;
    rc |= expect_int("an M17 encoder runs instead", svc_udp_output_config(&opts, &state, "127.0.0.1", 23456), 0);
    opts.m17encoder = 0;
    opts.m17decoderip = 0;
    g_retarget_result = -1;
    return rc;
}

/* Issue #637: a -Y map imported while a row runs is judged over the configured policies of the live state, not the
   import's scratch state, which knows no scan row and would read the row's overrides in dsd_opts as the defaults. */
static int
test_channel_map_import_warns_over_configured_policy(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.audio_in_type = AUDIO_IN_WAV;
    opts.wav_sample_rate = 48000;
    rc |= expect_int("configured dcc block",
                     dsd_receive_edit_parse(&opts.receive, DSD_RECEIVE_DCC, 1, "", "7", "", NULL, 0), 0);
    rc |= expect_int("row entered", dsd_scan_mode_enter(&opts, &state, DSD_SCAN_MODE_DMR), 0);
    dsd_scan_option_values row = {0};
    row.present = DSD_SCAN_OPT_DCC; /* --no-dcc-filter */
    rc |= expect_int("row options", dsd_scan_mode_options(&opts, &state, &row), 0);
    rc |= expect_int("the row runs without the filter", opts.receive.filters[DSD_RECEIVE_DCC].enabled, 0);
    g_chan_import_result = 0;
    g_chan_import_count = 1;
    g_chan_import_mode[0] = DSD_SCAN_MODE_DMR;
    g_chan_import_chan[0] = 101;
    g_chan_import_freq[0] = 851000000L;
    g_chan_import_name[0] = NULL;
    g_chan_warn_calls = 0;
    rc |= expect_int("map imported", svc_import_channel_map(&opts, &state, "names.csv"), 0);
    rc |= expect_int("adopted rows warned once", g_chan_warn_calls, 1);
    rc |= expect_int("the live state's rows", g_chan_warn_rows == &state, 1);
    rc |= expect_int("judged over the configured filter", g_chan_warn_dcc_enabled, 1);
    g_chan_import_result = -1;
    g_chan_warn_calls = 0;
    rc |= expect_int("failed import", svc_import_channel_map(&opts, &state, "bad.csv"), -1);
    rc |= expect_int("a failed import warns about nothing", g_chan_warn_calls, 0);
    dsd_scan_mode_leave(&opts, &state);
    dsd_state_ext_free_all(&state);
    dsd_state_trunk_lcn_free(&state);
    return rc;
}

static int
test_channel_map_reimport_replaces_previous_map(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));

    g_chan_import_result = 0;
    g_chan_import_count = 3;
    g_chan_import_mode[0] = DSD_SCAN_MODE_NXDN48;
    g_chan_import_chan[0] = 101;
    g_chan_import_freq[0] = 851000000L;
    g_chan_import_chan[1] = 102;
    g_chan_import_freq[1] = 852000000L;
    g_chan_import_chan[2] = 103;
    g_chan_import_freq[2] = 853000000L;
    g_chan_import_name[0] = "Dispatch";
    g_chan_import_name[1] = NULL;
    g_chan_import_name[2] = "Tac 3";
    rc |= expect_int("chan map first import ok", svc_import_channel_map(&opts, &state, "a.csv"), 0);
    rc |= expect_int("first import lcn count", state.lcn_freq_count, 3);
    rc |= expect_int("first import chan applied", (int)state.trunk_chan_map[101], 851000000);
    rc |= expect_int("first import used count", (int)state.trunk_chan_map_used_count, 3);
    // The names ride with the map they belong to; dropping them here would leave the
    // frontends nothing to label the scanned channel with.
    rc |= expect_str("first import keeps row 0's name", dsd_state_trunk_lcn_name_get(&state, 0U), "Dispatch");
    rc |= expect_str("first import leaves row 1 unnamed", dsd_state_trunk_lcn_name_get(&state, 1U), "");
    rc |= expect_str("first import keeps row 2's name", dsd_state_trunk_lcn_name_get(&state, 2U), "Tac 3");
    // An NXDN DFA site's resolver learns a row the next file will list at the same frequency.
    dsd_nxdn_ca_apply(&state, (2U << 12) | 0x21U, 1U, 1U, 2U);
    dsd_nxdn_dfa_learn(&state, 201U, 860000000L);

    g_chan_import_count = 2;
    g_chan_import_chan[0] = 201;
    g_chan_import_freq[0] = 860000000L;
    g_chan_import_chan[1] = 202;
    g_chan_import_freq[1] = 861000000L;
    g_chan_import_name[0] = NULL;
    g_chan_import_name[2] = NULL;
    rc |= expect_int("chan map reimport ok", svc_import_channel_map(&opts, &state, "b.csv"), 0);
    // A file with no name column replaces the previous file's names with nothing, the same
    // way it replaces its frequencies: a surviving "Dispatch" would now label row 0 of a
    // map that never claimed it.
    rc |= expect_int("nameless reimport drops the name store", (int)(state.trunk_lcn_name == NULL), 1);
    rc |= expect_str("nameless reimport reads back empty", dsd_state_trunk_lcn_name_get(&state, 0U), "");
    rc |= expect_int("reimport replaces lcn count", state.lcn_freq_count, 2);
    rc |= expect_int("reimport clears stale chan", (int)state.trunk_chan_map[101], 0);
    rc |= expect_int("reimport applies new chan", (int)state.trunk_chan_map[201], 860000000);
    rc |= expect_int("reimport replaces used count", (int)state.trunk_chan_map_used_count, 2);
    rc |= expect_int("reimport replaces lcn list", (int)state.trunk_lcn_freq[0], 860000000);
    // That row is the file's now: a change of the DFA parameters must not drop it.
    dsd_nxdn_ca_invalidate(&state);
    rc |= expect_int("reimported row survives a DFA parameter change", (int)state.trunk_chan_map[201], 860000000);

    g_chan_import_result = -1;
    rc |= expect_int("failed reimport rc", svc_import_channel_map(&opts, &state, "bad.csv"), -1);
    rc |= expect_int("failed reimport preserves lcn count", state.lcn_freq_count, 2);
    rc |= expect_int("failed reimport preserves chan", (int)state.trunk_chan_map[201], 860000000);
    rc |= expect_str("failed reimport keeps path", opts.chan_in_file, "b.csv");

    // The importer reports success for any file it can open, so a mispicked CSV
    // parses to an empty map. Adopting that would replace the live map with
    // zeros; the service has to refuse instead.
    g_chan_import_result = 0;
    g_chan_import_count = 0;
    rc |= expect_int("empty import refused", svc_import_channel_map(&opts, &state, "talkgroups.csv"), -1);
    rc |= expect_int("empty import preserves chan", (int)state.trunk_chan_map[201], 860000000);
    rc |= expect_int("empty import preserves lcn count", state.lcn_freq_count, 2);

    // Trunk scan owns per-target maps; a global runtime import would wipe them.
    opts.trunk_scan_enabled = 1;
    g_chan_import_count = 1;
    g_chan_import_chan[0] = 301;
    g_chan_import_freq[0] = 870000000L;
    rc |= expect_int("trunk-scan import refused", svc_import_channel_map(&opts, &state, "scan.csv"), -1);
    rc |= expect_int("trunk-scan import preserves chan", (int)state.trunk_chan_map[201], 860000000);
    opts.trunk_scan_enabled = 0;

    // Nor beside a trunk scan a config left for the next start (issue #671): the save would write both, which startup
    // refuses. Refused with the rule on the status line, before anything is read.
    g_next_start_why = "trunking.chan_csv cannot be combined with trunk_scan.enabled; use per-target chan_csv values";
    rc |= expect_int("next-start import refused", svc_import_channel_map(&opts, &state, "scan.csv"),
                     SVC_REFUSED_FOR_NEXT_START);
    rc |= expect_str("next-start check asked about the map", g_next_start_chan_csv, "scan.csv");
    rc |= expect_str("next-start refusal toast", state.ui_msg,
                     "Channel map not imported: trunking.chan_csv cannot be combined with trunk_scan.enabled");
    rc |= expect_int("next-start refusal preserves chan", (int)state.trunk_chan_map[201], 860000000);
    rc |= expect_str("next-start refusal keeps path", opts.chan_in_file, "b.csv");
    g_next_start_why = NULL;

    // dmr_lcn_trust is provenance for the map, not a separate table: a stale
    // "learned off the CC, unconfirmed" byte would refuse an off-CC tune to a
    // frequency the new CSV asserts. lcn_freq_roll indexes the replaced LCN list.
    state.dmr_lcn_trust[201] = 1;
    state.lcn_freq_roll = 1;
    // Session avoids and the scan hold index the rows being replaced, so they go too, an entry hold's mark included.
    state.lcn_scan_hold = 1;
    state.lcn_scan_entry_hold = 1;
    rc |= expect_int("adopt: seed avoid", dsd_state_trunk_lcn_avoid_set(&state, 0U, 1), 0);
    g_chan_import_count = 1;
    g_chan_import_chan[0] = 401;
    g_chan_import_freq[0] = 880000000L;
    g_chan_import_name[0] = "Repeater 1";
    rc |= expect_int("adopt ok", svc_import_channel_map(&opts, &state, "c.csv"), 0);
    rc |= expect_int("adopt clears stale lcn trust", (int)state.dmr_lcn_trust[201], 0);
    rc |= expect_int("adopt restarts the lcn roll", state.lcn_freq_roll, 0);
    rc |= expect_int("adopt releases the scan hold", state.lcn_scan_hold, 0);
    rc |= expect_int("adopt releases the entry mark", state.lcn_scan_entry_hold, 0);
    rc |= expect_int("adopt drops session avoids", (int)state.lcn_avoid_count, 0);
    rc |= expect_int("adopt releases the avoid store", (int)(state.trunk_lcn_avoid == NULL), 1);
    // A named file after a nameless one repopulates the store the nameless one released.
    rc |= expect_str("later named import repopulates", dsd_state_trunk_lcn_name_get(&state, 0U), "Repeater 1");
    g_chan_import_name[0] = NULL;

    // A refused adopt whose throwaway state carries names of its own: the live store keeps
    // the names it had, and the imported one is still released exactly once. The count of
    // frees is what ASan checks; a copy instead of a move would read back freed memory here.
    g_chan_import_count = 0;
    const dsd_scan_mode kept_mode = dsd_channel_mode_get(&state, 0U);
    g_chan_import_name_without_row = "Orphan";
    rc |= expect_int("named empty import refused", svc_import_channel_map(&opts, &state, "empty.csv"), -1);
    rc |= expect_str("refused adopt keeps the live names", dsd_state_trunk_lcn_name_get(&state, 0U), "Repeater 1");
    g_chan_import_name_without_row = NULL;
    rc |= expect_int("refused adopt keeps mode", dsd_channel_mode_get(&state, 0U), kept_mode);

    dsd_state_trunk_lcn_free(&state);
    return rc;
}

/*
 * Runtime key import has to arm the keyring the way -k/-K does: every consumer
 * of rkey_array gates on keyloader, so without this the rows load and nothing
 * ever uses them while the UI reports success.
 */
static int
test_key_import_arms_keyloader(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));

    g_key_import_result = -1;
    rc |= expect_int("dec key import failure rc", svc_import_keys_dec(&opts, &state, "keys.csv"), -1);
    rc |= expect_int("failed dec key import leaves keyloader off", state.keyloader, 0);

    g_key_import_result = 0;
    rc |= expect_int("dec key import ok", svc_import_keys_dec(&opts, &state, "keys.csv"), 0);
    rc |= expect_int("dec key import arms keyloader", state.keyloader, 1);

    state.keyloader = 0;
    rc |= expect_int("hex key import ok", svc_import_keys_hex(&opts, &state, "keys.hex"), 0);
    rc |= expect_int("hex key import arms keyloader", state.keyloader, 1);

    g_key_import_result = -1;
    return rc;
}

/*
 * Unloading. A frontend whose system can deselect a CSV needs a way to say
 * "none": every importer takes a path and rejects an empty one, so without
 * these the deselected file stays live for the rest of the session.
 */
static int
test_clear_services_unload_what_the_importers_loaded(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));

    g_chan_import_result = 0;
    g_chan_import_count = 2;
    g_chan_import_chan[0] = 101;
    g_chan_import_freq[0] = 851000000L;
    g_chan_import_chan[1] = 102;
    g_chan_import_freq[1] = 852000000L;
    g_chan_import_name[0] = "Dispatch";
    rc |= expect_int("clear: seed import ok", svc_import_channel_map(&opts, &state, "a.csv"), 0);
    g_chan_import_name[0] = NULL;
    rc |= expect_str("clear: seed import stores the name", dsd_state_trunk_lcn_name_get(&state, 0U), "Dispatch");
    state.dmr_lcn_trust[101] = 2;
    state.lcn_freq_roll = 1;
    state.lcn_scan_hold = 1;
    state.lcn_scan_entry_hold = 1;
    rc |= expect_int("clear: seed avoid", dsd_state_trunk_lcn_avoid_set(&state, 1U, 1), 0);
    dsd_nxdn_ca_apply(&state, (2U << 12) | 0x21U, 1U, 1U, 2U);
    dsd_nxdn_dfa_learn(&state, 150U, 100187500L);
    const unsigned int seq_before = state.trunk_chan_map_seq;

    rc |= expect_int("chan map clear ok", svc_clear_channel_map(&opts, &state), 0);
    rc |= expect_str("chan map clear forgets the path", opts.chan_in_file, "");
    rc |= expect_int("chan map clear releases modes", dsd_channel_modes_present(&state), 0);
    rc |= expect_int("chan map clear empties the map", (int)state.trunk_chan_map[101], 0);
    rc |= expect_int("chan map clear empties used count", (int)state.trunk_chan_map_used_count, 0);
    rc |= expect_int("chan map clear empties lcn list", state.lcn_freq_count, 0);
    rc |= expect_int("chan map clear restarts the lcn roll", state.lcn_freq_roll, 0);
    // The names belong to the rows that just went away, so they go with them.
    rc |= expect_int("chan map clear releases the name store", (int)(state.trunk_lcn_name == NULL), 1);
    rc |= expect_int("chan map clear releases the scan hold", state.lcn_scan_hold, 0);
    rc |= expect_int("chan map clear releases the entry mark", state.lcn_scan_entry_hold, 0);
    rc |= expect_int("chan map clear drops session avoids", (int)state.lcn_avoid_count, 0);
    rc |= expect_int("chan map clear releases the avoid store", (int)(state.trunk_lcn_avoid == NULL), 1);
    // Provenance goes with the map for the same reason it does on an adopt: a
    // surviving trust byte authorizes an off-CC tune to a frequency now gone.
    rc |= expect_int("chan map clear drops lcn trust", (int)state.dmr_lcn_trust[101], 0);
    rc |= expect_int("chan map clear empties the NXDN DFA record", (int)state.nxdn_dfa_learned.count, 0);
    rc |= expect_int("chan map clear advances the map seq", (int)(state.trunk_chan_map_seq != seq_before), 1);

    // Trunk scan owns per-target maps; emptying a global one is not this
    // frontend's call, exactly as on the import side.
    opts.trunk_scan_enabled = 1;
    rc |= expect_int("trunk-scan chan map clear refused", svc_clear_channel_map(&opts, &state), -1);
    opts.trunk_scan_enabled = 0;

    DSD_SNPRINTF(opts.group_in_file, sizeof opts.group_in_file, "%s", "groups.csv");
    // A clear that could not empty the list keeps the file it is saved to: the rows and their file go together.
    g_tg_policy_clear_result = -1;
    rc |= expect_int("group list clear failure", svc_clear_group_list(&opts, &state), -1);
    rc |= expect_str("failed group list clear keeps the path", opts.group_in_file, "groups.csv");
    g_tg_policy_clear_result = 0;
    const int clears_before = g_tg_policy_clear_calls;
    rc |= expect_int("group list clear ok", svc_clear_group_list(&opts, &state), 0);
    rc |= expect_str("group list clear forgets the path", opts.group_in_file, "");
    rc |= expect_int("group list clear empties the policy", g_tg_policy_clear_calls - clears_before, 1);

    g_key_import_result = 0;
    rc |= expect_int("clear: seed key import ok", svc_import_keys_dec(&opts, &state, "keys.csv"), 0);
    state.rkey_array[7] = 0x1234ULL;
    state.rkey_array_loaded[7] = 1U;
    state.dmr_tg_key_map_tg[0] = 123U;
    state.dmr_tg_key_map_kid[0] = 0x7B;
    state.dmr_tg_key_map_count = 1;
    state.dmr_tg_key_note_epoch[0] = 42U;
    state.dmr_tg_key_skip_epoch[0] = 43U;
    rc |= expect_int("keys clear ok", svc_clear_keys(&opts, &state), 0);
    rc |= expect_str("keys clear forgets the path", opts.key_in_file, "");
    rc |= expect_int("keys clear empties the keyring", (int)state.rkey_array[7], 0);
    rc |= expect_int("keys clear marks the slot unloaded", (int)state.rkey_array_loaded[7], 0);
    // Disarmed, or every consumer keeps treating the zeroed array as loaded keys.
    rc |= expect_int("keys clear disarms the keyloader", state.keyloader, 0);
    // The TG->key ID override map indexes into the keyring, so it goes with it.
    rc |= expect_int("keys clear empties the tg key map", state.dmr_tg_key_map_count, 0);
    rc |= expect_int("keys clear drops the tg key notice latch", (int)state.dmr_tg_key_note_epoch[0], 0);
    rc |= expect_int("keys clear drops the tg key skip latch", (int)state.dmr_tg_key_skip_epoch[0], 0);

    // A call that keyed from a talkgroup's key of the cleared keyring: the operator's own key (none) is the working key
    // again, and slot 1's row shows no copy of the cleared key. The talkgroup it keyed from stays.
    rc |= expect_int("clear: seed key import ok again", svc_import_keys_dec(&opts, &state, "keys.csv"), 0);
    state.K = state.K1 = state.H = 0x33ULL;
    state.basic_key_present = 1U;
    state.hytera_key_segments = 1U;
    const unsigned long long int tg_key[6] = {0x33ULL, 0x33ULL, 0ULL, 0ULL, 0ULL, 0x33ULL};
    DSD_MEMCPY(state.dmr_tg_autoload.installed, tg_key, sizeof tg_key);
    DSD_MEMSET(state.dmr_tg_autoload.baseline, 0, sizeof state.dmr_tg_autoload.baseline);
    state.dmr_tg_autoload.installed_flags[0] = state.dmr_tg_autoload.installed_flags[1] = 1U;
    state.dmr_tg_autoload.baseline_flags[0] = state.dmr_tg_autoload.baseline_flags[1] = 0U;
    state.dmr_tg_autoload.active = 1U;
    DSD_MEMCPY(state.dmr_tg_autoload.slot_key[0], tg_key, sizeof tg_key);
    state.dmr_tg_autoload.slot_key_flags[0][0] = state.dmr_tg_autoload.slot_key_flags[0][1] = 1U;
    state.dmr_tg_autoload.slot_tg[0] = 123U;
    rc |= expect_int("keys clear with a talkgroup key loaded ok", svc_clear_keys(&opts, &state), 0);
    rc |= expect_int("keys clear puts the operator's key back", (int)(state.K | state.K1 | state.H), 0);
    rc |= expect_int("keys clear ends the autoload", (int)state.dmr_tg_autoload.active, 0);
    rc |= expect_int("keys clear wipes the autoload's installed copy", (int)state.dmr_tg_autoload.installed[0], 0);
    rc |= expect_int("keys clear wipes slot 1's key copy",
                     (int)(state.dmr_tg_autoload.slot_key[0][0] | state.dmr_tg_autoload.slot_key[0][1]
                           | state.dmr_tg_autoload.slot_key_flags[0][0] | state.dmr_tg_autoload.slot_key_flags[0][1]),
                     0);
    rc |= expect_int("keys clear keeps slot 1's talkgroup", (int)state.dmr_tg_autoload.slot_tg[0], 123);

    g_chan_import_result = -1;
    g_key_import_result = -1;
    return rc;
}

/*
 * Adopt moves the per-row key store with the map; a keyless reimport drops it.
 * Clearing the map leaves -Y, so it restores the globals the parked row set
 * shadowed first.
 */
static int
test_channel_map_keys_adopt_and_clear(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));

    g_chan_import_result = 0;
    g_chan_import_count = 1;
    g_chan_import_chan[0] = 101;
    g_chan_import_freq[0] = 851000000L;
    g_chan_import_name[0] = NULL;
    g_chan_import_has_key[0] = 1;
    g_chan_import_key[0] = 0xBEEFULL;
    rc |= expect_int("keyed map import ok", svc_import_channel_map(&opts, &state, "a.csv"), 0);
    rc |= expect_int("adopt keeps the row key set", (int)(dsd_state_trunk_lcn_keys_get(&state, 0U) != NULL), 1);
    rc |= expect_int("adopt reports a keyed store", dsd_state_trunk_lcn_keys_present(&state), 1);

    g_chan_import_has_key[0] = 0;
    rc |= expect_int("keyless reimport ok", svc_import_channel_map(&opts, &state, "b.csv"), 0);
    rc |= expect_int("keyless reimport drops the key store", (int)(state.trunk_lcn_keys == NULL), 1);
    rc |= expect_int("keyless reimport reads back empty", (int)(dsd_state_trunk_lcn_keys_get(&state, 0U) == NULL), 1);

    // Park on a keyed row, then clear: the live keyring must show the globals again.
    g_chan_import_has_key[0] = 1;
    rc |= expect_int("keyed map reimport ok", svc_import_channel_map(&opts, &state, "c.csv"), 0);
    state.keyloader = 0;
    state.K = 0xBEEFULL;
    state.rkey_array[3] = 111ULL;
    state.rkey_array_loaded[3] = 1U;
    rc |= expect_int("parking on the keyed row installs it",
                     dsd_scan_keys_enter(&state, dsd_state_trunk_lcn_keys_get(&state, 0U)), 1);
    rc |= expect_ull("parked row key live", state.rkey_array[9], 0xBEEFULL);
    rc |= expect_int("clear ok", svc_clear_channel_map(&opts, &state), 0);
    rc |= expect_int("clear leaves the swap", (int)state.scan_keys_active_set, 0);
    rc |= expect_int("clear restores keyloader", state.keyloader, 0);
    rc |= expect_ull("clear restores scalar K", state.K, 0xBEEFULL);
    rc |= expect_ull("clear restores the global slot", state.rkey_array[3], 111ULL);
    rc |= expect_ull("clear drops the row slot", state.rkey_array[9], 0ULL);
    rc |= expect_int("clear releases the key store", (int)(state.trunk_lcn_keys == NULL), 1);

    g_chan_import_result = -1;
    g_chan_import_has_key[0] = 0;
    g_chan_import_key[0] = 0ULL;
    dsd_state_trunk_lcn_free(&state);
    return rc;
}

static int
test_p25_bandplan_import_and_export_services(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));

    // Refusals that never reach the importer: no path, and a trunk-scan run,
    // whose band plans come per target (p25_bandplan_csv).
    g_bandplan_validate_calls = 0;
    g_bandplan_import_calls = 0;
    g_bandplan_resolve_calls = 0;
    rc |= expect_int("bandplan import null path", svc_import_p25_bandplan(&opts, &state, NULL), -1);
    rc |= expect_int("bandplan import empty path", svc_import_p25_bandplan(&opts, &state, ""), -1);
    opts.trunk_scan_enabled = 1;
    g_bandplan_validate_accepted = 1U;
    g_bandplan_import_result = 0;
    rc |=
        expect_int("bandplan import refused under trunk scan", svc_import_p25_bandplan(&opts, &state, "plan.csv"), -1);
    rc |= expect_int("trunk scan refusal skips the dry run", g_bandplan_validate_calls, 0);
    rc |= expect_int("trunk scan refusal skips the importer", g_bandplan_import_calls, 0);
    rc |= expect_str("trunk scan refusal records no path", opts.p25_bandplan_in_file, "");
    opts.trunk_scan_enabled = 0;
    // And beside a trunk scan a config left for the next start (issue #671).
    g_next_start_why = "trunking.p25_bandplan_csv cannot be combined with trunk_scan.enabled; use per-target "
                       "p25_bandplan_csv values";
    rc |= expect_int("bandplan import refused for the next start", svc_import_p25_bandplan(&opts, &state, "plan.csv"),
                     SVC_REFUSED_FOR_NEXT_START);
    rc |= expect_str("next-start check asked about the plan", g_next_start_plan_csv, "plan.csv");
    rc |=
        expect_str("next-start plan refusal toast", state.ui_msg,
                   "P25 band plan not imported: trunking.p25_bandplan_csv cannot be combined with trunk_scan.enabled");
    rc |= expect_int("next-start refusal skips the dry run", g_bandplan_validate_calls, 0);
    rc |= expect_str("next-start refusal records no path", opts.p25_bandplan_in_file, "");
    g_next_start_why = NULL;

    // Dry run gate: a file that opens but yields no usable row must not touch the live plan.
    g_bandplan_validate_accepted = 0U;
    g_bandplan_validate_result = 0;
    rc |= expect_int("bandplan import empty dry run refused", svc_import_p25_bandplan(&opts, &state, "empty.csv"), -1);
    rc |= expect_int("empty dry run consulted the validator", g_bandplan_validate_calls, 1);
    rc |= expect_int("empty dry run skips the importer", g_bandplan_import_calls, 0);
    rc |= expect_str("empty dry run records no path", opts.p25_bandplan_in_file, "");
    g_bandplan_validate_result = -1;
    g_bandplan_validate_accepted = 3U;
    rc |= expect_int("bandplan import unreadable file refused", svc_import_p25_bandplan(&opts, &state, "gone.csv"), -1);
    rc |= expect_int("unreadable file skips the importer", g_bandplan_import_calls, 0);
    g_bandplan_validate_result = 0;

    // Importer failure: no path recorded, no announcement pass.
    g_bandplan_import_result = -1;
    rc |= expect_int("bandplan import importer failure", svc_import_p25_bandplan(&opts, &state, "bad.csv"), -1);
    rc |= expect_int("importer failure reached the importer", g_bandplan_import_calls, 1);
    rc |= expect_str("importer failure handed the path through", g_bandplan_import_path, "bad.csv");
    rc |= expect_str("importer failure records no path", opts.p25_bandplan_in_file, "");
    rc |= expect_int("importer failure skips announcement resolve", g_bandplan_resolve_calls, 0);

    // Success: imported into the live state, path recorded, pending announcements re-resolved.
    g_bandplan_import_result = 0;
    opts.next_start.pending = DSD_NEXT_START_BAND_PLAN; // a plan a config left waiting: the import sets one now
    rc |= expect_int("bandplan import ok", svc_import_p25_bandplan(&opts, &state, "plan.csv"), 0);
    rc |= expect_int("bandplan import drops a waiting plan", (int)opts.next_start.pending, 0);
    rc |= expect_int("bandplan import loaded the live state", state.p25_bandplan_row_count, 1);
    rc |= expect_str("bandplan import path recorded", opts.p25_bandplan_in_file, "plan.csv");
    rc |= expect_int("bandplan import resolves pending announcements", g_bandplan_resolve_calls, 1);

    // Export: an empty path is refused before the engine; otherwise the engine's row count comes back.
    g_bandplan_export_calls = 0;
    rc |= expect_int("bandplan export null path", svc_export_p25_bandplan(&opts, &state, NULL), -1);
    rc |= expect_int("bandplan export empty path", svc_export_p25_bandplan(&opts, &state, ""), -1);
    rc |= expect_int("empty export path skips the engine", g_bandplan_export_calls, 0);
    g_bandplan_export_result = -1;
    rc |= expect_int("bandplan export nothing to write", svc_export_p25_bandplan(&opts, &state, "out.csv"), -1);
    g_bandplan_export_result = 4;
    rc |= expect_int("bandplan export row count", svc_export_p25_bandplan(&opts, &state, "out.csv"), 4);
    rc |= expect_str("bandplan export path handed through", g_bandplan_export_path, "out.csv");
    rc |= expect_int("bandplan export reached the engine", g_bandplan_export_calls, 2);

    g_bandplan_import_result = -1;
    g_bandplan_export_result = -1;
    g_bandplan_validate_accepted = 0U;
    return rc;
}

static int
test_source_alias_services(void) {
    int rc = 0;
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return 1;
    }
    DSD_SNPRINTF(opts->src_in_file, sizeof opts->src_in_file, "%s", "first.csv");
    rc |= expect_int("source null path", svc_import_src_list(opts, state, NULL), -1);
    rc |= expect_int("source empty path", svc_import_src_list(opts, state, ""), -1);
    rc |= expect_int("source empty skips load", g_src_load_calls, 0);
    g_src_load_result = -1;
    rc |= expect_int("source load failure", svc_import_src_list(opts, state, "missing.csv"), -1);
    rc |= expect_int("source failure skips install", g_src_install_calls, 0);
    rc |= expect_str("source failure preserves path", opts->src_in_file, "first.csv");
    g_src_load_result = 0;
    g_src_count = 0;
    rc |= expect_int("source zero rows accepted", svc_import_src_list(opts, state, "empty.csv"), 0);
    rc |= expect_int("source empty adopted", g_src_free_calls, 0);
    rc |= expect_int("source empty installed", g_src_install_calls, 1);
    rc |= expect_str("source empty updates path", opts->src_in_file, "empty.csv");
    g_src_count = 2;
    opts->trunk_scan_enabled = 1;
    rc |= expect_int("source allowed under trunk scan", svc_import_src_list(opts, state, "good.csv"), 0);
    rc |= expect_int("source loads once per request", g_src_load_calls, 3);
    rc |= expect_int("source installed per success", g_src_install_calls, 2);
    rc |= expect_int("source adopts same candidate", g_src_installed == &g_src_candidate, 1);
    rc |= expect_int("source adopted candidate not freed", g_src_free_calls, 0);
    rc |= expect_str("source success path", opts->src_in_file, "good.csv");
    rc |= expect_int("source clear", svc_clear_src_list(opts, state), 0);
    rc |= expect_int("source clear calls core", g_src_clear_calls, 1);
    rc |= expect_str("source clear path", opts->src_in_file, "");
    free(state);
    free(opts);
    return rc;
}

/*
 * Issue #525: the NFM width services. A width is 0 (the default) or 8000..25000 Hz; while the -fA preset uses it, an
 * explicit width is held to the DSP rate it would run at (the running front end's own check, or an RTL input's DSP
 * bandwidth with no stream), and an accepted one reaches a running front end unless CQPSK holds it off the monitor.
 * Rate refusals name the width, the rate, the limit and the fix. RTL_SET_BW's service refuses a bandwidth that explicit
 * width cannot run at, naming both and the fix.
 */
/*
 * Issue #1027: with the IF audio input selected and stopped, a width is held to the band its IF carries at the rate it
 * is planned to, the raw configured width passed as it is: the default (0) too, which no other check holds. A 9 kHz IF
 * carries 15 kHz at the sound card's 48 kHz; a 48 kHz DSP bandwidth plans a 48 kHz rate. A running stream answers for
 * itself, and another input is never asked.
 */
static int
test_stopped_if_audio_band_check(void) {
    static void* fake_ctx[2];
    /* Heap fixtures for this case alone (dsd_opts and dsd_state live on the heap), zeroed. */
    dsd_opts* opts = (dsd_opts*)calloc(1U, sizeof *opts);
    dsd_state* state = (dsd_state*)calloc(1U, sizeof *state);
    if (!opts || !state) {
        free(state);
        free(opts);
        return 1;
    }
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "ifaudio:851375000:Receiver");
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->rtl_dsp_bw_khz = 48;
    opts->real_if.if_hz = 9000U;
    opts->analog_only = 1;
    char why[128];
    g_fits_band_calls = 0;
    g_fits_band_result = 0;
    int rc = expect_int("stopped IF default refused",
                        svc_check_analog_bandwidth(opts, state, DSD_ANALOG_DEMOD_FM, 0, why, sizeof why), -1);
    rc |= expect_int("stopped IF default: the band check's arguments",
                     g_fits_band_calls == 1 && g_fits_band_kind == DSD_ANALOG_DEMOD_FM && g_fits_band_width_hz == 0
                         && g_fits_band_rate_hz == 48000 && g_fits_band_band_hz == 15000 && g_fits_band_live == 1,
                     1);
    rc |= expect_int("stopped IF default: its reason, cut before the advice",
                     strstr(why, "15 kHz of channel") != NULL && strchr(why, ';') == NULL, 1);
    g_fits_band_result = 1;
    rc |= expect_int("stopped IF am 12 kHz fits",
                     svc_check_analog_bandwidth(opts, state, DSD_ANALOG_DEMOD_AM, 12000, why, sizeof why), 0);
    rc |= expect_int("stopped IF am 12 kHz: asked as AM at its width",
                     g_fits_band_calls == 2 && g_fits_band_kind == DSD_ANALOG_DEMOD_AM && g_fits_band_width_hz == 12000,
                     1);
    /* Running, the stream answers (rtl_stream_check_analog_profile()); an RTL-SDR is never asked. */
    state->rtl_ctx = (RtlSdrContext*)fake_ctx;
    (void)svc_check_analog_bandwidth(opts, state, DSD_ANALOG_DEMOD_FM, 0, why, sizeof why);
    state->rtl_ctx = NULL;
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "rtl:0:851.375M:0:0:48");
    (void)svc_check_analog_bandwidth(opts, state, DSD_ANALOG_DEMOD_FM, 0, why, sizeof why);
    rc |= expect_int("stopped IF: running stream and RTL-SDR not asked", g_fits_band_calls, 2);
    free(state);
    free(opts);
    return rc;
}

static int
test_nfm_bandwidth_services(void) {
    static dsd_opts opts;
    static dsd_state state;
    static void* fake_ctx[2];
    int rc = 0;
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    DSD_SNPRINTF(opts.audio_in_dev, sizeof opts.audio_in_dev, "%s", "rtl:0:851.375M:0:0:16");
    opts.audio_in_type = AUDIO_IN_RTL;
    opts.rtl_dsp_bw_khz = 16;
    opts.analog_only = 1;
    char why[128];

    /* No stream: the RTL DSP bandwidth is the rate. 12.5 kHz fits 16 kHz, 16 kHz does not. */
    rc |= expect_int("nfm svc 12500 fits 16 kHz",
                     svc_set_analog_bandwidth(&opts, &state, DSD_ANALOG_DEMOD_FM, 12500, 0, why, sizeof why), 0);
    rc |= expect_int("nfm svc 12500 stored", opts.analog_nfm_bandwidth_hz, 12500);
    rc |= expect_int("nfm svc 16000 refused at 16 kHz",
                     svc_set_analog_bandwidth(&opts, &state, DSD_ANALOG_DEMOD_FM, 16000, 0, why, sizeof why), -1);
    rc |= expect_int("nfm svc 16000 not stored", opts.analog_nfm_bandwidth_hz, 12500);
    rc |= expect_int(
        "nfm svc 16000 reason",
        strcmp(why, "NFM 16 kHz does not fit the 16 kHz DSP rate (max 13.2 kHz); use a 24, 48 or 72 kHz DSP bandwidth")
            == 0,
        1);
    rc |= expect_int("nfm svc out of range",
                     svc_check_analog_bandwidth(&opts, &state, DSD_ANALOG_DEMOD_FM, 7999, why, sizeof why), -1);
    rc |= expect_int("nfm svc range reason", strcmp(why, "NFM bandwidth 7.999 kHz is outside 8 kHz to 25 kHz") == 0, 1);
    rc |= expect_int("nfm svc default never refused",
                     svc_check_analog_bandwidth(&opts, &state, DSD_ANALOG_DEMOD_FM, 0, why, sizeof why), 0);

    /* PCM input, here TCP audio a live switch put the RTL-SDR session on, keeping its device string: no channel filter
       runs there, so no DSP rate holds the width, which is stored for a switch back to a radio input. */
    opts.audio_in_type = AUDIO_IN_TCP;
    rc |= expect_int("nfm svc pcm 16000 not held to the old rate",
                     svc_set_analog_bandwidth(&opts, &state, DSD_ANALOG_DEMOD_FM, 16000, 0, why, sizeof why), 0);
    rc |= expect_int("nfm svc pcm 16000 stored", opts.analog_nfm_bandwidth_hz, 16000);
    rc |= expect_int("nfm svc pcm range still checked",
                     svc_check_analog_bandwidth(&opts, &state, DSD_ANALOG_DEMOD_FM, 7999, why, sizeof why), -1);
    opts.analog_nfm_bandwidth_hz = 12500;
    opts.audio_in_type = AUDIO_IN_RTL;

    /* A reopen at another DSP bandwidth is checked against that bandwidth alone. */
    rc |= expect_int("nfm svc 25 kHz at a 48 kHz reopen",
                     svc_check_analog_bandwidth_for_rtl_bw(DSD_ANALOG_DEMOD_FM, 25000, 48, why, sizeof why), 0);
    rc |= expect_int("nfm svc 25 kHz at a 24 kHz reopen",
                     svc_check_analog_bandwidth_for_rtl_bw(DSD_ANALOG_DEMOD_FM, 25000, 24, why, sizeof why), -1);
    rc |= expect_int(
        "nfm svc 24 kHz reopen reason",
        strcmp(why, "NFM 25 kHz does not fit the 24 kHz DSP rate (max 20.4 kHz); use a 48 or 72 kHz DSP bandwidth")
            == 0,
        1);
    rc |= expect_int("nfm svc default at any reopen",
                     svc_check_analog_bandwidth_for_rtl_bw(DSD_ANALOG_DEMOD_FM, 0, 4, why, sizeof why), 0);
    rc |= expect_int("nfm svc reopen range",
                     svc_check_analog_bandwidth_for_rtl_bw(DSD_ANALOG_DEMOD_FM, 30000, 48, why, sizeof why), -1);
    /* A bandwidth above every selectable one that no width fits is refused as the setting it is, never as a rate built
       from it, and one too large for a rate in Hz saturates rather than overflowing into a negative rate. (A config
       apply hands over the bandwidth it runs at, so it never reaches these.) */
    rc |= expect_int("nfm svc rtl_bw_khz 200",
                     svc_check_analog_bandwidth_for_rtl_bw(DSD_ANALOG_DEMOD_FM, 20000, 200, why, sizeof why), -1);
    rc |= expect_str("nfm svc rtl_bw_khz 200 reason", why,
                     "rtl_bw_khz 200 is not a DSP bandwidth; use a 24, 48 or 72 kHz DSP bandwidth");
    rc |= expect_int("nfm svc rtl_bw_khz 3000000",
                     svc_check_analog_bandwidth_for_rtl_bw(DSD_ANALOG_DEMOD_FM, 20000, 3000000, why, sizeof why), -1);
    rc |= expect_str("nfm svc rtl_bw_khz 3000000 reason", why,
                     "rtl_bw_khz 3000000 is not a DSP bandwidth; use a 24, 48 or 72 kHz DSP bandwidth");

    /* A running stream answers for itself, and an accepted width is published to it once stored. */
    opts.audio_in_type = AUDIO_IN_RTL;
    state.rtl_ctx = (RtlSdrContext*)fake_ctx;
    g_analog_check_calls = g_nfm_publish_calls = 0;
    rc |= expect_int("nfm svc live 8000",
                     svc_set_analog_bandwidth(&opts, &state, DSD_ANALOG_DEMOD_FM, 8000, 0, why, sizeof why), 0);
    rc |= expect_int("nfm svc live asks the front end", g_analog_check_calls, 1);
    rc |= expect_int("nfm svc live publish", g_nfm_publish_calls == 1 && g_nfm_publish_width_hz == 8000, 1);
    g_analog_check_result = -1;
    rc |= expect_int("nfm svc live refusal",
                     svc_set_analog_bandwidth(&opts, &state, DSD_ANALOG_DEMOD_FM, 12500, 0, why, sizeof why), -1);
    rc |= expect_int("nfm svc live refusal keeps the width", opts.analog_nfm_bandwidth_hz, 8000);
    rc |= expect_int("nfm svc live refusal publishes nothing", g_nfm_publish_calls, 1);
    /* The front end refused a width its RTL DSP bandwidth (16 kHz) can filter: something else refused it. */
    rc |= expect_int("nfm svc live other refusal", strcmp(why, "the RTL front end refused NFM 12.5 kHz (see log)") == 0,
                     1);

    /* On an I/Q replay the RTL DSP bandwidth is not the rate: the refusal names the demod rate the stream publishes and
       the width's limit there; its rate plan follows the DSP bandwidth as an RTL-SDR's does (issue #701), so it names
       the bandwidths that fit. A SoapySDR or Airspy device runs at its DSP bandwidth (issue #806: its capture rate is
       stepped to it), so its refusal is an RTL-SDR's, at that bandwidth. Before #806 a device's rate was its capture
       rate decimated toward the bandwidth, and its fix "raise the DSP bandwidth or narrow the NFM width". */
    const struct {
        const char* dev;
        int bw_follows_rate;
        const char* at_24k;
        const char* at_8k;
    } forced_rate_devs[] = {
        {"soapy:driver=rtlsdr", 1,
         "NFM 25 kHz does not fit the 24 kHz DSP rate (max 20.4 kHz); use a 48 or 72 kHz DSP bandwidth",
         "NFM 8 kHz does not fit the 8 kHz DSP rate (max 6 kHz); use a 12, 16, 24, 48 or 72 kHz DSP bandwidth"},
        {"airspy", 1, "NFM 25 kHz does not fit the 24 kHz DSP rate (max 20.4 kHz); use a 48 or 72 kHz DSP bandwidth",
         "NFM 8 kHz does not fit the 8 kHz DSP rate (max 6 kHz); use a 12, 16, 24, 48 or 72 kHz DSP bandwidth"},
        {"iqreplay:capture.cu8", 0,
         "NFM 25 kHz does not fit the 24 kHz DSP rate (max 20.4 kHz); use a 48 or 72 kHz DSP bandwidth",
         "NFM 8 kHz does not fit the 8 kHz DSP rate (max 6 kHz); use a 12, 16, 24, 48 or 72 kHz DSP bandwidth"},
    };

    for (size_t i = 0; i < sizeof forced_rate_devs / sizeof forced_rate_devs[0]; i++) {
        DSD_SNPRINTF(opts.audio_in_dev, sizeof opts.audio_in_dev, "%s", forced_rate_devs[i].dev);
        const int follows = forced_rate_devs[i].bw_follows_rate;
        g_demod_rate_hz = 24000;
        opts.rtl_dsp_bw_khz = follows ? 24 : 16;
        rc |= expect_int("nfm svc forced rate refusal",
                         svc_set_analog_bandwidth(&opts, &state, DSD_ANALOG_DEMOD_FM, 25000, 0, why, sizeof why), -1);
        rc |= expect_str("nfm svc forced rate reason", why, forced_rate_devs[i].at_24k);
        g_demod_rate_hz = 8000;
        opts.rtl_dsp_bw_khz = follows ? 8 : 16;
        rc |= expect_int("nfm svc no width fits",
                         svc_set_analog_bandwidth(&opts, &state, DSD_ANALOG_DEMOD_FM, 8000, 0, why, sizeof why), -1);
        rc |= expect_str("nfm svc no width fits reason", why, forced_rate_devs[i].at_8k);
        /* At a rate that filters it, the refusal is not the rate's. */
        g_demod_rate_hz = follows ? 48000 : 78125;
        opts.rtl_dsp_bw_khz = follows ? 48 : 16;
        rc |= expect_int("nfm svc forced rate other refusal",
                         svc_set_analog_bandwidth(&opts, &state, DSD_ANALOG_DEMOD_FM, 25000, 0, why, sizeof why), -1);
        rc |= expect_int("nfm svc forced rate other reason",
                         strcmp(why, "the RTL front end refused NFM 25 kHz (see log)") == 0, 1);
    }
    opts.rtl_dsp_bw_khz = 16;
    g_demod_rate_hz = 0;
    DSD_SNPRINTF(opts.audio_in_dev, sizeof opts.audio_in_dev, "%s", "rtl:0:851.375M:0:0:16");
    g_analog_check_result = 0;
    rc |= expect_int("nfm svc live 12500",
                     svc_set_analog_bandwidth(&opts, &state, DSD_ANALOG_DEMOD_FM, 12500, 0, why, sizeof why), 0);
    rc |= expect_int("nfm svc live 12500 published", g_nfm_publish_calls == 2 && g_nfm_publish_width_hz == 12500, 1);

    /* The front end took the check but refused the request itself (a retune moved its rate in between): refused
       here too, with the previous width put back, never reported as applied. */
    g_nfm_publish_result = -1;
    rc |= expect_int("nfm svc request refused",
                     svc_set_analog_bandwidth(&opts, &state, DSD_ANALOG_DEMOD_FM, 16000, 0, why, sizeof why), -1);
    rc |= expect_int("nfm svc request refused keeps the width", opts.analog_nfm_bandwidth_hz, 12500);
    rc |=
        expect_str("nfm svc request refused reason", why,
                   "NFM 16 kHz does not fit the 16 kHz DSP rate (max 13.2 kHz); use a 24, 48 or 72 kHz DSP bandwidth");
    g_nfm_publish_result = 0;

    /* RTL_SET_BW: 12.5 kHz needs at least a 16 kHz DSP bandwidth. */
    opts.audio_in_type = 0;
    state.rtl_ctx = NULL;
    rc |= expect_int("bw 12 refused for 12.5 kHz", svc_rtl_set_bandwidth(&opts, &state, 12, why, sizeof why), -1);
    rc |= expect_int("bw 12 not stored", opts.rtl_dsp_bw_khz, 16);
    rc |= expect_int(
        "bw 12 reason",
        strcmp(why, "DSP BW 12 kHz cannot filter NFM 12.5 kHz (max 9.6 kHz); narrow the NFM width first") == 0, 1);
    rc |= expect_int("bw 24 fits 12.5 kHz", svc_rtl_set_bandwidth(&opts, &state, 24, why, sizeof why), 0);
    rc |= expect_int("bw 24 stored", opts.rtl_dsp_bw_khz, 24);
    /* A bandwidth that filters no NFM width at all (4, 6 or 8 kHz): narrowing cannot help, even from the narrowest
       width; leaving the width unset, whose default runs at any rate, can. */
    opts.analog_nfm_bandwidth_hz = 8000;

    const struct {
        int khz;
        const char* why;
    } none_fits[] = {
        {4, "DSP BW 4 kHz cannot filter NFM 8 kHz (max 2.4 kHz); leave the NFM width unset first"},
        {6, "DSP BW 6 kHz cannot filter NFM 8 kHz (max 4.2 kHz); leave the NFM width unset first"},
        {8, "DSP BW 8 kHz cannot filter NFM 8 kHz (max 6 kHz); leave the NFM width unset first"},
    };

    for (size_t i = 0; i < sizeof none_fits / sizeof none_fits[0]; i++) {
        rc |= expect_int("bw none fits refused",
                         svc_rtl_set_bandwidth(&opts, &state, none_fits[i].khz, why, sizeof why), -1);
        rc |= expect_str("bw none fits reason", why, none_fits[i].why);
    }
    rc |= expect_int("bw none fits: bandwidth kept", opts.rtl_dsp_bw_khz, 24);
    opts.analog_only = 0;
    rc |= expect_int("digital: bw 4 stored", svc_rtl_set_bandwidth(&opts, &state, 4, why, sizeof why), 0);
    opts.analog_nfm_bandwidth_hz = 0;
    return rc;
}

/*
 * Issue #524: the AM width goes through the same services as the NFM one. AM always runs its channel filter, so its
 * unset default (6 kHz) is held to the rate like an explicit width, where the unset NFM default is never refused: with
 * no stream an RTL-SDR input's DSP bandwidth is that rate, and a reopen at another bandwidth is held to that one. An
 * accepted width is stored as AM's and published for the AM kind; a running stream is asked about the AM profile.
 */
static int
test_am_bandwidth_services(void) {
    static dsd_opts opts;
    static dsd_state state;
    static void* fake_ctx[2];
    int rc = 0;
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    DSD_SNPRINTF(opts.audio_in_dev, sizeof opts.audio_in_dev, "%s", "rtl:0:118.1M:22:0:6");
    opts.audio_in_type = AUDIO_IN_RTL;
    opts.rtl_dsp_bw_khz = 6;
    opts.analog_only = 1;
    opts.analog_demod = DSD_ANALOG_DEMOD_AM;
    char why[128];

    rc |= expect_int("am svc default refused at 6 kHz",
                     svc_check_analog_bandwidth(&opts, &state, DSD_ANALOG_DEMOD_AM, 0, why, sizeof why), -1);
    rc |= expect_str("am svc default reason", why,
                     "AM 6 kHz does not fit the 6 kHz DSP rate (max 4.2 kHz); use an 8, 12, 16, 24, 48 or 72 kHz DSP "
                     "bandwidth");
    rc |= expect_int("nfm default still passes at 6 kHz",
                     svc_check_analog_bandwidth(&opts, &state, DSD_ANALOG_DEMOD_FM, 0, why, sizeof why), 0);
    rc |= expect_int("am svc 5 kHz refused at 6 kHz",
                     svc_set_analog_bandwidth(&opts, &state, DSD_ANALOG_DEMOD_AM, 5000, 0, why, sizeof why), -1);
    rc |= expect_int("am svc refused width not stored", opts.analog_am_bandwidth_hz, 0);
    rc |= expect_int("am svc range",
                     svc_check_analog_bandwidth(&opts, &state, DSD_ANALOG_DEMOD_AM, 25000, why, sizeof why), -1);
    rc |= expect_str("am svc range reason", why, "AM bandwidth 25 kHz is outside 5 kHz to 20 kHz");

    DSD_SNPRINTF(opts.audio_in_dev, sizeof opts.audio_in_dev, "%s", "rtl:0:118.1M:22:0:16");
    opts.rtl_dsp_bw_khz = 16;
    g_nfm_publish_calls = 0;
    rc |= expect_int("am svc 10 kHz at 16 kHz",
                     svc_set_analog_bandwidth(&opts, &state, DSD_ANALOG_DEMOD_AM, 10000, 0, why, sizeof why), 0);
    rc |= expect_int("am svc stored as AM's", opts.analog_am_bandwidth_hz == 10000 && opts.analog_nfm_bandwidth_hz == 0,
                     1);
    rc |= expect_int(
        "am svc published for AM",
        g_nfm_publish_calls == 1 && g_width_publish_kind == DSD_ANALOG_DEMOD_AM && g_nfm_publish_width_hz == 10000, 1);
    rc |= expect_int("am svc 20 kHz refused at 16 kHz",
                     svc_set_analog_bandwidth(&opts, &state, DSD_ANALOG_DEMOD_AM, 20000, 0, why, sizeof why), -1);
    rc |= expect_str("am svc 20 kHz reason", why,
                     "AM 20 kHz does not fit the 16 kHz DSP rate (max 13.2 kHz); use a 24, 48 or 72 kHz DSP bandwidth");

    /* A running stream answers for the AM profile itself. */
    opts.audio_in_type = AUDIO_IN_RTL;
    state.rtl_ctx = (RtlSdrContext*)fake_ctx;
    g_analog_check_calls = 0;
    rc |= expect_int("am svc live default",
                     svc_set_analog_bandwidth(&opts, &state, DSD_ANALOG_DEMOD_AM, 0, 0, why, sizeof why), 0);
    rc |= expect_int(
        "am svc live asks about AM at its default",
        g_analog_check_calls == 1 && g_analog_check_kind == DSD_ANALOG_DEMOD_AM && g_analog_check_width_hz == 0, 1);
    opts.audio_in_type = 0;
    state.rtl_ctx = NULL;

    /* Under Analog (FM) the AM width is only configuration: stored, and held to no rate. */
    opts.analog_demod = DSD_ANALOG_DEMOD_FM;
    rc |= expect_int("am svc under nfm stored unchecked",
                     svc_set_analog_bandwidth(&opts, &state, DSD_ANALOG_DEMOD_AM, 20000, 0, why, sizeof why), 0);
    rc |= expect_int("am svc under nfm width", opts.analog_am_bandwidth_hz, 20000);

    /* A reopen at another DSP bandwidth holds the AM default too. */
    rc |= expect_int("am svc default at a 6 kHz reopen",
                     svc_check_analog_bandwidth_for_rtl_bw(DSD_ANALOG_DEMOD_AM, 0, 6, why, sizeof why), -1);
    rc |= expect_int("am svc default at an 8 kHz reopen",
                     svc_check_analog_bandwidth_for_rtl_bw(DSD_ANALOG_DEMOD_AM, 0, 8, why, sizeof why), 0);

    opts.analog_only = 0;
    opts.analog_am_bandwidth_hz = 0;
    return rc;
}

#ifdef USE_RADIO
/*
 * Issue #578: the reason a scan leave's return to the monitor was refused names the width and the rate the stream
 * publishes, which a row's retune can have moved off the one the DSP bandwidth gives, then what the monitor runs: the
 * width it kept, the kind's default, or, when the rate refuses that default too, word of it (nothing more when the
 * default was what the leave asked for). Without a rate that explains it, the log does.
 */
static int
test_describe_monitor_return_refusal(void) {
    static dsd_opts opts;
    char why[128];
    int rc = 0;
    DSD_MEMSET(&opts, 0, sizeof opts);
    opts.audio_in_type = AUDIO_IN_RTL;
    opts.rtl_dsp_bw_khz = 48;
    DSD_SNPRINTF(opts.audio_in_dev, sizeof opts.audio_in_dev, "%s", "rtl:0:851.375M:0:0:48");
    g_demod_rate_hz = 16000;
    svc_describe_monitor_return_refusal(&opts, DSD_ANALOG_DEMOD_FM, 16000, 12500, why, sizeof why);
    rc |= expect_str("monitor return: kept width", why,
                     "NFM 16 kHz does not fit the 16 kHz DSP rate; the monitor keeps NFM 12.5 kHz");
    svc_describe_monitor_return_refusal(&opts, DSD_ANALOG_DEMOD_FM, 16000, 0, why, sizeof why);
    rc |= expect_str("monitor return: default", why,
                     "NFM 16 kHz does not fit the 16 kHz DSP rate; the monitor is back on the NFM default");
    g_demod_rate_hz = 7500;
    svc_describe_monitor_return_refusal(&opts, DSD_ANALOG_DEMOD_AM, 10000, -1, why, sizeof why);
    rc |= expect_str("monitor return: AM default refused too", why,
                     "AM 10 kHz does not fit the 7.5 kHz DSP rate; the AM default does not fit it either");
    svc_describe_monitor_return_refusal(&opts, DSD_ANALOG_DEMOD_AM, 0, -1, why, sizeof why);
    rc |= expect_str("monitor return: the AM default refused", why, "AM 6 kHz does not fit the 7.5 kHz DSP rate");
    g_demod_rate_hz = 0;
    svc_describe_monitor_return_refusal(&opts, DSD_ANALOG_DEMOD_FM, 16000, 0, why, sizeof why);
    rc |= expect_str("monitor return: no rate", why,
                     "the RTL front end refused NFM 16 kHz (see log); the monitor is back on the NFM default");
    g_demod_rate_hz = 48000;
    svc_describe_monitor_return_refusal(&opts, DSD_ANALOG_DEMOD_AM, 10000, -1, why, sizeof why);
    rc |= expect_str("monitor return: a rate that fits", why,
                     "the RTL front end refused AM 10 kHz (see log); the AM default is refused too");
    /* A retune the metrics have not caught up with: the request rate the refusal was held to is the one named. */
    g_demod_rate_hz = 16000;
    g_request_rate_hz = 12000;
    svc_describe_monitor_return_refusal(&opts, DSD_ANALOG_DEMOD_FM, 16000, 0, why, sizeof why);
    rc |= expect_str("monitor return: the request rate, not stale metrics", why,
                     "NFM 16 kHz does not fit the 12 kHz DSP rate; the monitor is back on the NFM default");
    g_demod_rate_hz = 48000;
    g_request_rate_hz = 16000;
    svc_describe_monitor_return_refusal(&opts, DSD_ANALOG_DEMOD_FM, 16000, 0, why, sizeof why);
    rc |= expect_str("monitor return: a request rate that refuses, stale metrics that fit", why,
                     "NFM 16 kHz does not fit the 16 kHz DSP rate; the monitor is back on the NFM default");
    g_request_rate_hz = -1;
    /* Off an RTL input the published rate is no rate that input runs at. */
    opts.audio_in_type = AUDIO_IN_PULSE;
    g_demod_rate_hz = 16000;
    svc_describe_monitor_return_refusal(&opts, DSD_ANALOG_DEMOD_FM, 16000, 0, why, sizeof why);
    rc |= expect_str("monitor return: off RTL", why,
                     "the RTL front end refused NFM 16 kHz (see log); the monitor is back on the NFM default");
    g_demod_rate_hz = 0;
    return rc;
}
#endif

static int
test_p2_identity_lifecycle(void) {
    dsd_state* state = (dsd_state*)calloc(1, sizeof *state);
    if (!state) {
        return 1;
    }
    p25_iden_entry_t* fdma = &state->p25_iden_fdma[4];
    fdma->populated = 1;
    fdma->base_freq = 769006250 / 5;
    fdma->chan_spac = 100;
    fdma->chan_type = 1;
    fdma->flags = P25_IDEN_F_UNTYPED;
    state->p25_iden_tdma[4] = *fdma;
    state->p25_iden_tdma[4].flags = P25_IDEN_F_OFF_SPACING;
    state->p25_iden_tdma[4].chan_type = 3;
    state->p25_iden_tdma[4].wacn = 0x1490E;
    state->p25_iden_tdma[4].sysid = 0xCFF;
    state->p25_chan_tdma_explicit[4] = 3;
    state->p2_cc_verified = 1;
    state->p2_proven_nac = 0x293;
    svc_set_p2_params(state, 0x1490E, 0xCFF, 0xCF1);
    int rc = expect_int("T18 first learn reconciles", fdma->populated, 0);
    rc |= expect_int("T18 hint TDMA", state->p25_chan_tdma_explicit[4], 2);
    rc |= expect_int("T18 hardset", state->p2_hardset, 1);
    rc |= expect_int("T18 hand-set not verified", state->p2_cc_verified, 0);
    rc |= expect_int("T18 hand-set proves no NAC", state->p2_proven_nac, -1);
    svc_set_p2_params(state, 0, 0, 0);
    rc |= expect_int("T18 clear keeps tables", state->p25_iden_tdma[4].populated, 1);
    rc |= expect_int("T18 clear hardset", state->p2_hardset, 0);
    svc_set_p2_params(state, 0x1490E, 0xCFF, 0xCF1);
    svc_set_p2_params(state, 2, 2, 2);
    rc |= expect_int("T18 known change resets", state->p25_iden_tdma[4].populated, 0);
    free(state);
    return rc;
}

int
main(void) {
    int rc = 0;
    /* The squelch a settle hands the receiver reaches the stream's setters, as the engine's hooks route it (the engine
       itself is stubbed here: channel_scan_stubs.c). */
    dsd_rtl_stream_metrics_hooks hooks;
    DSD_MEMSET(&hooks, 0, sizeof hooks);
    hooks.set_channel_squelch = push_channel_squelch_level;
    hooks.set_channel_squelch_setting = rtl_stream_set_channel_squelch_setting;
    dsd_rtl_stream_metrics_hooks_set(&hooks);
    rc |= test_source_alias_services();
    rc |= test_mute_and_protocol_inversion_toggles();
    rc |= test_enable_per_call_wav_stamps_open_time();
    rc |= test_lrrp_event_log_and_history_state();
    rc |= test_p2_trunking_and_slot_controls();
    rc |= test_payload_symbol_and_pulse_state();
    rc |= test_input_switch_requests();
    rc |= test_input_switch_unsupported_modes();
    rc |= test_rtl_row_destination();
#ifdef USE_RADIO
    rc |= test_rtl_restart_quiesces_p25_retunes();
    rc |= test_recovery_under_a_suspended_scope_opens_on_the_row_squelch();
    rc |= test_shadowed_squelch_edit_settles_the_receiver();
    rc |= test_tune_and_start_run_the_carrier_boundary();
    rc |= test_tune_notes_a_timed_out_tune();
    rc |= test_locked_restarts();
    rc |= test_replay_restart_notice();
    rc |= test_stop_clears_the_replay_centre();
    rc |= test_describe_start_failure();
    rc |= test_describe_monitor_return_refusal();
    rc |= test_airspy_input_analog_width();
    rc |= test_rtl_gain_scan_contracts();
    rc |= test_rtl_service_option_contracts();
    rc |= test_rtl_set_device_selects_and_rolls_back();
    rc |= test_nfm_bandwidth_services();
    rc |= test_stopped_if_audio_band_check();
    rc |= test_rtl_bandwidth_holds_the_analog_width_in_force();
    rc |= test_am_bandwidth_services();
#endif
    rc |= test_file_network_and_import_failure_contracts();
    rc |= test_udp_output_change();
    rc |= test_channel_map_reimport_replaces_previous_map();
    rc |= test_channel_map_import_warns_over_configured_policy();
    rc |= test_channel_map_keys_adopt_and_clear();
    rc |= test_key_import_arms_keyloader();
    rc |= test_clear_services_unload_what_the_importers_loaded();
    rc |= test_p25_bandplan_import_and_export_services();
    rc |= test_p2_identity_lifecycle();
    rc |= test_lost_rigctl_reply_marks_the_dmr_receiver_unknown();
    return rc ? 1 : 0;
}

int
dsd_call_state_note_key_selection(dsd_state* state, uint8_t slot, int protocol, uint64_t epoch,
                                  dsd_call_key_source source, int signaled_id, int effective_id, int available,
                                  int fallback) {
    (void)state;
    (void)slot;
    (void)protocol;
    (void)epoch;
    (void)source;
    (void)signaled_id;
    (void)effective_id;
    (void)available;
    (void)fallback;
    return 0;
}
