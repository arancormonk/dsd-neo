// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * The JSON command table against the real command queue:
 *
 * - every DSD_APP_CMD_* in include/dsd-neo/app_control/commands.h (read at run time, so a command added there without
 *   a table entry fails here) has exactly one named entry in the catalog;
 * - with a frontend session open, every command, sent with valid parameters, is admitted by the queue (whose typed
 *   setters refuse ids they do not know), and every command that takes parameters refuses an empty params object;
 * - with no session open, commands are refused.
 */

#include <assert.h>
#include <dsd-neo/app_control/commands.h>
#include <dsd-neo/app_control/frontend_runtime.h>
#include <dsd-neo/core/init.h>
#include <dsd-neo/core/json.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/crypto/dmr_keystream.h>
#include <dsd-neo/platform/audio.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/decode_mode.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../src/app_control/commands_internal.h"
#include "api_internal.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/state_fwd.h"

#ifndef DSD_API_TEST_COMMANDS_H
#error "DSD_API_TEST_COMMANDS_H must name include/dsd-neo/app_control/commands.h"
#endif

enum { MAX_IDS = 512 };

/* Every DSD_APP_CMD_<NAME> = <number> in the header's command enum. */
static size_t
header_command_ids(int* ids, size_t cap) {
    FILE* fp = fopen(DSD_API_TEST_COMMANDS_H, "rb");
    assert(fp != NULL);
    char line[1024];
    size_t n = 0;
    while (fgets(line, sizeof line, fp) != NULL) {
        const char* p = strstr(line, "DSD_APP_CMD_");
        if (p == NULL) {
            continue;
        }
        p += strlen("DSD_APP_CMD_");
        while ((*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '_') {
            p++;
        }
        while (*p == ' ') {
            p++;
        }
        if (*p != '=') {
            continue;
        }
        p++;
        while (*p == ' ') {
            p++;
        }
        int value = 0;
        int digits = 0;
        while (*p >= '0' && *p <= '9') {
            value = (value * 10) + (*p - '0');
            p++;
            digits++;
        }
        if (digits > 0) {
            /* Search commands carry native session/hit identity and are deliberately frontend-only.
               The public TCP API has no signal-search session lifecycle in this release. */
            if (value == DSD_APP_CMD_SIGNAL_SEARCH_START || value == DSD_APP_CMD_SIGNAL_SEARCH_CONTROL) {
                continue;
            }
            /* The terminal menu's own hand-off of a re-parsed environment to the decoder thread: an API client sets no
               DSD_NEO_* variables in the decoder's process, so there is nothing for it to apply. */
            if (value == DSD_APP_CMD_RUNTIME_CONFIG_APPLY) {
                continue;
            }
            /* A Tier III channel edit carries the row as a frontend's snapshot showed it (its origin and the network
               generation), and the API publishes no channel view to read them from (discussion #900 F3). */
            if (value == DSD_APP_CMD_DMR_CHANNEL_SET) {
                continue;
            }
            /* Deletes stored imports of the terminal's browser by path, as they were when it asked its user. An API
               client is shown no imports, and does not delete files on this computer. */
            if (value == DSD_APP_CMD_IMPORT_DELETE) {
                continue;
            }
            /* rtl_set_dev's {serial} form: one command name selects the RTL-SDR by index or by serial. */
            if (value == DSD_APP_CMD_RTL_SET_DEV_SERIAL) {
                continue;
            }
            assert(n < cap);
            ids[n++] = value;
        }
    }
    (void)fclose(fp);
    return n;
}

/* Valid params for every command that takes any. */
typedef struct {
    const char* name;
    const char* params;
} sample;

static const sample k_samples[] = {
    {"gain_delta", "{\"value\":1}"},
    {"again_delta", "{\"value\":-1}"},
    {"tg_hold_toggle", "{\"value\":1}"},
    {"call_alert_events_set", "{\"value\":255}"},
    {"const_gate_delta", "{\"value\":0.5}"},
    {"spec_size_delta", "{\"value\":1}"},
    {"ppm_delta", "{\"value\":-1}"},
    {"gain_set", "{\"value\":20}"},
    {"again_set", "{\"value\":0}"},
    {"input_warn_db_set", "{\"value\":-40.5}"},
    {"event_log_set", "{\"value\":\"/tmp/dsd-api-test-events.log\"}"},
    {"lockout_slot", "{\"value\":0}"},
    {"skip_slot", "{\"value\":1}"},
    {"wav_static_open", "{\"value\":\"/tmp/a.wav\"}"},
    {"record_unknown_only_set", "{\"value\":1}"},
    {"analog_record_max_gap_set", "{\"value\":2000}"},
    {"analog_record_preroll_set", "{\"value\":200}"},
    {"wav_raw_open", "{\"value\":\"/tmp/b.wav\"}"},
    {"dsp_out_set", "{\"value\":\"out.bin\"}"},
    {"symcap_open", "{\"value\":\"/tmp/c.bin\"}"},
    {"symbol_in_open", "{\"value\":\"/tmp/d.bin\"}"},
    {"input_wav_set", "{\"value\":\"/tmp/e.wav\"}"},
    {"input_sym_stream_set", "{\"value\":\"/tmp/f.bin\"}"},
    {"udp_out_cfg", "{\"host\":\"127.0.0.1\",\"port\":23456}"},
    {"tcp_connect_audio_cfg", "{\"host\":\"localhost\",\"port\":7355}"},
    {"rigctl_connect_cfg", "{\"host\":\"localhost\",\"port\":4532}"},
    {"udp_input_cfg", "{\"bind\":\"127.0.0.1\",\"port\":7355}"},
    {"rtl_set_dev", "{\"value\":0}"},
    {"rtl_set_freq", "{\"value\":851375000}"},
    {"rtl_set_gain", "{\"value\":22}"},
    {"rtl_set_ppm", "{\"value\":2}"},
    {"rtl_set_bw", "{\"value\":24}"},
    {"rtl_set_sql_db", "{\"value\":-60}"},
    {"rtl_set_vol_mult", "{\"value\":2}"},
    {"rtl_set_bias_tee", "{\"value\":0}"},
    {"rtltcp_set_autotune", "{\"value\":1}"},
    {"rtl_set_auto_ppm", "{\"value\":1}"},
    {"manual_tune", "{\"value\":851375000}"},
    {"mod_set", "{\"value\":1}"},
    {"decode_mode_set", "{\"value\":2}"},
    {"trunk_set", "{\"value\":1}"},
    {"airspy_set", "{\"key\":\"airspy_lna_gain\",\"value\":\"10\"}"},
    {"rtl_set_sql_setting", "{\"mode\":1,\"margin_db\":10}"},
    {"rigctl_set_mod_bw", "{\"value\":12500}"},
    {"tg_hold_set", "{\"value\":101}"},
    {"hangtime_set", "{\"value\":2.5}"},
    {"slot_pref_set", "{\"value\":2}"},
    {"slots_onoff_set", "{\"value\":3}"},
    {"scan_voice_only_set", "{\"value\":1}"},
    {"scan_skip_silent_set", "{\"value\":1}"},
    {"scan_voice_qualify_ms_set", "{\"value\":1000}"},
    {"scan_voice_hold_ms_set", "{\"value\":2000}"},
    {"nfm_bandwidth_set", "{\"value\":12500}"},
    {"am_bandwidth_set", "{\"value\":0}"},
    {"tone_filter_set", "{\"mode\":1,\"list\":\"100.0\"}"},
    {"receive_set", "{\"kind\":1,\"enabled\":1,\"allow\":\"7\",\"block\":\"8\"}"},
    {"scan_avoid_remove", "{\"kind\":\"trunk_scan\",\"session\":1,\"target_id\":\"county-p25\"}"},
    {"scan_list_set", "{\"list\":2,\"enabled\":0,\"session\":1}"},
    {"scan_row_edit", "{\"scanner\":2,\"session\":1,\"row\":0,\"field\":1,\"action\":1,\"squelch_db\":-50}"},
    {"pulse_out_set", "{\"value\":\"default\"}"},
    {"pulse_in_set", "{\"value\":\"default\"}"},
    {"input_vol_set", "{\"value\":2}"},
    {"lrrp_set_custom", "{\"value\":\"/tmp/lrrp.txt\"}"},
    {"import_channel_map", "{\"value\":\"/tmp/chan.csv\"}"},
    {"import_group_list", "{\"value\":\"/tmp/group.csv\"}"},
    {"import_keys_dec", "{\"value\":\"/tmp/keys.csv\"}"},
    {"import_keys_hex", "{\"value\":\"/tmp/keys_hex.csv\"}"},
    {"import_p25_bandplan", "{\"value\":\"/tmp/bandplan.csv\"}"},
    {"export_p25_bandplan", "{\"value\":\"/tmp/bandplan_out.csv\"}"},
    {"reload_group_list", "{\"value\":\"/tmp/group.csv\"}"},
    {"reload_channel_map", "{\"value\":\"/tmp/chan.csv\"}"},
    {"rr_apply_import", "{\"decode_mode\":2,\"trunking\":true,\"tune_hz\":851375000}"},
    {"rr_account_set", "{\"username\":\"user\",\"app_key\":\"key\"}"},
    {"import_src_list", "{\"value\":\"/tmp/src.csv\"}"},
    {"p25_p2_params_set", "{\"wacn\":\"0xBEE00\",\"sysid\":\"0x2D7\",\"cc\":\"0x2D7\"}"},
    {"tg_listen_set", "{\"id_start\":100,\"id_end\":100,\"listen\":true}"},
    {"tg_listen_set_all", "{\"listen\":false,\"tags\":\"fire\"}"},
    {"tg_row_set", "{\"id_start\":100,\"id_end\":199,\"fields\":9,\"listen\":1,\"name\":\"Fire\",\"policy_context\":"
                   "\"1\",\"policy_generation\":2}"},
    {"tg_row_remove", "{\"id_start\":100,\"id_end\":199,\"policy_context\":1,\"policy_generation\":2}"},
    {"tg_list_export", "{\"path\":\"/tmp/tg.csv\",\"policy_context\":\"1\",\"policy_generation\":2}"},
    {"tg_selection_set", "{\"path\":\"/tmp/sel.csv\",\"count\":1,\"listening\":true,\"policy_context\":\"1\","
                         "\"policy_generation\":2}"},
    {"tg_lockout_persist_set", "{\"value\":1}"},
    {"tg_session_avoid_clear", "{\"value\":\"18446744073709551615\"}"},
    {"key_basic_set", "{\"value\":4095}"},
    {"key_scrambler_set", "{\"value\":1234}"},
    {"key_rc4des_set", "{\"value\":\"0x0123456789ABCDEF\"}"},
    {"key_hytera_set", "{\"H\":1,\"K1\":\"0x1\",\"K2\":\"0x2\",\"K3\":\"0x3\",\"K4\":\"0x4\"}"},
    {"key_aes_set", "{\"K1\":\"0x1\",\"K2\":\"0x2\",\"K3\":\"0x3\",\"K4\":\"0x4\"}"},
    {"key_tyt_ap_set", "{\"value\":\"0123456789ABCDEF0123456789ABCDEF\"}"},
    {"key_retevis_rc2_set", "{\"value\":\"0123456789ABCDEF0123456789ABCDEF\"}"},
    {"key_tyt_ep_set", "{\"value\":\"0123456789ABCDEF0123456789ABCDEF\"}"},
    {"key_ken_scr_set", "{\"value\":\"12345\"}"},
    {"key_anytone_bp_set", "{\"value\":\"ABCD\"}"},
    {"key_xor_set", "{\"value\":\"2:ABCD\"}"},
    {"m17_user_data_set", "{\"value\":\"hello\"}"},
    {"key_direct_set", "{\"key_type\":\"basic\",\"value\":\"1234\"}"},
    {"force_key_set", "{\"value\":1}"},
    {"decryption_apply", "{\"type\":\"basic\",\"value\":\"1234\"}"},
    {"dsp_op", "{\"op\":7,\"a\":1}"},
    {"config_apply", "{\"sections\":{\"trunking\":{\"enabled\":true}}}"},
    {"config_metadata_set", "{\"autosave_enabled\":false}"},
};

static const char*
sample_for(const char* name) {
    for (size_t i = 0; i < sizeof k_samples / sizeof k_samples[0]; i++) {
        if (strcmp(k_samples[i].name, name) == 0) {
            return k_samples[i].params;
        }
    }
    return NULL;
}

/* Run one request through the command table; returns the parsed response (caller frees). */
static dsd_json_node*
execute(const char* name, const char* params) {
    char request[2048];
    DSD_SNPRINTF(request, sizeof request, "{\"id\":1,\"cmd\":\"%s\"%s%s}", name, params ? ",\"params\":" : "",
                 params ? params : "");
    dsd_json_node* req = NULL;
    char err[96] = "";
    if (dsd_json_parse(request, &req, err, sizeof err) != 0) {
        DSD_FPRINTF(stderr, "bad test request %s: %s\n", request, err);
        assert(0);
    }
    dsd_json_buf out;
    dsd_json_buf_init(&out);
    assert(dsd_api_command_execute(req, &out) == 0);
    assert(out.len > 0U && out.data[out.len - 1U] == '\n');
    out.data[out.len - 1U] = '\0';
    dsd_json_node* resp = NULL;
    assert(dsd_json_parse(out.data, &resp, err, sizeof err) == 0);
    dsd_json_buf_free(&out);
    dsd_json_free(req);
    return resp;
}

static const char*
error_code(const dsd_json_node* resp) {
    return dsd_json_as_str(dsd_json_obj_get(dsd_json_obj_get(resp, "error"), "code"));
}

static int
is_ok(const dsd_json_node* resp) {
    int ok = 0;
    return dsd_json_as_bool(dsd_json_obj_get(resp, "ok"), &ok) == 0 && ok;
}

/* A session on @p audio_in_dev (@p audio_in_type) at a DSP bandwidth of @p bw_khz, with the frontend runtime started on
   it: the API's commands reach these options. */
static void
api_session_start(dsd_opts** out_opts, dsd_state** out_state, int audio_in_type, const char* audio_in_dev, int bw_khz) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof *opts);
    dsd_state* state = (dsd_state*)calloc(1, sizeof *state);
    assert(opts != NULL && state != NULL);
    initOpts(opts);
    opts->audio_out_type = 9; /* the null output: no host audio stream */
    initState(state);
    opts->audio_in_type = audio_in_type;
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", audio_in_dev);
    opts->rtl_dsp_bw_khz = bw_khz;
    dsd_app_frontend_runtime_start(opts, state);
    *out_opts = opts;
    *out_state = state;
}

static void
api_session_stop(dsd_opts* opts, dsd_state* state) {
    dsd_app_frontend_runtime_stop();
    freeState(state);
    free(state);
    free(opts);
}

/* Run API command @p name with @p params and drain it, as the decoder does; the status message is in state->ui_msg. */
static void
api_execute_and_drain(dsd_opts* opts, dsd_state* state, const char* name, const char* params) {
    dsd_json_node* resp = execute(name, params);
    assert(is_ok(resp));
    dsd_json_free(resp);
    state->ui_msg[0] = '\0';
    assert(dsd_app_drain_cmds(opts, state) == 1);
}

/*
 * Issue #803: rr_apply_import's response acknowledges the queue; the decoder's verdict arrives in status.message
 * (state->ui_msg, which the status feed publishes). TETRA on a receiver that cannot decode it is refused with the
 * reason, and the mode stays.
 */
static void
check_rr_apply_tetra_refusal(const char* what, int audio_in_type, const char* audio_in_dev, int bw_khz,
                             const char* want_message) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    api_session_start(&opts, &state, audio_in_type, audio_in_dev, bw_khz);
    api_execute_and_drain(opts, state, "rr_apply_import",
                          "{\"decode_mode\":17,\"trunking\":true,\"tune_hz\":390012500}");
    if (strcmp(state->ui_msg, want_message) != 0) {
        DSD_FPRINTF(stderr, "rr_apply_import %s: status message \"%s\", want \"%s\"\n", what, state->ui_msg,
                    want_message);
        assert(0);
    }
    assert(dsd_infer_decode_mode_preset(opts) != DSDCFG_MODE_TETRA && opts->trunk_enable == 0);
    api_session_stop(opts, state);
}

/* Issue #806: a TETRA import on a radio at the 72 kHz DSP bandwidth is taken, an Airspy's and a SoapySDR device's as
   an RTL-SDR's (each runs at its DSP bandwidth; every Airspy was refused before). No tune, which a session with no
   stream cannot make here. */
static void
check_rr_apply_tetra_accepted(const char* what, const char* audio_in_dev) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    api_session_start(&opts, &state, AUDIO_IN_RTL, audio_in_dev, 72);
    api_execute_and_drain(opts, state, "rr_apply_import", "{\"decode_mode\":17,\"trunking\":true,\"tune_hz\":0}");
    if (strncmp(state->ui_msg, "Applied: RR import (TETRA)", strlen("Applied: RR import (TETRA)")) != 0
        || dsd_infer_decode_mode_preset(opts) != DSDCFG_MODE_TETRA || opts->rtl_dsp_bw_khz != 72) {
        DSD_FPRINTF(stderr, "rr_apply_import %s: status message \"%s\", bw %d\n", what, state->ui_msg,
                    opts->rtl_dsp_bw_khz);
        assert(0);
    }
    api_session_stop(opts, state);
}

#ifdef USE_RADIO
/* rtl_set_dev {serial} reaches the decoder as RTL_SET_DEV_SERIAL, which the queue admits as a string command: a serial
   of digits stays a serial, and {value} selects by index again, dropping it. With PCM running, nothing reopens: the
   spec the next RTL-SDR start opens names it. */
static void
check_rtl_set_dev_serial(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    api_session_start(&opts, &state, AUDIO_IN_PULSE, "pulse", 48);
    api_execute_and_drain(opts, state, "rtl_set_dev", "{\"serial\":\"1090\"}");
    if (strcmp(opts->radio_in_dev, "rtl:serial=1090") != 0
        || strcmp(state->ui_msg, "Applied: RTL device -> serial 1090") != 0) {
        DSD_FPRINTF(stderr, "rtl_set_dev serial 1090: spec \"%s\", status message \"%s\"\n", opts->radio_in_dev,
                    state->ui_msg);
        assert(0);
    }
    api_execute_and_drain(opts, state, "rtl_set_dev", "{\"value\":1}");
    if (strcmp(opts->radio_in_dev, "rtl:1") != 0 || strcmp(state->ui_msg, "Applied: RTL device -> index 1") != 0) {
        DSD_FPRINTF(stderr, "rtl_set_dev value 1: spec \"%s\", status message \"%s\"\n", opts->radio_in_dev,
                    state->ui_msg);
        assert(0);
    }
    api_session_stop(opts, state);
}

/* Issue #806: rtl_set_bw 72 on an Airspy is taken, as on an RTL-SDR (it was refused: "an Airspy cannot run a 72 kHz
   DSP bandwidth"). No stream runs (a PCM session naming the Airspy), so nothing reopens and the bandwidth is stored for
   the next start. A build without radio support handles no RTL_SET_BW. */
static void
check_rtl_set_bw_72_on_airspy(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    api_session_start(&opts, &state, AUDIO_IN_PULSE, "airspy", 48);
    api_execute_and_drain(opts, state, "rtl_set_bw", "{\"value\":72}");
    if (opts->rtl_dsp_bw_khz != 72 || strstr(state->ui_msg, "Refused") != NULL) {
        DSD_FPRINTF(stderr, "rtl_set_bw 72 on an Airspy: bw %d, status message \"%s\"\n", opts->rtl_dsp_bw_khz,
                    state->ui_msg);
        assert(0);
    }
    api_session_stop(opts, state);
}
#endif

/* Issue #697: scan_list_set takes its request id from app-control's counter, the one the terminal and Qt draw theirs
   from, and the reply echoes it as a number, so an API request never shares an id with a frontend's; the decoder's
   result for it carries that id. */
static void
check_scan_list_set_request_ids(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof *opts);
    dsd_state* state = (dsd_state*)calloc(1, sizeof *state);
    assert(opts != NULL && state != NULL);
    initOpts(opts);
    opts->audio_out_type = 9; /* the null output: no host audio stream */
    initState(state);
    dsd_app_frontend_runtime_start(opts, state);

    const uint32_t ui_first = dsd_app_scan_list_request_next();
    dsd_json_node* resp = execute("scan_list_set", "{\"list\":2,\"enabled\":0,\"session\":1}");
    assert(is_ok(resp));
    const dsd_json_node* echoed = dsd_json_obj_get(resp, "request");
    uint64_t api_request = 0U;
    assert(echoed != NULL && echoed->type == DSD_JSON_NUMBER && dsd_json_as_u64(echoed, &api_request) == 0);
    dsd_json_free(resp);
    const uint32_t ui_second = dsd_app_scan_list_request_next();
    assert(api_request != 0U && api_request != ui_first && api_request != ui_second);
    assert(api_request == (uint64_t)ui_first + 1U && ui_second == ui_first + 2U);

    /* A frontend's toggle beside it: two results, each under its own caller's id. */
    dsd_app_scan_list_set_payload ui = {0};
    ui.session = 1U;
    ui.request = ui_second;
    ui.list = 1;
    ui.enabled = 1U;
    assert(dsd_app_command_scan_list_set(&ui) == DSD_APP_COMMAND_SUBMIT_QUEUED);
    dsd_app_scan_list_result newest = {0};
    (void)dsd_app_scan_list_result_get(&newest);
    assert(dsd_app_drain_cmds(opts, state) == 2);
    dsd_app_scan_list_result results[4];
    assert(dsd_app_scan_list_results_since(newest.sequence, results, 4) == 2);
    assert(results[0].request == api_request && results[0].list == 2 && results[0].enabled == 0U);
    assert(results[0].session == 1U && results[0].code == DSD_APP_SCAN_LIST_SET_UNAVAILABLE);
    assert(results[1].request == ui_second && results[1].list == 1 && results[1].enabled == 1U);
    assert(results[1].sequence == results[0].sequence + 1U);

    dsd_app_frontend_runtime_stop();
    freeState(state);
    free(state);
    free(opts);
}

/* Run API command @p name with @p params (NULL: none), which must answer "queued", and drain it: the decoder's
   outcome is its status message (state->ui_msg, "unchanged" when it set none). */
static void
check_reload_queued(dsd_opts* opts, dsd_state* state, const char* name, const char* params, const char* want_message) {
    dsd_json_node* resp = execute(name, params);
    assert(is_ok(resp));
    const char* status = dsd_json_as_str(dsd_json_obj_get(resp, "status"));
    assert(status != NULL && strcmp(status, "queued") == 0);
    dsd_json_free(resp);
    DSD_SNPRINTF(state->ui_msg, sizeof state->ui_msg, "%s", "unchanged");
    assert(dsd_app_drain_cmds(opts, state) == 1);
    if (strcmp(state->ui_msg, want_message) != 0) {
        DSD_FPRINTF(stderr, "%s %s: status message \"%s\", want \"%s\"\n", name, params ? params : "", state->ui_msg,
                    want_message);
        assert(0);
    }
}

/* The reloads answer "queued", as the imports do, and the decoder's outcome follows in the status message: with no
   group file the group list reload fails, with or without "params"; a path the session does not use changes nothing;
   the channel map reload needs its path. */
static void
check_reload_commands(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    api_session_start(&opts, &state, AUDIO_IN_PULSE, "pulse", 48);
    const char* no_file = "Failed: Group list reload -> no group list file; import one first";
    check_reload_queued(opts, state, "reload_group_list", NULL, no_file);
    check_reload_queued(opts, state, "reload_group_list", "{}", no_file);
    check_reload_queued(opts, state, "reload_group_list", "{\"value\":\"/tmp/dsd-api-not-in-use.csv\"}", "unchanged");
    check_reload_queued(opts, state, "reload_channel_map", "{\"value\":\"/tmp/dsd-api-not-in-use.csv\"}", "unchanged");
    dsd_json_node* resp = execute("reload_channel_map", "{}");
    assert(!is_ok(resp) && strcmp(error_code(resp), "invalid_params") == 0);
    dsd_json_free(resp);
    api_session_stop(opts, state);
}

/* The TYT EP keystream loaded now, as it turns a fixed voice frame. */
static void
ep_frame_of(const dsd_state* state, char frame[49]) {
    for (int i = 0; i < 49; i++) {
        frame[i] = (char)((i * 7 + 1) & 1);
    }
    assert(tyt_ep_aes_apply_frame49(state, frame) == 1);
}

/* Issue #1037 B1: key_tyt_ep_set's sample is 32 hex digits in one run, the API's and a codeplug's form. Drained, it
   loads those 32 digits in order, the same key as the two-run form (it loaded FFFFFFFFFFFFFFFF 0000000000000000).
   A value the EP grammar refuses is refused by the API (invalid_params, the command's fixed message) and never
   queued, the key kept. */
static void
check_ep_sample_loads_its_digits(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    api_session_start(&opts, &state, AUDIO_IN_PULSE, "pulse", 48);
    api_execute_and_drain(opts, state, "key_tyt_ep_set", sample_for("key_tyt_ep_set"));
    assert(state->tyt_ep == 1 && strcmp(state->ui_msg, "Applied: TYT EP keystream loaded") == 0);
    char contiguous[49];
    ep_frame_of(state, contiguous);

    dsd_json_node* resp = execute("key_tyt_ep_set", "{\"value\":\"zz\"}");
    const char* message = dsd_json_as_str(dsd_json_obj_get(dsd_json_obj_get(resp, "error"), "message"));
    assert(!is_ok(resp) && strcmp(error_code(resp), "invalid_params") == 0);
    assert(message != NULL && strcmp(message, "value must be 32 hex digits (spaces and 0x allowed)") == 0);
    dsd_json_free(resp);
    state->ui_msg[0] = '\0';
    assert(dsd_app_drain_cmds(opts, state) == 0 && state->ui_msg[0] == '\0');
    char kept[49];
    ep_frame_of(state, kept);
    assert(state->tyt_ep == 1 && memcmp(kept, contiguous, sizeof kept) == 0);

    api_execute_and_drain(opts, state, "key_tyt_ep_set", "{\"value\":\"0123456789ABCDEF 0123456789ABCDEF\"}");
    char runs[49];
    ep_frame_of(state, runs);
    assert(memcmp(runs, contiguous, sizeof runs) == 0);
    api_execute_and_drain(opts, state, "key_tyt_ep_set", "{\"value\":\"FFFFFFFFFFFFFFFF 0000000000000000\"}");
    char saturated[49];
    ep_frame_of(state, saturated);
    assert(memcmp(saturated, contiguous, sizeof saturated) != 0);
    api_session_stop(opts, state);
}

/* Issue #1037: with a session open, a stream key value its grammar refuses is invalid_params at the API, for each of
   the six commands, and the decoder finds nothing queued. */
static void
check_stream_key_refusals_queue_nothing(void) {
    const char* const names[] = {"key_tyt_ap_set",  "key_retevis_rc2_set", "key_tyt_ep_set",
                                 "key_ken_scr_set", "key_anytone_bp_set",  "key_xor_set"};
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    api_session_start(&opts, &state, AUDIO_IN_PULSE, "pulse", 48);
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        dsd_json_node* resp = execute(names[i], "{\"value\":\"zz\"}");
        if (is_ok(resp) || strcmp(error_code(resp), "invalid_params") != 0) {
            DSD_FPRINTF(stderr, "%s: a value its grammar refuses was not invalid_params\n", names[i]);
            assert(0);
        }
        dsd_json_free(resp);
        assert(dsd_app_drain_cmds(opts, state) == 0);
    }
    api_session_stop(opts, state);
}

/* Issue #1037 B4: a decryption request's profile reference outside the reference grammar is invalid_params with a
   message that names the field, never the value, and nothing reaches the real queue; a valid one is queued. */
static void
check_profile_ref_refusals_queue_nothing(void) {
    const char* const refs[] = {"-SENTINEL", "--print-config", "SENTINEL ref", "SENTINEL.ref"};
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    api_session_start(&opts, &state, AUDIO_IN_PULSE, "pulse", 48);
    for (size_t i = 0; i < sizeof refs / sizeof refs[0]; i++) {
        char params[256];
        DSD_SNPRINTF(params, sizeof params, "{\"source\":0,\"profile\":\"%s\"}", refs[i]);
        dsd_json_node* resp = execute("decryption_apply", params);
        const char* message = dsd_json_as_str(dsd_json_obj_get(dsd_json_obj_get(resp, "error"), "message"));
        if (is_ok(resp) || strcmp(error_code(resp), "invalid_params") != 0 || message == NULL
            || strcmp(message, "profile must be empty, or 1 to 63 letters, digits, '_' or '-', not starting with '-'")
                   != 0) {
            DSD_FPRINTF(stderr, "profile %zu: a reference outside the grammar was not refused with its message\n", i);
            assert(0);
        }
        dsd_json_free(resp);
        assert(dsd_app_drain_cmds(opts, state) == 0);
    }
    dsd_json_node* resp = execute("decryption_apply", "{\"source\":0,\"profile\":\"site-A_1\"}");
    assert(is_ok(resp));
    dsd_json_free(resp);
    assert(dsd_app_drain_cmds(opts, state) == 1);
    api_session_stop(opts, state);
}

int
main(void) {
    int ids[MAX_IDS];
    const size_t id_count = header_command_ids(ids, MAX_IDS);
    assert(id_count > 100U);

    dsd_json_buf catalog;
    dsd_json_buf_init(&catalog);
    assert(dsd_api_command_catalog(&catalog) == 0);
    dsd_json_node* root = NULL;
    char err[96] = "";
    assert(dsd_json_parse(catalog.data, &root, err, sizeof err) == 0);
    assert(root->type == DSD_JSON_ARRAY);
    assert((size_t)dsd_api_command_count_total() == root->count);

    /* Every header id appears exactly once; the catalog has nothing else. */
    for (size_t i = 0; i < id_count; i++) {
        int seen = 0;
        for (size_t j = 0; j < root->count; j++) {
            int64_t entry_id = 0;
            assert(dsd_json_as_i64(dsd_json_obj_get(root->items[j], "id"), &entry_id) == 0);
            seen += (entry_id == ids[i]) ? 1 : 0;
        }
        if (seen != 1) {
            DSD_FPRINTF(stderr, "command id %d appears %d times in the API catalog\n", ids[i], seen);
            assert(0);
        }
    }
    assert(root->count == id_count);
    for (size_t i = 0; i < root->count; i++) {
        const char* a = dsd_json_as_str(dsd_json_obj_get(root->items[i], "name"));
        assert(a != NULL && a[0] != '\0');
        for (size_t j = i + 1U; j < root->count; j++) {
            assert(strcmp(a, dsd_json_as_str(dsd_json_obj_get(root->items[j], "name"))) != 0);
        }
    }

    /* No session: nothing is admitted. */
    dsd_json_node* resp = execute("toggle_mute", NULL);
    assert(!is_ok(resp));
    assert(strcmp(error_code(resp), "rejected") == 0);
    dsd_json_free(resp);

    check_rr_apply_tetra_refusal("on PulseAudio", AUDIO_IN_PULSE, "pulse", 48,
                                 "Failed: RR import -> TETRA needs an I/Q radio input or a symbol capture");
    /* Issue #806: an Airspy runs at its DSP bandwidth, as an RTL-SDR does, and is held to the same 72 kHz (it was
       refused at every bandwidth: "an Airspy cannot decode TETRA yet"). */
    check_rr_apply_tetra_refusal("on an Airspy at 48 kHz", AUDIO_IN_RTL, "airspy", 48,
                                 "Failed: RR import -> TETRA needs 72 kHz DSP bandwidth; set it and import again");
    check_rr_apply_tetra_refusal("on a SoapySDR device at 48 kHz", AUDIO_IN_RTL, "soapy:driver=sdrplay", 48,
                                 "Failed: RR import -> TETRA needs 72 kHz DSP bandwidth; set it and import again");
    check_rr_apply_tetra_accepted("on an Airspy at 72 kHz", "airspy");
    check_rr_apply_tetra_accepted("on a SoapySDR device at 72 kHz", "soapy:driver=sdrplay");
    check_rr_apply_tetra_accepted("on an RTL-SDR at 72 kHz", "rtl:0");
#ifdef USE_RADIO
    check_rtl_set_bw_72_on_airspy();
    check_rtl_set_dev_serial();
#endif
    check_rr_apply_tetra_refusal("on an RTL-SDR at 48 kHz", AUDIO_IN_RTL, "rtl:0", 48,
                                 "Failed: RR import -> TETRA needs 72 kHz DSP bandwidth; set it and import again");

    dsd_app_frontend_runtime_start(NULL, NULL);
    /* Issue #671: scan_resume resumes a paused scan; it takes no parameters and is admitted as SCAN_RESUME. */
    int scan_resume_seen = 0;
    for (size_t j = 0; j < root->count; j++) {
        const char* name = dsd_json_as_str(dsd_json_obj_get(root->items[j], "name"));
        if (strcmp(name, "scan_resume") != 0) {
            continue;
        }
        int64_t entry_id = 0;
        assert(dsd_json_as_i64(dsd_json_obj_get(root->items[j], "id"), &entry_id) == 0);
        const char* doc = dsd_json_as_str(dsd_json_obj_get(root->items[j], "params"));
        assert(entry_id == DSD_APP_CMD_SCAN_RESUME && (doc == NULL || doc[0] == '\0'));
        scan_resume_seen = 1;
    }
    assert(scan_resume_seen);
    resp = execute("scan_resume", NULL);
    assert(is_ok(resp));
    dsd_json_free(resp);
    for (size_t i = 0; i < 2; ++i) {
        resp = execute(i ? "signal_search_control" : "signal_search_start", "{}");
        assert(!is_ok(resp) && strcmp(error_code(resp), "unknown_command") == 0);
        dsd_json_free(resp);
    }
    /* Issue #947: pulse_in_set and pulse_out_set take a device name of up to DSD_AUDIO_DEVICE_NAME_MAX bytes (they
       took 99); a longer one is invalid, never cut, and the message names the limit. */
    for (int out = 0; out < 2; out++) {
        for (size_t len = DSD_AUDIO_DEVICE_NAME_MAX; len <= DSD_AUDIO_DEVICE_NAME_MAX + 1U; len++) {
            char params[DSD_AUDIO_DEVICE_NAME_MAX + 32];
            char name[DSD_AUDIO_DEVICE_NAME_MAX + 2];
            DSD_MEMSET(name, 'r', len);
            name[len] = '\0';
            DSD_SNPRINTF(params, sizeof params, "{\"value\":\"%s\"}", name);
            resp = execute(out ? "pulse_out_set" : "pulse_in_set", params);
            if (len <= DSD_AUDIO_DEVICE_NAME_MAX) {
                assert(is_ok(resp));
            } else {
                const char* message = dsd_json_as_str(dsd_json_obj_get(dsd_json_obj_get(resp, "error"), "message"));
                assert(!is_ok(resp) && strcmp(error_code(resp), "invalid_params") == 0);
                assert(message != NULL && strcmp(message, "the device name is longer than 511 bytes") == 0);
            }
            dsd_json_free(resp);
        }
    }
    for (size_t i = 0; i < root->count; i++) {
        const char* name = dsd_json_as_str(dsd_json_obj_get(root->items[i], "name"));
        const char* doc = dsd_json_as_str(dsd_json_obj_get(root->items[i], "params"));
        const int takes_params = doc != NULL && doc[0] != '\0';
        const char* params = takes_params ? sample_for(name) : NULL;
        if (takes_params && params == NULL) {
            DSD_FPRINTF(stderr, "no test sample for command %s\n", name);
            assert(0);
        }
        resp = execute(name, params);
        if (!is_ok(resp)) {
            DSD_FPRINTF(stderr, "command %s with %s was not admitted (%s)\n", name, params ? params : "no params",
                        error_code(resp) ? error_code(resp) : "?");
            assert(0);
        }
        dsd_json_free(resp);
        /* Every decryption field is optional, and so is the group list reload's path; every other command with params
           needs at least one. */
        if (takes_params && strcmp(name, "decryption_apply") != 0 && strcmp(name, "reload_group_list") != 0) {
            resp = execute(name, "{}");
            if (is_ok(resp) || strcmp(error_code(resp), "invalid_params") != 0) {
                DSD_FPRINTF(stderr, "command %s accepted empty params\n", name);
                assert(0);
            }
            dsd_json_free(resp);
        }
    }

    resp = execute("not_a_command", NULL);
    assert(!is_ok(resp));
    assert(strcmp(error_code(resp), "unknown_command") == 0);
    dsd_json_free(resp);
    dsd_app_frontend_runtime_stop();
    check_scan_list_set_request_ids();
    check_reload_commands();
    check_ep_sample_loads_its_digits();
    check_stream_key_refusals_queue_nothing();
    check_profile_ref_refusals_queue_nothing();

    dsd_json_free(root);
    dsd_json_buf_free(&catalog);
    printf("api command table complete (%zu commands)\n", id_count);
    return 0;
}
