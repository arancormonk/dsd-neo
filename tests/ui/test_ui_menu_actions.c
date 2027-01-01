// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * Deterministic contracts for terminal UI menu action handlers.
 */

#include <assert.h>
#include <dsd-neo/app_control/commands.h>
#include <dsd-neo/app_control/config_files.h>
#include <dsd-neo/app_control/frontend.h>
#include <dsd-neo/app_control/rx_tone_view.h>
#include <dsd-neo/core/analog_tone.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/power.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/dsp/demod_pipeline.h>
#include <dsd-neo/platform/audio.h>
#include <dsd-neo/platform/env.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/platform/sockets.h>
#include <dsd-neo/runtime/analog_channel.h>
#include <dsd-neo/runtime/analog_tones.h>
#include <dsd-neo/runtime/call_alert.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/decode_mode.h>
#include <dsd-neo/runtime/fp_mode.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/number_text.h>
#include <math.h>
#include <sndfile.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "command_dispatch.h"

#include <dsd-neo/runtime/scan_mode.h>
#include <dsd-neo/runtime/scan_options.h>
#include "../test_support/scan_mode_label_stubs.h"
#include "../test_support/shown_action_stub.h"
#include "csv_picker.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/state_fwd.h"
#include "dsd-neo/runtime/scan_row_edit.h"
#include "dsd-neo/ui/menu_core.h"
#include "dsd-neo/ui/ui_prims.h"
#include "menu_actions.h"
#include "menu_callbacks.h"
#include "menu_env.h"
#include "menu_internal.h"
#include "menu_labels.h"
#include "menu_prompts.h"
#include "rr_panel.h"
#include "scan_list_modal.h"
#include "ui_shown.h"
#if DSD_RUNTIME_FP_MODE_HAVE_MXCSR
#include <xmmintrin.h>
#endif

typedef struct {
    int id;
    size_t n;
    uint8_t data[DSD_APP_CMD_DISPATCH_DATA_MAX];
    int calls;
} CmdCapture;

typedef struct {
    char title[128];
    char prefill[1024]; /* a whole config path (issue #1024) */
    int prefill_null;
    size_t cap;
    int initial_int;
    double initial_double;
    void* user;
    ui_prompt_string_done_fn str_cb;
    ui_prompt_int_done_fn int_cb;
    ui_prompt_double_done_fn double_cb;
    ui_context_dispose_fn dispose; /* an owned prompt's (issue #672, B8) */
    int secret_whole;              /* opened with ui_prompt_open_secret_whole_async() */
    int calls;
} PromptCapture;

typedef struct {
    char title[128];
    const char* labels[32];
    int n;
    int initial_sel;
    void* user;
    void (*on_done)(void*, int);
    ui_context_dispose_fn dispose; /* an owned chooser's (issue #672, B8) */
    int calls;
} ChooserCapture;

static CmdCapture g_cmd;
static PromptCapture g_prompt;
static char g_picker_kind[32];
static ChooserCapture g_chooser;
static char g_status[256];
static dsdneoRuntimeConfig g_cfg;
static int g_cfg_valid = 1;
static const char* g_default_config_path = "/tmp/default.toml";
/* The config file services the actions call (issue #672, B18): what each was asked. The actions read and write no
   file themselves: this test defines no dsd_user_config_* reader or writer, so an action that called one would not
   link. */
static int g_save_rc;
static int g_save_calls;
static char g_save_path[1024];
static const dsd_opts* g_save_opts;
static const dsd_state* g_save_state;
static int g_save_adopt;
static int g_list_profiles_rc;
static int g_list_profiles_omitted; /* what the stub says it left out (issue #1043) */
static int g_chooser_active;        /* the stub chooser is open */
static int g_chooser_start_fails;   /* the next chooser start fails, as one that cannot copy its items */
static char g_list_profiles_path[1024];
static char g_env_name[128];
static char g_env_value[128];
static double g_env_double_value = 12.5;
static int g_reparse_calls;
static int g_reparse_rc; /* what the re-parse returns: -1 when no config could be published */
static int g_audio_enum_rc;
static int g_audio_enum_asked; /* 1: inputs, 2: outputs */
static dsd_audio_device g_audio_inputs[2];
static dsd_audio_device g_audio_outputs[2];
static char g_help[256];
static int g_help_calls;
/* The frequency row's predicate lives in menu_labels.c (UI_MENU_LABELS pins it); here the '=' opener's branch on it,
   and which options it is asked about. */
static int g_freq_offered = 1;
static const dsd_opts* g_freq_offered_opts;

static void
reset_capture(void) {
    DSD_MEMSET(&g_cmd, 0, sizeof g_cmd);
    DSD_MEMSET(&g_prompt, 0, sizeof g_prompt);
    DSD_MEMSET(&g_chooser, 0, sizeof g_chooser);
    DSD_MEMSET(g_status, 0, sizeof g_status);
    DSD_MEMSET(&g_cfg, 0, sizeof g_cfg);
    g_cfg_valid = 1;
    g_default_config_path = "/tmp/default.toml";
    g_save_rc = 0;
    g_save_calls = 0;
    DSD_MEMSET(g_save_path, 0, sizeof g_save_path);
    g_save_opts = NULL;
    g_save_state = NULL;
    g_save_adopt = -1;
    g_list_profiles_rc = 0;
    g_list_profiles_omitted = 0;
    g_chooser_active = 0;
    g_chooser_start_fails = 0;
    DSD_MEMSET(g_list_profiles_path, 0, sizeof g_list_profiles_path);
    DSD_MEMSET(g_env_name, 0, sizeof g_env_name);
    DSD_MEMSET(g_env_value, 0, sizeof g_env_value);
    g_env_double_value = 12.5;
    g_reparse_calls = 0;
    g_reparse_rc = 0;
    g_audio_enum_rc = 0;
    DSD_MEMSET(g_audio_inputs, 0, sizeof g_audio_inputs);
    DSD_MEMSET(g_audio_outputs, 0, sizeof g_audio_outputs);
    DSD_MEMSET(g_help, 0, sizeof g_help);
    g_help_calls = 0;
    g_freq_offered = 1;
    g_freq_offered_opts = NULL;
}

static void
release_prompt_user(void) {
    free(g_prompt.user);
    g_prompt.user = NULL;
}

static UiCtx
make_ctx(dsd_opts* opts, dsd_state* state) {
    /* The frame's published pair (issue #672, B9): the menu reads nothing else. */
    dsd_test_scan_labels_frame(opts, state);
    UiCtx ctx;
    ctx.opts = opts;
    ctx.state = state;
    return ctx;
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
expect_str(const char* tag, const char* got, const char* want) {
    if (strcmp(got, want) != 0) {
        DSD_FPRINTF(stderr, "%s: got '%s' want '%s'\n", tag, got, want);
        return 1;
    }
    return 0;
}

static int32_t
cmd_i32(void) {
    int32_t v = 0;
    assert(g_cmd.n >= sizeof v);
    DSD_MEMCPY(&v, g_cmd.data, sizeof v);
    return v;
}

static void
free_profile_ctx(ProfileSelCtx* pctx) {
    if (!pctx) {
        return;
    }
    if (pctx->names) {
        for (int i = 0; i < pctx->n; i++) {
            free((void*)pctx->names[i]);
        }
    }
    free((void*)pctx->labels);
    free((void*)pctx->names);
    free(pctx);
}

static void
free_pulse_ctx(PulseSelCtx* pctx) {
    if (!pctx) {
        return;
    }
    if (pctx->names) {
        for (int i = 0; i < pctx->n; i++) {
            free((void*)pctx->names[i]);
        }
    }
    if (pctx->bufs) {
        for (int i = 0; i < pctx->n; i++) {
            free(pctx->bufs[i]);
        }
    }
    free((void*)pctx->labels);
    free((void*)pctx->names);
    free((void*)pctx->bufs);
    free(pctx->too_long);
    free(pctx);
}

static int
capture_command(int cmd_id, const void* payload, size_t payload_sz) {
    g_cmd.id = cmd_id;
    g_cmd.n = payload_sz;
    if (payload_sz > sizeof(g_cmd.data)) {
        payload_sz = sizeof(g_cmd.data);
    }
    DSD_MEMSET(g_cmd.data, 0, sizeof g_cmd.data);
    if (payload && payload_sz > 0) {
        DSD_MEMCPY(g_cmd.data, payload, payload_sz);
    }
    g_cmd.calls++;
    return 0;
}

double
pwr_to_dB(double mean_power) { // NOLINT(misc-use-internal-linkage)
    if (mean_power <= 0.0) {
        return -120.0;
    }
    return 10.0 * log10(mean_power);
}

/* core's dsd_squelch_format(), for the squelch view the prompts read: off, or the level in dB. */
int
dsd_squelch_format(double mean_power, const char* unit, char* out,
                   size_t out_size) { // NOLINT(misc-use-internal-linkage)
    if (!out || out_size == 0U) {
        return -1;
    }
    if (dsd_squelch_is_off(mean_power)) {
        DSD_SNPRINTF(out, out_size, "%s", "off");
        return 0;
    }
    char db[32];
    (void)dsd_number_text(db, sizeof db, pwr_to_dB(mean_power), 0, 1, 0);
    DSD_SNPRINTF(out, out_size, "%s%s", db, unit ? unit : "");
    return 0;
}

/* The running stream the frontend metrics report: its demod rate, 0 for no stream. */
static int g_metrics_demod_rate_hz;

int
dsd_app_frontend_get_metrics_for_snapshot(const dsd_opts* opts, const dsd_state* state, dsd_frontend_metrics* out,
                                          unsigned int snr_fallbacks) { // NOLINT(misc-use-internal-linkage)
    (void)opts;
    (void)state;
    (void)snr_fallbacks;
    if (!out) {
        return -1;
    }
    DSD_MEMSET(out, 0, sizeof *out);
    out->stream_active = g_metrics_demod_rate_hz > 0 ? 1 : 0;
    out->demod_rate_hz = g_metrics_demod_rate_hz;
    return 0;
}

int
dsd_app_command_submit(int cmd_id, const void* payload, size_t size) {
    return capture_command(cmd_id, payload, size);
}

int
dsd_app_command_action(int cmd_id) {
    return capture_command(cmd_id, NULL, 0U);
}

int
dsd_app_command_call_action(int cmd_id, const dsd_app_call_action_payload* shown) {
    return capture_command(cmd_id, shown, sizeof *shown);
}

int
dsd_app_command_scan_action(int cmd_id, const dsd_app_scan_action_payload* shown) {
    return capture_command(cmd_id, shown, sizeof *shown);
}

int
dsd_app_command_set_i32(int cmd_id, int32_t value) {
    return capture_command(cmd_id, &value, sizeof value);
}

int
dsd_app_command_set_u8(int cmd_id, uint8_t value) {
    return capture_command(cmd_id, &value, sizeof value);
}

int
dsd_app_command_set_u32(int cmd_id, uint32_t value) {
    return capture_command(cmd_id, &value, sizeof value);
}

int
dsd_app_command_set_u64(int cmd_id, uint64_t value) {
    return capture_command(cmd_id, &value, sizeof value);
}

int
dsd_app_command_set_double(int cmd_id, double value) {
    return capture_command(cmd_id, &value, sizeof value);
}

int
dsd_app_command_set_float(int cmd_id, float value) {
    return capture_command(cmd_id, &value, sizeof value);
}

int
dsd_app_command_set_string(int cmd_id, const char* value) {
    return capture_command(cmd_id, value, value ? strlen(value) + 1U : 0U);
}

int
dsd_app_command_set_endpoint(int cmd_id, const char* host, int32_t port) {
    dsd_app_endpoint_payload payload = {0};
    DSD_SNPRINTF(payload.host, sizeof payload.host, "%s", host ? host : "");
    payload.port = port;
    return capture_command(cmd_id, &payload, sizeof payload);
}

int
dsd_app_command_set_p25_p2_params(const dsd_app_p25_p2_params_payload* payload) {
    return capture_command(DSD_APP_CMD_P25_P2_PARAMS_SET, payload, payload ? sizeof *payload : 0U);
}

int
dsd_app_command_set_hytera_key(const dsd_app_hytera_key_payload* payload) {
    return capture_command(DSD_APP_CMD_KEY_HYTERA_SET, payload, payload ? sizeof *payload : 0U);
}

int
dsd_app_command_set_aes_key(const dsd_app_aes_key_payload* payload) {
    return capture_command(DSD_APP_CMD_KEY_AES_SET, payload, payload ? sizeof *payload : 0U);
}

int
dsd_app_command_dsp_op(const dsd_app_dsp_payload* payload) {
    return capture_command(DSD_APP_CMD_DSP_OP, payload, payload ? sizeof *payload : 0U);
}

int
dsd_app_command_apply_config(const dsdneoUserConfig* config) {
    return capture_command(DSD_APP_CMD_CONFIG_APPLY, config, config ? sizeof *config : 0U);
}

int
dsd_app_command_set_tone_filter(int32_t mode, const char* list) {
    dsd_app_tone_filter_payload payload;
    DSD_MEMSET(&payload, 0, sizeof payload);
    payload.mode = mode;
    DSD_SNPRINTF(payload.list, sizeof payload.list, "%s", list ? list : "");
    return capture_command(DSD_APP_CMD_TONE_FILTER_SET, &payload, sizeof payload);
}

int
dsd_app_command_scan_row_edit(const dsd_app_scan_row_edit_payload* payload) {
    return capture_command(DSD_APP_CMD_SCAN_ROW_EDIT, payload, payload ? sizeof *payload : 0U);
}

int
dsd_app_command_scan_avoid_remove(const dsd_app_scan_avoid_remove_payload* payload) {
    return capture_command(DSD_APP_CMD_SCAN_AVOID_REMOVE, payload, payload ? sizeof *payload : 0U);
}

/* The -Y rows' avoid flags and names the avoided-channel list reads (issue #672); no row is avoided or named unless a
   test says so. */
static uint8_t g_lcn_avoided[8];
static const char* g_lcn_names[8];

const char*
dsd_state_trunk_lcn_name_get(const dsd_state* state, size_t index) { // NOLINT(misc-use-internal-linkage)
    (void)state;
    const char* name = index < sizeof g_lcn_names / sizeof g_lcn_names[0] ? g_lcn_names[index] : NULL;
    return name ? name : ""; /* as the store answers a row without one */
}

int
dsd_state_trunk_lcn_avoid_get(const dsd_state* state, size_t index) { // NOLINT(misc-use-internal-linkage)
    (void)state;
    return index < sizeof g_lcn_avoided ? g_lcn_avoided[index] : 0;
}

/* As scan_mode.c answers it: FM for nfm, AM for am. */
int
dsd_scan_mode_analog_kind(dsd_scan_mode mode) { // NOLINT(misc-use-internal-linkage)
    return mode == DSD_SCAN_MODE_NFM ? DSD_ANALOG_DEMOD_FM : (mode == DSD_SCAN_MODE_AM ? DSD_ANALOG_DEMOD_AM : -1);
}

int
dsd_app_command_set_tone_filter_mode(int32_t mode) {
    dsd_app_tone_filter_payload payload;
    DSD_MEMSET(&payload, 0, sizeof payload);
    payload.mode = mode;
    payload.keep_list = 1;
    return capture_command(DSD_APP_CMD_TONE_FILTER_SET, &payload, sizeof payload);
}

/* The picker opens on the mode in effect, so the readback is stubbed too. */
static dsdneoUserDecodeMode g_infer_mode = DSDCFG_MODE_AUTO;

dsdneoUserDecodeMode
dsd_infer_decode_mode_preset(const dsd_opts* opts) {
    (void)opts;
    return g_infer_mode;
}

/* The decoder-mode picker names its rows through the runtime; a per-mode string
   lets the test see which preset landed on which row. */
const char*
dsd_decode_mode_display_name(dsdneoUserDecodeMode mode) {
    static const char* const names[] = {"m0", "m1",  "m2",  "m3",  "m4",  "m5",  "m6",  "m7",  "m8",
                                        "m9", "m10", "m11", "m12", "m13", "m14", "m15", "m16", "m17"};
    const int i = (int)mode;
    return (i >= 0 && i < (int)(sizeof names / sizeof names[0])) ? names[i] : "m?";
}

/* The input rules the picker greys its rows by, as the runtime has them (dsd_decode_mode_runs_on_input()): AM needs an
   I/Q radio input, TETRA one or a symbol capture. */
int
dsd_decode_mode_runs_on_input(dsdneoUserDecodeMode mode, const dsd_opts* opts) {
    const int iq = opts && opts->audio_in_type == AUDIO_IN_RTL;
    const int symbols =
        opts && (opts->audio_in_type == AUDIO_IN_SYMBOL_BIN || opts->audio_in_type == AUDIO_IN_SYMBOL_FLT);
    if (mode == DSDCFG_MODE_AM) {
        return iq;
    }
    return mode == DSDCFG_MODE_TETRA ? (iq || symbols) : 1;
}

const char*
dsd_decode_mode_needs_iq_text(dsdneoUserDecodeMode mode) {
    return mode == DSDCFG_MODE_AM      ? DSD_DECODE_MODE_AM_NEEDS_IQ_TEXT
           : mode == DSDCFG_MODE_TETRA ? DSD_DECODE_MODE_TETRA_NEEDS_IQ_TEXT
                                       : NULL;
}

void ui_statusf(const char* fmt, ...) DSD_ATTR_FORMAT(printf, 1, 2);

void
ui_statusf(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    (void)DSD_VSNPRINTF(g_status, sizeof g_status, fmt, ap);
    va_end(ap);
}

void
ui_prompt_open_string_async(const char* title, const char* prefill, size_t cap, ui_prompt_string_done_fn on_done,
                            void* user) {
    DSD_SNPRINTF(g_prompt.title, sizeof g_prompt.title, "%s", title ? title : "");
    DSD_SNPRINTF(g_prompt.prefill, sizeof g_prompt.prefill, "%s", prefill ? prefill : "");
    g_prompt.prefill_null = prefill == NULL;
    g_prompt.cap = cap;
    g_prompt.user = user;
    g_prompt.str_cb = on_done;
    g_prompt.int_cb = NULL;
    g_prompt.double_cb = NULL;
    g_prompt.dispose = NULL;
    g_prompt.calls++;
}

void
ui_prompt_open_string_owned(const char* title, const char* prefill, size_t cap, ui_prompt_string_done_fn on_done,
                            void* user, ui_context_dispose_fn dispose) {
    ui_prompt_open_string_async(title, prefill, cap, on_done, user);
    g_prompt.dispose = dispose;
}

void
ui_prompt_open_secret_whole_async(const char* title, size_t cap, ui_prompt_string_done_fn on_done, void* user) {
    ui_prompt_open_string_async(title, NULL, cap, on_done, user);
    g_prompt.secret_whole = 1;
}

void
ui_help_open(const char* help) {
    DSD_SNPRINTF(g_help, sizeof g_help, "%s", help ? help : "");
    g_help_calls++;
}

/* The configured group file (menu_labels.c, tested there): the group import prompt starts at what it answers. */
static const char* g_configured_group_file = "";
static const void* g_configured_group_ctx;

const char*
menu_configured_group_file(const void* ctx) {
    g_configured_group_ctx = ctx;
    return g_configured_group_file;
}

bool
freq_entry_offered(const dsd_opts* opts) {
    g_freq_offered_opts = opts;
    return g_freq_offered != 0;
}

/* menu_actions.c routes the import items through the CSV picker; with no imports
   directory of matching files it prompts, so forward to the prompt stub to keep
   the existing "opens the path prompt" assertions honest. */
void
ui_csv_import_picker_open(const char* kind, const char* prompt_title, const char* prefill, size_t cap,
                          ui_prompt_string_done_fn on_done, void* user_ctx) {
    DSD_SNPRINTF(g_picker_kind, sizeof g_picker_kind, "%s", kind);
    ui_prompt_open_string_async(prompt_title, prefill, cap, on_done, user_ctx);
}

void
ui_prompt_open_int_async(const char* title, int initial, ui_prompt_int_done_fn cb, void* user) {
    DSD_SNPRINTF(g_prompt.title, sizeof g_prompt.title, "%s", title ? title : "");
    g_prompt.initial_int = initial;
    g_prompt.user = user;
    g_prompt.str_cb = NULL;
    g_prompt.int_cb = cb;
    g_prompt.double_cb = NULL;
    g_prompt.calls++;
}

void
ui_prompt_open_double_async(const char* title, double initial, ui_prompt_double_done_fn cb, void* user) {
    DSD_SNPRINTF(g_prompt.title, sizeof g_prompt.title, "%s", title ? title : "");
    g_prompt.initial_double = initial;
    g_prompt.user = user;
    g_prompt.str_cb = NULL;
    g_prompt.int_cb = NULL;
    g_prompt.double_cb = cb;
    g_prompt.calls++;
}

void
ui_chooser_start_at(const char* title, const char* const* items, int count, int initial_sel,
                    void (*on_done)(void*, int), void* user) {
    DSD_SNPRINTF(g_chooser.title, sizeof g_chooser.title, "%s", title ? title : "");
    g_chooser.n = count;
    g_chooser.initial_sel = initial_sel;
    for (int i = 0; i < count && i < (int)(sizeof g_chooser.labels / sizeof g_chooser.labels[0]); i++) {
        g_chooser.labels[i] = items[i];
    }
    g_chooser.user = user;
    g_chooser.on_done = on_done;
    g_chooser.dispose = NULL;
    g_chooser.calls++;
}

void
ui_chooser_start(const char* title, const char* const* items, int count, void (*on_done)(void*, int), void* user) {
    ui_chooser_start_at(title, items, count, 0, on_done, user);
}

void
ui_chooser_start_owned(const char* title, const char* const* items, int count, int initial_sel,
                       ui_chooser_done_fn on_done, void* user, ui_context_dispose_fn dispose) {
    if (g_chooser_start_fails) { /* as the real chooser does when it cannot copy its items: disposed, not shown */
        g_chooser_active = 0;
        if (dispose != NULL) {
            dispose(user);
        }
        return;
    }
    ui_chooser_start_at(title, items, count, initial_sel, on_done, user);
    g_chooser.dispose = dispose;
    g_chooser_active = 1;
}

int
ui_chooser_active(void) {
    return g_chooser_active;
}

const dsdneoRuntimeConfig*
dsd_neo_get_config(void) {
    return g_cfg_valid ? &g_cfg : NULL;
}

/* The analog width view's reading of the unset NFM default where the channel filter runs but the rate cannot realize
   the default: the legacy WIDE plan's passband, which no rate these cases run at falls back on. */
int
dsd_channel_lpf_legacy_wide_width_hz(int rate_hz) {
    (void)rate_hz;
    return 0;
}

const char*
dsd_user_config_default_path(void) {
    return g_default_config_path;
}

/* Where act_export_p25_bandplan() proposes to write; the real one resolves the
 * user's imports directory. */
static const char* g_imports_dir = "/imports";

const char*
dsd_user_imports_dir(void) {
    return g_imports_dir;
}

int
dsd_app_config_save(const char* path, const dsd_opts* opts, const dsd_state* state, int adopt_autosave) {
    g_save_calls++;
    DSD_SNPRINTF(g_save_path, sizeof g_save_path, "%s", path ? path : "");
    g_save_opts = opts;
    g_save_state = state;
    g_save_adopt = adopt_autosave;
    return g_save_rc;
}

int
dsd_app_config_list_profiles(const char* path, const char** names, char* names_buf, size_t names_buf_size,
                             int max_names, int* out_omitted) {
    DSD_SNPRINTF(g_list_profiles_path, sizeof g_list_profiles_path, "%s", path ? path : "");
    if (out_omitted != NULL) {
        *out_omitted = g_list_profiles_rc > 0 ? g_list_profiles_omitted : 0;
    }
    if (g_list_profiles_rc <= 0) {
        return g_list_profiles_rc;
    }
    assert(names_buf_size >= 16);
    assert(max_names >= 2);
    DSD_SNPRINTF(names_buf, names_buf_size, "base");
    DSD_SNPRINTF(names_buf + 8, names_buf_size - 8, "mobile");
    names[0] = names_buf;
    names[1] = names_buf + 8;
    return 2;
}

/* The terminal's toggles override a variable for the session only (#782). */
int
dsd_env_set(dsd_env_layer layer, const char* name, const char* value) {
    assert(layer == DSD_ENV_LAYER_SESSION);
    DSD_SNPRINTF(g_env_name, sizeof g_env_name, "%s", name ? name : "");
    DSD_SNPRINTF(g_env_value, sizeof g_env_value, "%s", value ? value : "");
    return 0;
}

double
env_get_double(const char* name, double defv) {
    (void)name;
    (void)defv;
    return g_env_double_value;
}

int
env_reparse_runtime_cfg(void) {
    g_reparse_calls++;
    return g_reparse_rc;
}

int
dsd_audio_enumerate_devices(dsd_audio_device* inputs, dsd_audio_device* outputs, int max_count) {
    if (g_audio_enum_rc < 0) {
        return g_audio_enum_rc;
    }
    /* Every entry past the devices found is zeroed, as each backend does: the chooser stops at the first one not
       initialized, and its arrays are uninitialized stack (which MSVC's debug build fills with nonzero bytes). */
    const size_t known = max_count > 1 ? 2U : (size_t)(max_count > 0);
    g_audio_enum_asked = (inputs != NULL ? 1 : 0) | (outputs != NULL ? 2 : 0);
    if (inputs != NULL && max_count > 0) {
        DSD_MEMSET(inputs, 0, (size_t)max_count * sizeof(dsd_audio_device));
        DSD_MEMCPY(inputs, g_audio_inputs, known * sizeof(dsd_audio_device));
    }
    if (outputs != NULL && max_count > 0) {
        DSD_MEMSET(outputs, 0, (size_t)max_count * sizeof(dsd_audio_device));
        DSD_MEMCPY(outputs, g_audio_outputs, known * sizeof(dsd_audio_device));
    }
    return 0;
}

/* The input spec formatter the device prompt opens with logs through this; nothing here reads the log. */
void
dsd_neo_log_write(dsd_neo_log_level_t level, const char* format, ...) {
    (void)level;
    (void)format;
}

/* The RTL rows hand their prompt results to these; the rows themselves are what
 * is under test, so the callbacks only have to exist. */
void
cb_rtl_dev_text(void* u, const char* text) {
    (void)u;
    (void)text;
}

void
cb_rtl_freq_text(void* u, const char* text) {
    (void)u;
    (void)text;
}

void
cb_rtl_gain(void* u, int ok, int g) {
    (void)u;
    (void)ok;
    (void)g;
}

void
cb_rtl_ppm(void* u, int ok, int p) {
    (void)u;
    (void)ok;
    (void)p;
}

void
cb_rtl_bw(void* u, int ok, int bw) {
    (void)u;
    (void)ok;
    (void)bw;
}

void
cb_rtl_sql(void* u, int ok, double dB) {
    (void)u;
    (void)ok;
    (void)dB;
}

void
cb_rtl_sql_text(void* u, const char* text) {
    (void)u;
    (void)text;
}

void
cb_rtl_vol(void* u, int ok, int m) {
    (void)u;
    (void)ok;
    (void)m;
}

void
cb_event_log_set(void* v, const char* path) {
    (void)v;
    (void)path;
}

void
cb_static_wav(void* v, const char* path) {
    (void)v;
    (void)path;
}

void
cb_raw_wav(void* v, const char* path) {
    (void)v;
    (void)path;
}

void
cb_dsp_out(void* v, const char* name) {
    (void)v;
    (void)name;
}

void
cb_config_load(void* v, const char* path) {
    (void)v;
    (void)path;
}

void
cb_config_save_as(void* v, const char* path) {
    (void)v;
    (void)path;
}

void
chooser_done_config_profile(void* u, int sel) {
    (void)u;
    (void)sel;
}

/* menu_callbacks.c's disposes, which the openers hand their owned choosers and prompts (issue #672, B8). */
void
config_profile_ctx_dispose(void* u) {
    free_profile_ctx((ProfileSelCtx*)u);
}

void
pulse_sel_ctx_dispose(void* u) {
    free_pulse_ctx((PulseSelCtx*)u);
}

void
env_edit_ctx_dispose(void* u) {
    free(u);
}

void
cb_setmod_bw(void* v, int ok, int bw) {
    (void)v;
    (void)ok;
    (void)bw;
}

void
cb_scan_voice_qualify(void* v, int ok, int ms) {
    (void)v;
    (void)ok;
    (void)ms;
}

void
cb_scan_voice_hold(void* v, int ok, int ms) {
    (void)v;
    (void)ok;
    (void)ms;
}

void
cb_analog_record_max_gap(void* v, int ok, int ms) {
    (void)v;
    (void)ok;
    (void)ms;
}

void
cb_analog_record_preroll(void* v, int ok, int ms) {
    (void)v;
    (void)ok;
    (void)ms;
}

void
cb_import_chan(void* v, const char* p) {
    (void)v;
    (void)p;
}

void
cb_import_group(void* v, const char* p) {
    (void)v;
    (void)p;
}

void
cb_import_src(void* v, const char* p) {
    (void)v;
    (void)p;
}

void
cb_import_p25_bandplan(void* v, const char* p) {
    (void)v;
    (void)p;
}

void
cb_export_p25_bandplan(void* v, const char* p) {
    (void)v;
    (void)p;
}

void
cb_tg_hold(void* v, int ok, int tg) {
    (void)v;
    (void)ok;
    (void)tg;
}

void
cb_hangtime(void* v, int ok, double s) {
    (void)v;
    (void)ok;
    (void)s;
}

void
cb_slot_pref(void* v, int ok, int p) {
    (void)v;
    (void)ok;
    (void)p;
}

void
cb_keys_dec(void* v, const char* p) {
    (void)v;
    (void)p;
}

void
cb_keys_hex(void* v, const char* p) {
    (void)v;
    (void)p;
}

void
cb_rr_account_user(void* v, const char* text) {
    (void)v;
    (void)text;
}

void
cb_rr_account_key(void* v, const char* text) {
    (void)v;
    (void)text;
}

void
rr_panel_open_import(const dsd_opts* opts, const dsd_state* state) {
    (void)opts;
    (void)state;
}

void
rr_panel_open_library(const dsd_opts* opts, const dsd_state* state) {
    (void)opts;
    (void)state;
}

/* The Scan lists modal (issue #697; UI_SCAN_LIST_MODAL covers it): whether it opens, and on which pair. */
static int g_scan_list_modal_opens = 1;
static int g_scan_list_modal_open_calls;
static const dsd_opts* g_scan_list_modal_opts;
static const dsd_state* g_scan_list_modal_state;

int
scan_list_modal_open(const dsd_opts* opts, const dsd_state* state) {
    g_scan_list_modal_open_calls++;
    g_scan_list_modal_opts = opts;
    g_scan_list_modal_state = state;
    return g_scan_list_modal_opens;
}

void
cb_tyt_ap(void* v, const char* s) {
    (void)v;
    (void)s;
}

void
cb_retevis_rc2(void* v, const char* s) {
    (void)v;
    (void)s;
}

void
cb_tyt_ep(void* v, const char* s) {
    (void)v;
    (void)s;
}

void
cb_ken_scr(void* v, const char* s) {
    (void)v;
    (void)s;
}

void
cb_anytone_bp(void* v, const char* s) {
    (void)v;
    (void)s;
}

void
cb_xor_ks(void* v, const char* s) {
    (void)v;
    (void)s;
}

void
cb_p2_step(void* u, const char* text) {
    (void)u;
    (void)text;
}

void
cb_input_warn(void* v, int ok, double thr) {
    (void)v;
    (void)ok;
    (void)thr;
}

void
cb_audio_lpf(void* v, int ok, int hz) {
    (void)v;
    (void)ok;
    (void)hz;
}

void
cb_env_edit_name(void* u, const char* name) {
    (void)u;
    (void)name;
}

void
cb_auto_ppm_snr(void* v, int ok, double d) {
    (void)v;
    (void)ok;
    (void)d;
}

void
cb_auto_ppm_pwr(void* v, int ok, double d) {
    (void)v;
    (void)ok;
    (void)d;
}

void
cb_tcp_prebuf(void* v, int ok, int ms) {
    (void)v;
    (void)ok;
    (void)ms;
}

void
cb_tcp_rcvbuf(void* v, int ok, int sz) {
    (void)v;
    (void)ok;
    (void)sz;
}

void
cb_tcp_rcvtimeo(void* v, int ok, int ms) {
    (void)v;
    (void)ok;
    (void)ms;
}

void
cb_io_save_symbol_capture(void* v, const char* path) {
    (void)v;
    (void)path;
}

void
chooser_done_pulse_out(void* u, int sel) {
    (void)u;
    (void)sel;
}

void
chooser_done_pulse_in(void* u, int sel) {
    (void)u;
    (void)sel;
}

void
cb_udp_out_host(void* u, const char* host) {
    (void)u;
    (void)host;
}

void
cb_tcp_host(void* u, const char* host) {
    (void)u;
    (void)host;
}

void
cb_gain_dig(void* u, int ok, double g) {
    (void)u;
    (void)ok;
    (void)g;
}

void
cb_gain_ana(void* u, int ok, double g) {
    (void)u;
    (void)ok;
    (void)g;
}

void
cb_input_vol(void* u, int ok, int m) {
    (void)u;
    (void)ok;
    (void)m;
}

void
cb_rig_host(void* u, const char* host) {
    (void)u;
    (void)host;
}

void
cb_switch_to_wav(void* v, const char* path) {
    (void)v;
    (void)path;
}

void
cb_switch_to_symbol(void* v, const char* path) {
    (void)v;
    (void)path;
}

void
cb_udp_in_addr(void* u, const char* addr) {
    (void)u;
    (void)addr;
}

void
cb_key_basic(void* v, int ok, int val) {
    (void)v;
    (void)ok;
    (void)val;
}

void
cb_hytera_step(void* u, const char* text) {
    (void)u;
    (void)text;
}

void
cb_key_scrambler(void* v, int ok, int val) {
    (void)v;
    (void)ok;
    (void)val;
}

void
cb_key_rc4des(void* v, const char* text) {
    (void)v;
    (void)text;
}

void
cb_aes_step(void* u, const char* text) {
    (void)u;
    (void)text;
}

void
cb_lr_custom(void* v, const char* path) {
    (void)v;
    (void)path;
}

void
cb_m17_user_data(void* u, const char* text) {
    (void)u;
    (void)text;
}

void
cb_set_p25_num(void* u, int ok, double val) {
    (void)u;
    (void)ok;
    (void)val;
}

static int
test_simple_commands_and_prompts(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    DSD_SNPRINTF(opts.event_out_file, sizeof opts.event_out_file, "events.log");
    DSD_SNPRINTF(opts.wav_out_file, sizeof opts.wav_out_file, "static.wav");
    DSD_SNPRINTF(opts.dsp_out_file, sizeof opts.dsp_out_file, "dsp");
    opts.setmod_bw = 12500;
    opts.slot_preference = 1;
    opts.slot1_on = 1;
    state.tg_hold = 1234;
    static UiCtx ctx;
    ctx = make_ctx(&opts, &state);

    reset_capture();
    act_toggle_invert(NULL);
    rc |= expect_int("invert command", g_cmd.id, DSD_APP_CMD_INVERT_TOGGLE);
    act_exit(NULL);
    rc |= expect_int("exit command", g_cmd.id, DSD_APP_CMD_QUIT);

    reset_capture();
    act_event_log_set(&ctx);
    rc |= expect_str("event prompt title", g_prompt.title, "Event log filename");
    rc |= expect_str("event prompt prefill", g_prompt.prefill, "events.log");
    rc |= expect_int("event prompt cap", (int)g_prompt.cap, 1024);

    reset_capture();
    act_static_wav(&ctx);
    rc |= expect_str("static wav prompt", g_prompt.prefill, "static.wav");

    reset_capture();
    act_dsp_out(&ctx);
    rc |= expect_str("dsp prompt", g_prompt.prefill, "dsp");
    rc |= expect_int("dsp prompt cap", (int)g_prompt.cap, 256);

    reset_capture();
    act_setmod_bw(&ctx);
    rc |= expect_str("setmod prompt", g_prompt.title, "Setmod BW (Hz)");
    rc |= expect_int("setmod initial", g_prompt.initial_int, 12500);

    reset_capture();
    act_tg_hold(&ctx);
    rc |= expect_int("tg hold initial", g_prompt.initial_int, 1234);

    reset_capture();
    act_slot_pref(&ctx);
    rc |= expect_int("slot pref initial", g_prompt.initial_int, 2);

    /* The analog pause hold (issues #756 and #667): the prompt opens on the value in force, as stored. */
    reset_capture();
    opts.analog_record_max_gap_ms = 2000;
    act_analog_record_max_gap(&ctx);
    rc |= expect_str("analog pause hold prompt", g_prompt.title, "Analog pause hold (ms, 0 = off)");
    rc |= expect_int("analog pause hold initial", g_prompt.initial_int, 2000);
    rc |= expect_int("analog pause hold callback", g_prompt.int_cb == cb_analog_record_max_gap, 1);

    /* The NFM pre-roll (issue #668): the prompt opens on the value in force. */
    reset_capture();
    opts.analog_record_preroll_ms = 350;
    act_analog_record_preroll(&ctx);
    rc |= expect_str("nfm pre-roll prompt", g_prompt.title, "NFM pre-roll (ms, 0 = off)");
    rc |= expect_int("nfm pre-roll initial", g_prompt.initial_int, 350);
    rc |= expect_int("nfm pre-roll callback", g_prompt.int_cb == cb_analog_record_preroll, 1);

    return rc;
}

static int
test_p25_bandplan_actions(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    static UiCtx ctx;
    ctx = make_ctx(&opts, &state);

    // Import goes through the CSV picker (no band-plan sidecar kind yet, so it
    // lands on the path prompt) and hands the path to the band plan callback.
    reset_capture();
    act_import_p25_bandplan(&ctx);
    rc |= expect_int("bandplan import prompts once", g_prompt.calls, 1);
    rc |= expect_str("bandplan import prompt title", g_prompt.title, "P25 band plan CSV");
    rc |= expect_int("bandplan import prompt cap", (int)g_prompt.cap, 1024);
    rc |= expect_int("bandplan import prompt callback", g_prompt.str_cb == cb_import_p25_bandplan, 1);

    // Export defaults to a file named after the system on air...
    state.p2_wacn = 0xBEE00ULL;
    state.p2_sysid = 0x123ULL;
    reset_capture();
    act_export_p25_bandplan(&ctx);
    rc |= expect_str("bandplan export prompt title", g_prompt.title, "Export P25 band plan to path");
    rc |=
        expect_str("bandplan export default names the system", g_prompt.prefill, "/imports/p25_bandplan_BEE00_123.csv");
    rc |= expect_int("bandplan export prompt cap", (int)g_prompt.cap, 1024);
    rc |= expect_int("bandplan export prompt callback", g_prompt.str_cb == cb_export_p25_bandplan, 1);

    // ...but not under trunk scan, where the export merges every target's tables...
    opts.trunk_scan_enabled = 1;
    reset_capture();
    act_export_p25_bandplan(&ctx);
    rc |= expect_str("bandplan export default under trunk scan", g_prompt.prefill, "/imports/p25_bandplan.csv");
    opts.trunk_scan_enabled = 0;

    // ...nor before the identity is known.
    state.p2_wacn = 0ULL;
    reset_capture();
    act_export_p25_bandplan(&ctx);
    rc |= expect_str("bandplan export default without identity", g_prompt.prefill, "/imports/p25_bandplan.csv");

    // No imports directory: a bare file name rather than "/p25_bandplan.csv".
    g_imports_dir = NULL;
    reset_capture();
    act_export_p25_bandplan(&ctx);
    rc |= expect_str("bandplan export default without imports dir", g_prompt.prefill, "p25_bandplan.csv");
    g_imports_dir = "/imports";

    return rc;
}

static int
test_config_profile_and_env_actions(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    static UiCtx ctx;
    ctx = make_ctx(&opts, &state);

    reset_capture();
    DSD_SNPRINTF(state.config_autosave_path, sizeof state.config_autosave_path, "/tmp/current.toml");
    act_config_load(&ctx);
    rc |= expect_str("config load uses autosave", g_prompt.prefill, "/tmp/current.toml");
    rc |= expect_int("config load prompt cap", (int)g_prompt.cap, 1024);

    /* Issue #1024: a config path as long as the session keeps (1023 bytes) is offered whole; a 512-byte prompt cut it,
       and Enter loaded another file. */
    reset_capture();
    char long_path[sizeof state.config_autosave_path];
    DSD_MEMSET(long_path, 'd', sizeof long_path - 1U);
    long_path[0] = '/';
    long_path[sizeof long_path - 1U] = '\0';
    DSD_SNPRINTF(state.config_autosave_path, sizeof state.config_autosave_path, "%s", long_path);
    act_config_load(&ctx);
    rc |= expect_int("config load offers a long path whole", (int)strlen(g_prompt.prefill), (int)strlen(long_path));
    DSD_SNPRINTF(state.config_autosave_path, sizeof state.config_autosave_path, "/tmp/current.toml");

    /* Issue #672 (B18): the service writes the frame's published pair (the menu's context, B9) to the session's
       autosave file, which stays the autosave (no metadata change). */
    reset_capture();
    act_config_save_current(&ctx);
    rc |= expect_int("save current asks the service once", g_save_calls, 1);
    rc |= expect_str("save current path", g_save_path, "/tmp/current.toml");
    rc |= expect_int("save current writes the frame's options", g_save_opts == &opts, 1);
    rc |= expect_int("save current writes the frame's state", g_save_state == &state, 1);
    rc |= expect_int("save current keeps the autosave", g_save_adopt, 0);
    rc |= expect_str("save current status", g_status, "Config saved to /tmp/current.toml");

    reset_capture();
    g_list_profiles_rc = 2;
    act_config_load_profile(&ctx);
    rc |= expect_str("profile list reads the autosave file", g_list_profiles_path, "/tmp/current.toml");
    rc |= expect_str("profile chooser title", g_chooser.title, "Load Profile");
    rc |= expect_int("profile chooser count", g_chooser.n, 2);
    rc |= expect_str("profile label zero", g_chooser.labels[0], "base");
    /* Issue #672 (B8): the chooser owns the context and its labels, and frees them through the profile dispose. */
    rc |= expect_int("profile chooser owns its context", g_chooser.dispose == config_profile_ctx_dispose, 1);
    rc |= expect_str("a whole list says nothing more", g_status, "");
    g_chooser.dispose(g_chooser.user);

    /* Issue #1043: a list the chooser could not hold whole says how many it left out, in the chooser's one status row
       (no prefix), whole on a 32-column terminal (a 26-column body) for any count. */
    static const struct {
        int omitted;
        const char* says;
    } more[] = {{1, "1 more not shown"}, {8, "8 more not shown"}, {2147483647, "2147483647 more not shown"}};

    for (size_t i = 0; i < sizeof more / sizeof more[0]; i++) {
        reset_capture();
        g_list_profiles_rc = 2;
        g_list_profiles_omitted = more[i].omitted;
        act_config_load_profile(&ctx);
        rc |= expect_int("a cut list still opens the chooser", g_chooser.n, 2);
        rc |= expect_str("a cut list says so", g_status, more[i].says);
        UiTextSlice row[1];
        size_t consumed = 0;
        (void)ui_text_wrap(g_status, 26, 1, row, &consumed);
        rc |= expect_int("the note fits the chooser's status row", consumed == strlen(g_status), 1);
        g_chooser.dispose(g_chooser.user);
    }
    /* A chooser that did not open: no note about a list nobody sees. */
    reset_capture();
    g_list_profiles_rc = 2;
    g_list_profiles_omitted = 8;
    g_chooser_start_fails = 1;
    act_config_load_profile(&ctx);
    rc |= expect_int("a chooser that did not open says nothing more", strstr(g_status, "more not shown") == NULL, 1);

    /* Issue #672 (B10): the re-parse is handed to the decoder (env_reparse_runtime_cfg() submits it; UI_MENU_ENV pins
       that). That the menu writes no options is a compile-time fact: the re-parse takes none and the context is
       read-only. */
    reset_capture();
    g_cfg.deemph_mode = DSD_NEO_DEEMPH_OFF;
    act_deemph_cycle(&ctx);
    rc |= expect_str("deemph env", g_env_name, "DSD_NEO_DEEMPH");
    rc |= expect_str("deemph value", g_env_value, "50");
    rc |= expect_int("deemph reparse", g_reparse_calls, 1);

    reset_capture();
    opts.audio_in_type = AUDIO_IN_RTL;
    g_cfg.tcp_waitall_enable = 1;
    act_tcp_waitall(&ctx);
    rc |= expect_str("tcp waitall env", g_env_name, "DSD_NEO_TCP_WAITALL");
    rc |= expect_str("tcp waitall value", g_env_value, "0");
    rc |= expect_int("tcp waitall restart", g_cmd.id, DSD_APP_CMD_RTL_RESTART);

    /* A toggle whose re-parse cannot publish says so: the config in force is still the earlier one. */
    reset_capture();
    g_reparse_rc = -1;
    act_rt_sched(&ctx);
    rc |= expect_int("rt sched reparse", g_reparse_calls, 1);
    rc |= expect_str("rt sched unpublished status", g_status, "Not applied (out of memory)");
    {
        /* It fits the menu's two status rows at the narrowest menu (45 columns each after the border; UI_MENU_ENV). */
        char line[288];
        DSD_SNPRINTF(line, sizeof line, "Status: %s", g_status);
        UiTextSlice rows[2];
        size_t consumed = 0;
        (void)ui_text_wrap(line, 45, 2, rows, &consumed);
        rc |= expect_int("rt sched unpublished status fits", consumed == strlen(line), 1);
    }

    /* Issue #1037 (review): a WAITALL toggle whose publication fails restarts nothing: the restart re-reads the
       environment, so it would apply what was just said not to be, and stop an I/Q capture for it. */
    reset_capture();
    opts.audio_in_type = AUDIO_IN_RTL;
    g_cfg.tcp_waitall_enable = 1;
    g_reparse_rc = -1;
    act_tcp_waitall(&ctx);
    rc |= expect_int("tcp waitall unpublished reparse", g_reparse_calls, 1);
    rc |= expect_int("tcp waitall unpublished: no restart", g_cmd.calls, 0);
    rc |= expect_str("tcp waitall unpublished status", g_status, "Not applied (out of memory)");

    return rc;
}

static int
test_io_actions_and_choosers(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    DSD_SNPRINTF(opts.udp_hostname, sizeof opts.udp_hostname, "239.1.2.3");
    DSD_SNPRINTF(opts.tcp_hostname, sizeof opts.tcp_hostname, "tcp.local");
    DSD_SNPRINTF(opts.rigctlhostname, sizeof opts.rigctlhostname, "rig.local");
    DSD_SNPRINTF(opts.pa_output_idx, sizeof opts.pa_output_idx, "pulse0");
    opts.input_volume_multiplier = 16;
    static UiCtx ctx;
    ctx = make_ctx(&opts, &state);

    reset_capture();
    io_select_call_alert_events(&ctx);
    rc |= expect_str("call alert chooser", g_chooser.title, "Call Alert Events");
    rc |= expect_int("call alert choice count", g_chooser.n, 8);
    assert(g_chooser.on_done != NULL);
    g_chooser.on_done(g_chooser.user, 7);
    rc |= expect_int("call alert command", g_cmd.id, DSD_APP_CMD_CALL_ALERT_EVENTS_SET);
    rc |= expect_int("call alert all mask", g_cmd.data[0], DSD_CALL_ALERT_EVENT_ALL);

    reset_capture();
    opts.dmr_stereo_wav = 0;
    opts.wav_out_f = NULL;
    io_enable_per_call_wav(&ctx);
    rc |= expect_int("per-call wav inactive toggle command", g_cmd.id, DSD_APP_CMD_WAV_TOGGLE);
    rc |= expect_int("per-call wav inactive toggle leaves flag", opts.dmr_stereo_wav, 0);

    reset_capture();
    opts.dmr_stereo_wav = 1;
    opts.wav_out_f = (SNDFILE*)0x1;
    io_enable_per_call_wav(&ctx);
    rc |= expect_int("per-call wav active toggle command", g_cmd.id, DSD_APP_CMD_WAV_TOGGLE);
    rc |= expect_int("per-call wav active toggle leaves flag", opts.dmr_stereo_wav, 1);

    reset_capture();
    g_audio_outputs[0].initialized = 1;
    g_audio_outputs[0].index = 3;
    DSD_SNPRINTF(g_audio_outputs[0].name, sizeof g_audio_outputs[0].name, "out0");
    DSD_SNPRINTF(g_audio_outputs[0].description, sizeof g_audio_outputs[0].description, "Output Zero");
    io_set_pulse_out(&ctx);
    assert(g_audio_enum_asked == 2); /* a list not needed cannot fail the one that is */
    rc |= expect_str("pulse out chooser", g_chooser.title, "Select Pulse Output");
    rc |= expect_int("pulse out count", g_chooser.n, 1);
    rc |= expect_int("pulse out label has index", strstr(g_chooser.labels[0], "[3] out0") != NULL, 1);
    rc |= expect_int("pulse out chooser owns its context", g_chooser.dispose == pulse_sel_ctx_dispose, 1);
    g_chooser.dispose(g_chooser.user);

    /* Issue #947 B1: a device whose name the backend could not hand over whole is listed, marked, with no name to
       open it by; the others keep theirs. */
    reset_capture();
    g_audio_inputs[0].initialized = 1;
    g_audio_inputs[0].index = 4;
    g_audio_inputs[0].name[0] = '\0';
    g_audio_inputs[0].name_too_long = 1;
    DSD_SNPRINTF(g_audio_inputs[0].description, sizeof g_audio_inputs[0].description, "Long Receiver");
    g_audio_inputs[1].initialized = 1;
    g_audio_inputs[1].index = 5;
    DSD_SNPRINTF(g_audio_inputs[1].name, sizeof g_audio_inputs[1].name, "in1");
    DSD_SNPRINTF(g_audio_inputs[1].description, sizeof g_audio_inputs[1].description, "Input One");
    io_set_pulse_in(&ctx);
    assert(g_audio_enum_asked == 1);
    rc |= expect_int("pulse in count", g_chooser.n, 2);
    rc |= expect_str("too-long name marked", g_chooser.labels[0], "[4] Long Receiver (name too long to open)");
    rc |= expect_int("other device listed", strstr(g_chooser.labels[1], "[5] in1") != NULL, 1);
    const PulseSelCtx* listed = (const PulseSelCtx*)g_chooser.user;
    rc |= expect_int("too-long name has no name to open", listed->names[0] == NULL, 1);
    rc |= expect_int("too-long name marked as such",
                     listed->too_long != NULL && listed->too_long[0] == 1U && listed->too_long[1] == 0U, 1);
    rc |= expect_str("other device keeps its name", listed->names[1], "in1");
    g_chooser.dispose(g_chooser.user);
    DSD_MEMSET(g_audio_inputs, 0, sizeof g_audio_inputs);

    reset_capture();
    io_set_udp_out(&ctx);
    rc |= expect_str("udp out prompt prefill", g_prompt.prefill, "239.1.2.3");
    release_prompt_user();

    reset_capture();
    io_tcp_direct_link(&ctx);
    rc |= expect_str("tcp prompt prefill", g_prompt.prefill, "tcp.local");
    release_prompt_user();

    reset_capture();
    io_rigctl_config(&ctx);
    rc |= expect_str("rig prompt prefill", g_prompt.prefill, "rig.local");
    release_prompt_user();

    reset_capture();
    switch_out_pulse(&ctx);
    rc |= expect_int("pulse out command", g_cmd.id, DSD_APP_CMD_PULSE_OUT_SET);
    rc |= expect_str("pulse out payload", (const char*)g_cmd.data, "pulse0");

    return rc;
}

static int
test_key_lrrp_and_display_actions(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    DSD_SNPRINTF(state.m17dat, sizeof state.m17dat, "1,N0CALL,N1CALL");
    state.p2_wacn = 0xABCDE;
    static UiCtx ctx;
    ctx = make_ctx(&opts, &state);

    reset_capture();
    key_basic(&ctx);
    rc |= expect_str("basic key prompt", g_prompt.title, "Basic Privacy Key Number (DEC)");

    reset_capture();
    key_hytera(&ctx);
    rc |= expect_str("hytera prompt", g_prompt.title, "Hytera Privacy Key 1 (HEX)");
    release_prompt_user();

    reset_capture();
    key_aes(&ctx);
    rc |= expect_str("aes prompt", g_prompt.title, "AES Segment 1 (HEX) or 0");
    release_prompt_user();

    reset_capture();
    act_p2_params(&ctx);
    rc |= expect_str("p2 prompt prefill", g_prompt.prefill, "ABCDE");
    release_prompt_user();

    reset_capture();
    lr_home(&ctx);
    rc |= expect_int("lrrp home command", g_cmd.id, DSD_APP_CMD_LRRP_SET_HOME);

    reset_capture();
    act_m17_user_data(&ctx);
    rc |= expect_str("m17 prefill", g_prompt.prefill, "1,N0CALL,N1CALL");
    release_prompt_user();

    reset_capture();
    act_toggle_ui_p25_neighbors(&ctx);
    rc |= expect_int("ui neighbors command", g_cmd.id, DSD_APP_CMD_UI_SHOW_P25_NEIGHBORS_TOGGLE);

    reset_capture();
    act_toggle_ui_p25_metrics(&ctx);
    rc |= expect_int("ui metrics command", g_cmd.id, DSD_APP_CMD_UI_SHOW_P25_METRICS_TOGGLE);

    reset_capture();
    act_toggle_ui_p25_affil(&ctx);
    rc |= expect_int("ui affiliation command", g_cmd.id, DSD_APP_CMD_UI_SHOW_P25_AFFIL_TOGGLE);

    reset_capture();
    act_toggle_ui_p25_ga(&ctx);
    rc |= expect_int("ui grant activity command", g_cmd.id, DSD_APP_CMD_P25_GA_TOGGLE);

    reset_capture();
    act_toggle_ui_p25_iden(&ctx);
    rc |= expect_int("ui iden command", g_cmd.id, DSD_APP_CMD_UI_SHOW_P25_IDEN_TOGGLE);

    reset_capture();
    act_toggle_ui_p25_ccc(&ctx);
    rc |= expect_int("ui ccc command", g_cmd.id, DSD_APP_CMD_UI_SHOW_P25_CCC_TOGGLE);

    reset_capture();
    act_toggle_ui_channels(&ctx);
    rc |= expect_int("ui channels command", g_cmd.id, DSD_APP_CMD_UI_SHOW_CHANNELS_TOGGLE);

    reset_capture();
    act_toggle_ui_unit_activity(&ctx);
    rc |= expect_int("ui unit activity command", g_cmd.id, DSD_APP_CMD_UI_SHOW_UNIT_ACTIVITY_TOGGLE);

    reset_capture();
    act_toggle_ui_compact(&ctx);
    rc |= expect_int("ui compact command", g_cmd.id, DSD_APP_CMD_TOGGLE_COMPACT);

    reset_capture();
    act_toggle_ui_p25_callsign(&ctx);
    rc |= expect_int("ui callsign command", g_cmd.id, DSD_APP_CMD_UI_SHOW_P25_CALLSIGN_TOGGLE);

    reset_capture();
    switch_to_pulse(&ctx);
    rc |= expect_int("switch pulse command", g_cmd.id, DSD_APP_CMD_INPUT_SET_PULSE);

    reset_capture();
    switch_to_udp(&ctx);
    rc |= expect_str("udp input default", g_prompt.prefill, "127.0.0.1");
    release_prompt_user();

    return rc;
}

static int
test_additional_prompt_and_toggle_actions(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    DSD_SNPRINTF(opts.wav_out_file_raw, sizeof opts.wav_out_file_raw, "raw.wav");
    opts.trunk_hangtime = 2.75;
    opts.input_warn_db = -37.5;
    static UiCtx ctx;
    ctx = make_ctx(&opts, &state);

    reset_capture();
    act_toggle_payload(NULL);
    rc |= expect_int("payload toggle command", g_cmd.id, DSD_APP_CMD_PAYLOAD_TOGGLE);

    reset_capture();
    act_reset_eh(NULL);
    rc |= expect_int("event history reset command", g_cmd.id, DSD_APP_CMD_EH_RESET);

    reset_capture();
    act_event_log_disable(NULL);
    rc |= expect_int("event log disable command", g_cmd.id, DSD_APP_CMD_EVENT_LOG_DISABLE);

    reset_capture();
    act_raw_wav(&ctx);
    rc |= expect_str("raw wav prompt title", g_prompt.title, "Raw WAV filename");
    rc |= expect_str("raw wav prompt prefill", g_prompt.prefill, "raw.wav");

    reset_capture();
    act_import_chan(&ctx);
    rc |= expect_str("channel import prompt", g_prompt.title, "Channel map CSV");
    rc |= expect_int("channel import cap", (int)g_prompt.cap, 1024);

    reset_capture();
    act_import_src(&ctx);
    rc |= expect_str("source picker kind", g_picker_kind, "src");
    rc |= expect_int("source picker callback", g_prompt.str_cb == cb_import_src, 1);
    rc |= expect_int("source picker context", g_prompt.user == &ctx, 1);
    rc |= expect_str("source import prompt", g_prompt.title, "Source ID list CSV");
    rc |= expect_int("source import cap", (int)g_prompt.cap, 1024);

    reset_capture();
    act_import_group(&ctx);
    rc |= expect_str("group import prompt", g_prompt.title, "Group list CSV");
    rc |= expect_str("group import prompt starts empty without a list", g_prompt.prefill, "");

    /* Discussion #748: the prompt starts at the configured group file, the frame's (menu_configured_group_file()). */
    g_configured_group_file = "C:\\lists\\groups.csv";
    reset_capture();
    act_import_group(&ctx);
    rc |= expect_str("group import prompt starts at the list's file", g_prompt.prefill, "C:\\lists\\groups.csv");
    rc |= expect_int("group import asks the frame's context", g_configured_group_ctx == &ctx, 1);
    g_configured_group_file = "";

    /* The reload row posts the command alone: the decoder resolves the file. */
    reset_capture();
    act_group_list_reload(&ctx);
    rc |= expect_int("group reload command", g_cmd.id, DSD_APP_CMD_IMPORT_GROUP_LIST_RELOAD);
    rc |= expect_int("group reload carries no path", (int)g_cmd.n, 0);
    rc |= expect_int("group reload opens no prompt", g_prompt.calls, 0);
    rc |= expect_str("group reload status", g_status, "Reloading group list...");

    reset_capture();
    act_keys_dec(&ctx);
    rc |= expect_str("keys dec prompt", g_prompt.title, "Keys CSV (DEC)");

    reset_capture();
    act_keys_hex(&ctx);
    rc |= expect_str("keys hex prompt", g_prompt.title, "Keys CSV (HEX)");

    /* The six stream keys: masked, whole-value prompts holding the API's limit plus the NUL (issue #1037). */
    static const struct {
        void (*act)(void*);
        const char* title;
        int cap;
        ui_prompt_string_done_fn cb;
    } stream_keys[] = {
        {act_tyt_ap, "TYT AP string", 256, cb_tyt_ap},      {act_retevis_rc2, "Retevis AP string", 256, cb_retevis_rc2},
        {act_tyt_ep, "TYT EP string", 256, cb_tyt_ep},      {act_ken_scr, "Kenwood scrambler", 128, cb_ken_scr},
        {act_anytone_bp, "Anytone BP", 128, cb_anytone_bp}, {act_xor_ks, "XOR keystream", 256, cb_xor_ks},
    };

    for (size_t i = 0; i < sizeof stream_keys / sizeof stream_keys[0]; i++) {
        reset_capture();
        stream_keys[i].act(&ctx);
        rc |= expect_str("stream key prompt title", g_prompt.title, stream_keys[i].title);
        rc |= expect_int("stream key prompt is a whole secret", g_prompt.secret_whole, 1);
        rc |= expect_int("stream key prompt cap", (int)g_prompt.cap, stream_keys[i].cap);
        rc |= expect_int("stream key prompt callback", g_prompt.str_cb == stream_keys[i].cb, 1);
        rc |= expect_int("stream key prompt opens once", g_prompt.calls, 1);
    }

    reset_capture();
    act_hangtime(&ctx);
    rc |= expect_str("hangtime prompt", g_prompt.title, "Hangtime seconds");
    rc |= expect_int("hangtime initial", g_prompt.initial_double == 2.75, 1);

    reset_capture();
    act_config_save_as(&ctx);
    rc |= expect_str("save as prompt", g_prompt.title, "Save config to path");
    rc |= expect_str("save as default path", g_prompt.prefill, "/tmp/default.toml");
    rc |= expect_int("save as prompt cap", (int)g_prompt.cap, 1024);

    reset_capture();
    act_crc_relax(NULL);
    rc |= expect_int("crc relax command", g_cmd.id, DSD_APP_CMD_AGGR_SYNC_TOGGLE);

    reset_capture();
    act_trunk_toggle(NULL);
    rc |= expect_int("trunk toggle command", g_cmd.id, DSD_APP_CMD_TRUNK_TOGGLE);
    rc |= expect_str("trunk toggle status", g_status, "Trunking toggle requested...");

    reset_capture();
    act_scan_toggle(NULL);
    rc |= expect_int("scanner toggle command", g_cmd.id, DSD_APP_CMD_SCANNER_TOGGLE);
    rc |= expect_str("scanner toggle status", g_status, "Scanner toggle requested...");

    reset_capture();
    act_lcw_toggle(NULL);
    rc |= expect_int("lcw toggle command", g_cmd.id, DSD_APP_CMD_LCW_RETUNE_TOGGLE);

    reset_capture();
    act_p25_enc_lockout(NULL);
    rc |= expect_int("p25 enc lockout command", g_cmd.id, DSD_APP_CMD_TRUNK_ENC_TOGGLE);

    reset_capture();
    act_allow_toggle(NULL);
    rc |= expect_int("allow toggle command", g_cmd.id, DSD_APP_CMD_TRUNK_WLIST_TOGGLE);

    reset_capture();
    act_tune_group(NULL);
    rc |= expect_int("group tuning command", g_cmd.id, DSD_APP_CMD_TRUNK_GROUP_TOGGLE);

    reset_capture();
    act_tune_priv(NULL);
    rc |= expect_int("private tuning command", g_cmd.id, DSD_APP_CMD_TRUNK_PRIV_TOGGLE);

    reset_capture();
    act_tune_data(NULL);
    rc |= expect_int("data tuning command", g_cmd.id, DSD_APP_CMD_TRUNK_DATA_TOGGLE);

    reset_capture();
    act_rev_mute(NULL);
    rc |= expect_int("reverse mute command", g_cmd.id, DSD_APP_CMD_REVERSE_MUTE_TOGGLE);

    reset_capture();
    act_dmr_le(NULL);
    rc |= expect_int("dmr late entry command", g_cmd.id, DSD_APP_CMD_DMR_LE_TOGGLE);

    reset_capture();
    key_scrambler(&ctx);
    rc |= expect_str("scrambler prompt", g_prompt.title, "NXDN/dPMR Scrambler Key (DEC)");

    reset_capture();
    key_force_bp(NULL);
    rc |= expect_int("force basic privacy command", g_cmd.id, DSD_APP_CMD_FORCE_PRIV_TOGGLE);

    reset_capture();
    key_rc4des(&ctx);
    rc |= expect_str("rc4des prompt", g_prompt.title, "RC4/DES Key (HEX)");
    rc |= expect_int("rc4des prompt cap", (int)g_prompt.cap, 128);

    reset_capture();
    lr_dsdp(NULL);
    rc |= expect_int("lrrp dsdp command", g_cmd.id, DSD_APP_CMD_LRRP_SET_DSDP);

    reset_capture();
    lr_custom(&ctx);
    rc |= expect_str("lrrp custom prompt", g_prompt.title, "Enter LRRP output filename");

    reset_capture();
    lr_off(NULL);
    rc |= expect_int("lrrp disable command", g_cmd.id, DSD_APP_CMD_LRRP_DISABLE);

    reset_capture();
    act_set_input_warn(&ctx);
    rc |= expect_str("input warn prompt", g_prompt.title, "Low input warning threshold (dBFS)");
    rc |= expect_int("input warn opts initial", g_prompt.initial_double == -37.5, 1);

    reset_capture();
    act_set_input_warn(NULL);
    rc |= expect_int("input warn env fallback", g_prompt.initial_double == 12.5, 1);

    /* The gain prompt offers the configured gain the row shows first; under --trunk-scan that is not a parked target's
     * own rtl_gain, which accepting the prompt unchanged would otherwise make the default (issue #518 follow-up). */
    reset_capture();
    opts.rtl_gain_value = 22;
    rtl_set_gain(&ctx);
    rc |= expect_str("rtl gain prompt", g_prompt.title, "Gain (0=AGC, 0..49)");
    rc |= expect_int("rtl gain prompt offers the gain in force", g_prompt.initial_int, 22);
    reset_capture();
    opts.trunk_scan_enabled = 1;
    state.trunk_scan_target_count = 2U;
    state.trunk_scan_configured_gain = 30;
    state.trunk_scan_gain_override = 1U;
    opts.rtl_gain_value = 10;
    rtl_set_gain(&ctx);
    rc |= expect_int("rtl gain prompt offers the configured gain, not the target's", g_prompt.initial_int, 30);
    opts.trunk_scan_enabled = 0;
    state.trunk_scan_target_count = 0U;
    state.trunk_scan_configured_gain = 0;
    state.trunk_scan_gain_override = 0U;

    /* The frequency row takes MHz as typed (issue #670): an empty field, never the centre as an int (a 2.4 GHz centre
       wrapped negative), with room past the parser's limit so a cut paste is refused rather than shortened. */
    reset_capture();
    opts.rtlsdr_center_freq = 2400000000U;
    act_set_freq(&ctx);
    rc |= expect_str("rtl freq prompt title", g_prompt.title, "Frequency in MHz, e.g. 146.52 (or add Hz, k, M, G)");
    rc |= expect_int("rtl freq prompt is empty", g_prompt.prefill_null, 1);
    rc |= expect_int("rtl freq prompt cap", (int)g_prompt.cap, 34);
    rc |= expect_int("rtl freq prompt callback", g_prompt.str_cb == cb_rtl_freq_text, 1);
    rc |= expect_int("rtl freq prompt user", g_prompt.user == (void*)&ctx, 1);
    rc |= expect_int("rtl freq prompt is a string prompt", g_prompt.int_cb == NULL, 1);
    reset_capture();
    ui_open_freq_prompt(&ctx, "146,52");
    rc |= expect_str("rtl freq reopen title", g_prompt.title, "Frequency in MHz, e.g. 146.52 (or add Hz, k, M, G)");
    rc |= expect_str("rtl freq reopen keeps the text", g_prompt.prefill, "146,52");
    rc |= expect_int("rtl freq reopen cap", (int)g_prompt.cap, 34);
    rc |= expect_int("rtl freq reopen callback", g_prompt.str_cb == cb_rtl_freq_text, 1);

    /* Device... opens a string prompt on the device the spec the next RTL-SDR open reads names, never the device the
       options last opened: an index, or a serial in the explicit serial=<sn> form, so a serial of digits submitted
       again stays a serial; room for the longest serial with its prefix. */
    const int saved_type = opts.audio_in_type;
    reset_capture();
    opts.audio_in_type = AUDIO_IN_RTL;
    DSD_SNPRINTF(opts.audio_in_dev, sizeof opts.audio_in_dev, "%s", "rtl:3:851.375M");
    DSD_SNPRINTF(opts.rtl_dev_serial, sizeof opts.rtl_dev_serial, "%s", "CACHED");
    rtl_set_dev(&ctx);
    rc |= expect_str("rtl device prompt title", g_prompt.title, "Device (index or serial)");
    rc |= expect_str("rtl device prompt shows the spec's index", g_prompt.prefill, "3");
    rc |= expect_int("rtl device prompt cap", (int)g_prompt.cap, DSD_RTL_SERIAL_MAX + 9);
    rc |= expect_int("rtl device prompt callback", g_prompt.str_cb == cb_rtl_dev_text, 1);
    rc |= expect_int("rtl device prompt user", g_prompt.user == (void*)&ctx, 1);
    DSD_SNPRINTF(opts.audio_in_dev, sizeof opts.audio_in_dev, "%s", "rtl:serial=1090:851.375M");
    reset_capture();
    rtl_set_dev(&ctx);
    rc |= expect_str("rtl device prompt shows a serial explicitly", g_prompt.prefill, "serial=1090");
    /* Serial A ran, then an Airspy, then PCM: the RTL-SDR row would open a bare rtl (the Airspy spec is passed over),
       index 0, so the prompt shows 0, not the cached serial A, and Enter confirms what would open. */
    opts.audio_in_type = AUDIO_IN_PULSE;
    DSD_SNPRINTF(opts.audio_in_dev, sizeof opts.audio_in_dev, "%s", "pulse");
    DSD_SNPRINTF(opts.radio_in_dev, sizeof opts.radio_in_dev, "%s", "airspy");
    DSD_SNPRINTF(opts.rtl_dev_serial, sizeof opts.rtl_dev_serial, "%s", "A");
    reset_capture();
    rtl_set_dev(&ctx);
    rc |= expect_str("rtl device prompt on a bare rtl shows 0", g_prompt.prefill, "0");
    opts.audio_in_type = saved_type;
    opts.audio_in_dev[0] = '\0';
    opts.radio_in_dev[0] = '\0';
    opts.rtl_dev_serial[0] = '\0';
    opts.rtl_dev_index = 0;
    reset_capture();
    ui_open_rtl_device_prompt(&ctx, "A:B");
    rc |= expect_str("rtl device reopen keeps the text", g_prompt.prefill, "A:B");
    rc |= expect_str("rtl device reopen title", g_prompt.title, "Device (index or serial)");

    /* '=' (issue #671) opens the same empty prompt where the row is offered, deciding on the frame's published options
       (the menu's context, issue #672 B9). */
    reset_capture();
    act_freq_key(&ctx);
    rc |= expect_int("freq key asks about the frame's options", g_freq_offered_opts == &opts, 1);
    rc |= expect_str("freq key prompt title", g_prompt.title, "Frequency in MHz, e.g. 146.52 (or add Hz, k, M, G)");
    rc |= expect_int("freq key prompt is empty", g_prompt.prefill_null, 1);
    rc |= expect_int("freq key prompt callback", g_prompt.str_cb == cb_rtl_freq_text, 1);
    rc |= expect_int("freq key prompt user", g_prompt.user == (void*)&ctx, 1);
    rc |= expect_int("freq key opens no help", g_help_calls, 0);
    /* Where it is not offered, one line of help says why, and no prompt opens to be refused afterwards. */
    reset_capture();
    g_freq_offered = 0;
    act_freq_key(&ctx);
    rc |= expect_int("freq key not offered opens no prompt", g_prompt.calls, 0);
    rc |= expect_int("freq key not offered opens help", g_help_calls, 1);
    rc |= expect_str("freq key not offered reason", g_help,
                     "Nothing to tune: this input needs a connected rigctl peer (key 9, or Input > Rigctl).");
    reset_capture();
    g_freq_offered = 0;
    const int published_in_type = opts.audio_in_type;
    opts.audio_in_type = AUDIO_IN_RTL;
    DSD_SNPRINTF(opts.audio_in_dev, sizeof opts.audio_in_dev, "%s", "iqreplay:capture.iq.json");
    act_freq_key(&ctx);
    rc |= expect_int("freq key replay opens no prompt", g_prompt.calls, 0);
    rc |= expect_str("freq key replay reason", g_help, "An I/Q replay cannot retune: it plays the tuning it recorded.");
    /* Issue #1093: files that -r plays, whatever input is configured beside them. */
    reset_capture();
    g_freq_offered = 0;
    opts.playfiles = 1;
    act_freq_key(&ctx);
    opts.playfiles = 0;
    rc |= expect_int("freq key playback opens no prompt", g_prompt.calls, 0);
    rc |= expect_str("freq key playback reason", g_help,
                     "MBE file playback cannot retune: a file plays what it recorded.");
    /* Issue #743: an I/Q stream names the program that picks its channel, TCP or UDP. */
    static const char* const k_streams[] = {"iqtcp:127.0.0.1:5000:240000:cs16", "iqudp:0.0.0.0:5000:48000:cu8"};
    for (size_t i = 0; i < sizeof k_streams / sizeof k_streams[0]; i++) {
        reset_capture();
        g_freq_offered = 0;
        DSD_SNPRINTF(opts.audio_in_dev, sizeof opts.audio_in_dev, "%s", k_streams[i]);
        act_freq_key(&ctx);
        rc |= expect_int("freq key stream opens no prompt", g_prompt.calls, 0);
        rc |= expect_str("freq key stream reason", g_help,
                         "An I/Q stream cannot retune: change the channel in the sending program.");
    }
    opts.audio_in_dev[0] = '\0';
    opts.audio_in_type = published_in_type;
    opts.rtlsdr_center_freq = 0U;

    /* The squelch row has to be able to express "off". The prompt offered
     * pwr_to_dB() of a disabled squelch, which is -120: retyping what was shown
     * would have turned a squelch that was off into a real threshold. */
    reset_capture();
    const int saved_in_type = opts.audio_in_type;
    opts.audio_in_type = AUDIO_IN_RTL;
    opts.rtl_squelch_level = 0.0;
    act_set_squelch(&ctx);
    rc |= expect_str("rtl squelch prompt", g_prompt.title, "Squelch (dB, off, auto[+N] or noise[+N])");
    rc |= expect_str("rtl squelch off prompt offers off", g_prompt.prefill, "off");
    /* Audio input takes a level or the noise squelch, not auto (issue #628): its prompt says so. */
    reset_capture();
    opts.audio_in_type = AUDIO_IN_UDP;
    act_set_squelch(&ctx);
    rc |= expect_str("audio input squelch prompt", g_prompt.title, "Squelch (dB, off or noise[+N])");
    rc |= expect_str("audio input squelch prompt offers off", g_prompt.prefill, "off");
    opts.audio_in_type = AUDIO_IN_RTL;

    reset_capture();
    opts.rtl_squelch_level = pow(10.0, -5.0);
    act_set_squelch(&ctx);
    rc |= expect_str("rtl squelch prompt states a real threshold", g_prompt.prefill, "-50.0");
    /* The auto squelch (issue #518 follow-up) reads back as the grammar spells it. */
    reset_capture();
    opts.rtl_squelch_mode = DSD_SQUELCH_MODE_AUTO;
    opts.rtl_squelch_margin_db = 6;
    act_set_squelch(&ctx);
    rc |= expect_str("rtl squelch prompt offers auto", g_prompt.prefill, "auto+6");
    reset_capture();
    opts.rtl_squelch_mode = DSD_SQUELCH_MODE_NOISE;
    opts.rtl_squelch_margin_db = 14;
    act_set_squelch(&ctx);
    rc |= expect_str("rtl squelch prompt offers noise", g_prompt.prefill, "noise+14");
    opts.rtl_squelch_margin_db = 6;
    opts.rtl_squelch_mode = DSD_SQUELCH_MODE_LEVEL;

    /* Issue #521: a scan row can override the squelch while it is on air. The editor edits the
     * configured default, so it has to offer that value, not the row's. */
    {
        dsd_scan_settings configured;
        DSD_MEMSET(&configured, 0, sizeof configured);
        configured.rtl_squelch_level = pow(10.0, -8.0);
        dsd_test_scan_labels_configured(&configured);
        reset_capture();
        opts.rtl_squelch_level = pow(10.0, -6.0); /* the row's -60 dB */
        act_set_squelch(&ctx);
        rc |= expect_str("rtl squelch prompt seeds the configured default", g_prompt.prefill, "-80.0");
        configured.rtl_squelch_level = 0.0;
        dsd_test_scan_labels_configured(&configured);
        reset_capture();
        act_set_squelch(&ctx);
        rc |= expect_str("rtl squelch prompt offers a configured off", g_prompt.prefill, "off");
        dsd_test_scan_labels_configured(NULL);
    }
    opts.audio_in_type = saved_in_type;

    /* Issue #524: the AM width row. Shown while the configured analog preset runs AM on a radio input, as the NFM row
     * is while it runs FM, and under another preset -- a digital one, or NFM -- while an explicit AM width is
     * configured, as the NFM row is under AM for an explicit NFM width: a switch between the two is held to that width
     * where the device forces the rate, and the refusal says to narrow it. The prompt offers the configured width (0
     * for the default) and hands what was typed to the width command, which refuses what it cannot apply. */
    reset_capture();
    opts.audio_in_type = AUDIO_IN_RTL;
    opts.analog_only = 1;
    opts.analog_demod = DSD_ANALOG_DEMOD_AM;
    rc |= expect_int("am width row shown under AM on a radio", is_am_width_editable(&ctx), 1);
    rc |= expect_int("nfm width row hidden under AM", is_nfm_width_editable(&ctx), 0);
    opts.analog_nfm_bandwidth_hz = 25000;
    rc |= expect_int("nfm width row shown under AM for an explicit NFM width", is_nfm_width_editable(&ctx), 1);
    opts.analog_nfm_bandwidth_hz = 0;
    opts.analog_demod = DSD_ANALOG_DEMOD_FM;
    rc |= expect_int("am width row hidden under Analog", is_am_width_editable(&ctx), 0);
    opts.analog_am_bandwidth_hz = 20000;
    rc |= expect_int("am width row shown under Analog for an explicit AM width", is_am_width_editable(&ctx), 1);
    rc |= expect_int("nfm width row still shown under Analog", is_nfm_width_editable(&ctx), 1);
    opts.analog_am_bandwidth_hz = 10000;
    opts.analog_only = 0;
    rc |= expect_int("am width row shown for an explicit width on a digital session", is_am_width_editable(&ctx), 1);
    opts.analog_am_bandwidth_hz = 0;
    /* ...and for the unset AM default where the running stream's rate cannot filter it but filters a narrower AM
     * width (an I/Q replay or a device forcing 7.5 kHz, which filters up to 5.55 kHz): a switch to AM is refused
     * there with word to narrow the width, so the row has to be there before the switch. Not where the rate filters
     * the default, nor where it filters no AM width at all. */
    g_metrics_demod_rate_hz = 7500;
    rc |= expect_int("am width row shown on a digital session whose rate refuses the AM default",
                     is_am_width_editable(&ctx), 1);
    opts.analog_only = 1;
    opts.analog_demod = DSD_ANALOG_DEMOD_FM;
    rc |= expect_int("am width row shown under Analog where the rate refuses the AM default",
                     is_am_width_editable(&ctx), 1);
    rc |= expect_int("nfm width row still shown there", is_nfm_width_editable(&ctx), 1);
    g_metrics_demod_rate_hz = 48000;
    rc |= expect_int("am width row hidden under Analog where the rate filters the AM default",
                     is_am_width_editable(&ctx), 0);
    g_metrics_demod_rate_hz = 6000;
    rc |= expect_int("am width row hidden where the rate filters no AM width", is_am_width_editable(&ctx), 0);
    g_metrics_demod_rate_hz = 0;
    opts.analog_only = 1;
    opts.analog_demod = DSD_ANALOG_DEMOD_AM;
    opts.audio_in_type = AUDIO_IN_PULSE;
    rc |= expect_int("am width row hidden on PCM input", is_am_width_editable(&ctx), 0);
    rc |= expect_int("am width row hidden with no context", is_am_width_editable(NULL), 0);
    opts.analog_only = 0;
    opts.analog_demod = DSD_ANALOG_DEMOD_FM;
    opts.audio_in_type = AUDIO_IN_RTL;
    opts.analog_am_bandwidth_hz = 8000;
    act_set_am_bw(&ctx);
    rc |= expect_str("am width prompt", g_prompt.title, "AM bandwidth Hz (5000..20000; 0 = default 6000)");
    rc |= expect_int("am width prompt offers the configured width", g_prompt.initial_int, 8000);
    g_prompt.int_cb(g_prompt.user, 1, 12000);
    rc |= expect_int("am width command", g_cmd.id, DSD_APP_CMD_AM_BANDWIDTH_SET);
    rc |= expect_int("am width payload", cmd_i32(), 12000);
    reset_capture();
    act_set_am_bw(&ctx);
    g_prompt.int_cb(g_prompt.user, 0, 12000);
    rc |= expect_int("am width cancel posts nothing", g_cmd.calls, 0);
    opts.analog_am_bandwidth_hz = 0;
    g_infer_mode = DSDCFG_MODE_AUTO;

    reset_capture();
    g_cfg.audio_lpf_is_set = 1;
    g_cfg.audio_lpf_disable = 0;
    g_cfg.audio_lpf_cutoff_hz = 3200;
    act_set_audio_lpf(&ctx);
    rc |= expect_str("audio lpf prompt", g_prompt.title, "Audio LPF cutoff Hz (0=off)");
    rc |= expect_int("audio lpf initial", g_prompt.initial_int, 3200);

    reset_capture();
    g_cfg.audio_lpf_is_set = 1;
    g_cfg.audio_lpf_disable = 1;
    g_cfg.audio_lpf_cutoff_hz = 2800;
    act_set_audio_lpf(&ctx);
    rc |= expect_int("audio lpf disabled initial", g_prompt.initial_int, 0);

    reset_capture();
    act_window_freeze_toggle(&ctx);
    rc |= expect_str("window freeze env", g_env_name, "DSD_NEO_WINDOW_FREEZE");
    rc |= expect_str("window freeze value", g_env_value, "1");
    rc |= expect_int("window freeze reparse", g_reparse_calls, 1);

    reset_capture();
    g_cfg.auto_ppm_freeze_enable = 1;
    act_auto_ppm_freeze(&ctx);
    rc |= expect_str("auto ppm freeze env", g_env_name, "DSD_NEO_AUTO_PPM_FREEZE");
    rc |= expect_str("auto ppm freeze value", g_env_value, "0");

    /* Issue #1037 (gate r12): the prompt opens on the published threshold the controller runs on. With the override
       refused ("nan": the environment reads it as 0, the runtime publishes its 6 dB default, unset), accepting it
       unchanged keeps 6; it used to offer 0. */
    reset_capture();
    g_cfg.auto_ppm_snr_db_is_set = 0;
    g_cfg.auto_ppm_snr_db = 6.0;
    g_env_double_value = 0.0;
    act_auto_ppm_snr_prompt(&ctx);
    rc |= expect_str("auto ppm snr title", g_prompt.title, "Auto-PPM SNR threshold (dB)");
    rc |= expect_int("auto ppm snr initial is the effective default", fabs(g_prompt.initial_double - 6.0) <= 1e-12, 1);
    reset_capture();
    g_cfg.auto_ppm_snr_db_is_set = 1;
    g_cfg.auto_ppm_snr_db = 33.5;
    act_auto_ppm_snr_prompt(&ctx);
    rc |= expect_int("auto ppm snr initial is the published value", fabs(g_prompt.initial_double - 33.5) <= 1e-12, 1);
    g_cfg.auto_ppm_snr_db_is_set = 0;

    /* Issue #1037: the prompts open on the settings in force (the published runtime config), never the raw variable
       (12.5 here), and on the defaults the decoder uses when there is no config yet. */
    reset_capture();
    g_cfg.auto_ppm_snr_db = 12.345678901234567;
    g_cfg.auto_ppm_pwr_db = -31.25;
    g_cfg.p25_vc_grace_s = 1.5;
    g_cfg.p25p1_err_hold_pct = 40.0;
    g_cfg.p25p1_err_hold_s = 3.25;
    act_auto_ppm_snr_prompt(&ctx);
    rc |= expect_str("auto ppm snr title", g_prompt.title, "Auto-PPM SNR threshold (dB)");
    rc |= expect_int("auto ppm snr initial", fabs(g_prompt.initial_double - 12.345678901234567) < 1e-15, 1);
    act_auto_ppm_pwr_prompt(&ctx);
    rc |= expect_str("auto ppm power title", g_prompt.title, "Auto-PPM min power (dB)");
    rc |= expect_int("auto ppm power initial", fabs(g_prompt.initial_double - -31.25) < 1e-12, 1);

    act_set_p25_vc_grace(&ctx);
    rc |= expect_str("p25 vc grace prompt", g_prompt.title, "P25: VC grace seconds");
    rc |= expect_str("p25 vc grace env", ((P25NumCtx*)g_prompt.user)->name, "DSD_NEO_P25_VC_GRACE");
    rc |= expect_int("p25 vc grace initial", fabs(g_prompt.initial_double - 1.5) < 1e-12, 1);
    release_prompt_user();

    /* The Phase 1 error hold is off (0) until set, as the P25 state machine reads it. */
    act_set_p25_p1_err_pct(&ctx);
    rc |= expect_str("p25 p1 err pct prompt", g_prompt.title, "P25p1: Error-hold percent");
    rc |= expect_str("p25 p1 err pct env", ((P25NumCtx*)g_prompt.user)->name, "DSD_NEO_P25P1_ERR_HOLD_PCT");
    rc |= expect_int("p25 p1 err pct unset initial", fabs(g_prompt.initial_double) < 1e-12, 1);
    release_prompt_user();
    g_cfg.p25p1_err_hold_pct_is_set = 1;
    act_set_p25_p1_err_pct(&ctx);
    rc |= expect_int("p25 p1 err pct initial", fabs(g_prompt.initial_double - 40.0) < 1e-12, 1);
    release_prompt_user();

    act_set_p25_p1_err_sec(&ctx);
    rc |= expect_str("p25 p1 err sec prompt", g_prompt.title, "P25p1: Error-hold seconds");
    rc |= expect_str("p25 p1 err sec env", ((P25NumCtx*)g_prompt.user)->name, "DSD_NEO_P25P1_ERR_HOLD_S");
    rc |= expect_int("p25 p1 err sec unset initial", fabs(g_prompt.initial_double) < 1e-12, 1);
    release_prompt_user();
    g_cfg.p25p1_err_hold_s_is_set = 1;
    act_set_p25_p1_err_sec(&ctx);
    rc |= expect_int("p25 p1 err sec initial", fabs(g_prompt.initial_double - 3.25) < 1e-12, 1);
    release_prompt_user();

    g_cfg_valid = 0;
    act_auto_ppm_snr_prompt(&ctx);
    rc |= expect_int("auto ppm snr default", fabs(g_prompt.initial_double - 6.0) < 1e-12, 1);
    act_auto_ppm_pwr_prompt(&ctx);
    rc |= expect_int("auto ppm power default", fabs(g_prompt.initial_double - -80.0) < 1e-12, 1);
    act_set_p25_vc_grace(&ctx);
    rc |= expect_int("p25 vc grace default", fabs(g_prompt.initial_double - 0.75) < 1e-12, 1);
    release_prompt_user();
    act_set_p25_p1_err_pct(&ctx);
    rc |= expect_int("p25 p1 err pct default", fabs(g_prompt.initial_double) < 1e-12, 1);
    release_prompt_user();
    g_cfg_valid = 1;

    /* Issue #1037: the rtl_tcp prompts open on the settings a stream opens with (the published runtime config), and on
       the defaults (1000 ms, 4 MiB, 2000 ms) when there is no config yet. */
    reset_capture();
    g_cfg.tcp_prebuf_ms = 250;
    g_cfg.tcp_rcvbuf_bytes = 65536;
    g_cfg.tcp_rcvtimeo_ms = 1500;
    act_tcp_prebuf_prompt(&ctx);
    rc |= expect_str("tcp prebuf prompt", g_prompt.title, "RTL-TCP prebuffer (ms)");
    rc |= expect_int("tcp prebuf initial", g_prompt.initial_int, 250);
    act_tcp_rcvbuf_prompt(&ctx);
    rc |= expect_str("tcp rcvbuf prompt", g_prompt.title, "RTL-TCP SO_RCVBUF (bytes; 0=default)");
    rc |= expect_int("tcp rcvbuf initial", g_prompt.initial_int, 65536);
    act_tcp_rcvtimeo_prompt(&ctx);
    rc |= expect_str("tcp rcvtimeo prompt", g_prompt.title, "RTL-TCP SO_RCVTIMEO (ms; 0=default)");
    rc |= expect_int("tcp rcvtimeo initial", g_prompt.initial_int, 1500);
    g_cfg_valid = 0;
    act_tcp_prebuf_prompt(&ctx);
    rc |= expect_int("tcp prebuf default", g_prompt.initial_int, 1000);
    act_tcp_rcvbuf_prompt(&ctx);
    rc |= expect_int("tcp rcvbuf default", g_prompt.initial_int, 4 * 1024 * 1024);
    act_tcp_rcvtimeo_prompt(&ctx);
    rc |= expect_int("tcp rcvtimeo default", g_prompt.initial_int, 2000);
    g_cfg_valid = 1;

    reset_capture();
    act_rt_sched(&ctx);
    rc |= expect_str("rt sched env", g_env_name, "DSD_NEO_RT_SCHED");
    rc |= expect_str("rt sched value", g_env_value, "1");

    reset_capture();
    act_env_editor(&ctx);
    rc |= expect_str("env editor prompt", g_prompt.title, "Enter DSD_NEO_* variable name");
    rc |= expect_str("env editor prefill", g_prompt.prefill, "DSD_NEO_");
    rc |= expect_int("env editor prompt owns its context", g_prompt.dispose == env_edit_ctx_dispose, 1);
    g_prompt.dispose(g_prompt.user);

    reset_capture();
    inv_x2(NULL);
    rc |= expect_int("x2 inversion command", g_cmd.id, DSD_APP_CMD_INV_X2_TOGGLE);

    reset_capture();
    inv_dmr(NULL);
    rc |= expect_int("dmr inversion command", g_cmd.id, DSD_APP_CMD_INV_DMR_TOGGLE);

    reset_capture();
    inv_dpmr(NULL);
    rc |= expect_int("dpmr inversion command", g_cmd.id, DSD_APP_CMD_INV_DPMR_TOGGLE);

    reset_capture();
    inv_m17(NULL);
    rc |= expect_int("m17 inversion command", g_cmd.id, DSD_APP_CMD_INV_M17_TOGGLE);

    reset_capture();
    io_replay_last_symbol_bin(NULL);
    rc |= expect_int("replay last command", g_cmd.id, DSD_APP_CMD_REPLAY_LAST);

    reset_capture();
    io_stop_symbol_playback(NULL);
    rc |= expect_int("stop playback command", g_cmd.id, DSD_APP_CMD_STOP_PLAYBACK);

    reset_capture();
    io_stop_symbol_saving(NULL);
    rc |= expect_int("stop symbol capture command", g_cmd.id, DSD_APP_CMD_SYMCAP_STOP);

    reset_capture();
    io_save_symbol_capture(&ctx);
    rc |= expect_str("save symbol prompt", g_prompt.title, "Enter Symbol Capture Filename");

    reset_capture();
    io_toggle_mute_enc(NULL);
    rc |= expect_int("all mutes toggle command", g_cmd.id, DSD_APP_CMD_ALL_MUTES_TOGGLE);

    reset_capture();
    io_toggle_call_alert(NULL);
    rc |= expect_int("call alert toggle command", g_cmd.id, DSD_APP_CMD_CALL_ALERT_TOGGLE);

    reset_capture();
    io_toggle_cc_candidates(NULL);
    rc |= expect_int("cc candidates command", g_cmd.id, DSD_APP_CMD_P25_CC_CAND_TOGGLE);

    /* The prompts offer the setting as it is, fractions included (B6, issue #518 voice level). */
    reset_capture();
    opts.audio_gain = 0.0011f;
    io_set_gain_dig(&ctx);
    rc |= expect_str("digital gain prompt", g_prompt.title, "Digital output gain (0 = auto, 0.001..50)");
    rc |= expect_int("digital gain prompt offers a fraction", fabs(g_prompt.initial_double - 0.0011) < 1e-7, 1);
    opts.audio_gain = 0.0f;

    reset_capture();
    opts.audio_gainA = 37.5f;
    io_set_gain_ana(&ctx);
    rc |= expect_str("analog gain prompt", g_prompt.title, "Analog output gain (0 = auto, 1..100)");
    rc |= expect_int("analog gain prompt offers a fraction", fabs(g_prompt.initial_double - 37.5) < 1e-9, 1);
    opts.audio_gainA = 0.0f;

    reset_capture();
    io_toggle_monitor(NULL);
    rc |= expect_int("input monitor command", g_cmd.id, DSD_APP_CMD_INPUT_MONITOR_TOGGLE);

    reset_capture();
    io_toggle_cosine(NULL);
    rc |= expect_int("cosine filter command", g_cmd.id, DSD_APP_CMD_COSINE_FILTER_TOGGLE);

    reset_capture();
    opts.input_volume_multiplier = 0;
    io_set_input_volume(&ctx);
    rc |= expect_int("input volume prompt low clamp", g_prompt.initial_int, 1);

    reset_capture();
    opts.input_volume_multiplier = 20;
    io_set_input_volume(&ctx);
    rc |= expect_int("input volume prompt high clamp", g_prompt.initial_int, 16);

    reset_capture();
    switch_to_wav(&ctx);
    rc |= expect_str("switch wav prompt", g_prompt.title, "Enter WAV/PCM filename");

    reset_capture();
    switch_to_symbol(&ctx);
    rc |= expect_str("switch symbol prompt", g_prompt.title, "Enter symbol .bin/.raw/.sym filename");

    reset_capture();
    DSD_SNPRINTF(opts.tcp_hostname, sizeof opts.tcp_hostname, "switch-tcp.local");
    io_tcp_direct_link(&ctx);
    rc |= expect_str("switch tcp prompt", g_prompt.prefill, "switch-tcp.local");
    release_prompt_user();

    reset_capture();
    DSD_SNPRINTF(opts.udp_hostname, sizeof opts.udp_hostname, "239.9.8.7");
    io_set_udp_out(&ctx);
    rc |= expect_str("switch out udp prompt", g_prompt.prefill, "239.9.8.7");
    release_prompt_user();

    reset_capture();
    switch_out_toggle_mute(NULL);
    rc |= expect_int("output mute toggle command", g_cmd.id, DSD_APP_CMD_TOGGLE_MUTE);

    return rc;
}

/*
 * Rows the signal-chain menu added for commands that were hotkey-only: each
 * posts exactly its command with no payload, the slot lockouts carry the slot,
 * and the decoder-mode picker posts the preset of the row chosen.
 */
static int
test_signal_chain_rows(void) {
    int rc = 0;

    static const struct {
        void (*fn)(void*);
        int cmd;
        const char* tag;
    } simple[] = {
        {act_mod_cycle, DSD_APP_CMD_MOD_TOGGLE, "modulation cycle"},
        {act_mod_p2_toggle, DSD_APP_CMD_MOD_P2_TOGGLE, "p25p2 modulation lock"},
        {act_lpf_toggle, DSD_APP_CMD_LPF_TOGGLE, "lpf"},
        {act_hpf_toggle, DSD_APP_CMD_HPF_TOGGLE, "hpf"},
        {act_pbf_toggle, DSD_APP_CMD_PBF_TOGGLE, "pbf"},
        {act_hpf_d_toggle, DSD_APP_CMD_HPF_D_TOGGLE, "digital hpf"},
        {act_slot1_toggle, DSD_APP_CMD_SLOT1_TOGGLE, "slot 1"},
        {act_slot2_toggle, DSD_APP_CMD_SLOT2_TOGGLE, "slot 2"},
        {act_dmr_reset, DSD_APP_CMD_DMR_RESET, "dmr reset"},
        {act_provoice_esk, DSD_APP_CMD_PROVOICE_ESK_TOGGLE, "provoice esk"},
        {act_provoice_mode, DSD_APP_CMD_PROVOICE_MODE_TOGGLE, "provoice mode"},
        {act_return_cc, DSD_APP_CMD_RETURN_CC, "return to cc"},
        {act_channel_cycle, DSD_APP_CMD_CHANNEL_CYCLE, "channel cycle"},
        {act_channel_prev, DSD_APP_CMD_CHANNEL_CYCLE_PREV, "channel prev"},
        {act_scan_avoid_clear, DSD_APP_CMD_SCAN_AVOID_CLEAR, "scan avoid clear"},
        {act_force_rc4, DSD_APP_CMD_FORCE_RC4_TOGGLE, "force rc4"},
        {act_history_cycle, DSD_APP_CMD_HISTORY_CYCLE, "history cycle"},
        {act_eh_toggle_slot, DSD_APP_CMD_EH_TOGGLE_SLOT, "history slot"},
        {act_eh_prev, DSD_APP_CMD_EH_PREV, "history prev"},
        {act_eh_next, DSD_APP_CMD_EH_NEXT, "history next"},
        {act_sim_nocar, DSD_APP_CMD_SIM_NOCAR, "simulate no carrier"},
        {act_vis_const, DSD_APP_CMD_CONST_TOGGLE, "constellation"},
        {act_vis_const_norm, DSD_APP_CMD_CONST_NORM_TOGGLE, "constellation norm"},
        {act_vis_eye, DSD_APP_CMD_EYE_TOGGLE, "eye"},
        {act_vis_eye_unicode, DSD_APP_CMD_EYE_UNICODE_TOGGLE, "eye unicode"},
        {act_toggle_ui_mouse_wheel, DSD_APP_CMD_MOUSE_WHEEL_TOGGLE, "mouse wheel"},
        {act_vis_eye_color, DSD_APP_CMD_EYE_COLOR_TOGGLE, "eye color"},
        {act_vis_fsk, DSD_APP_CMD_FSK_HIST_TOGGLE, "fsk histogram"},
        {act_vis_spectrum, DSD_APP_CMD_SPECTRUM_TOGGLE, "spectrum"},
    };

    for (size_t i = 0; i < sizeof simple / sizeof simple[0]; i++) {
        reset_capture();
        simple[i].fn(NULL);
        rc |= expect_int(simple[i].tag, g_cmd.id, simple[i].cmd);
        rc |= expect_int(simple[i].tag, (int)g_cmd.n, 0);
        rc |= expect_int(simple[i].tag, g_cmd.calls, 1);
    }

    static dsd_opts lockout_opts;
    UiCtx lockout_ctx = {.opts = &lockout_opts};
    reset_capture();
    lockout_opts.persist_tg_lockouts = 1;
    act_tg_lockout_persist(&lockout_ctx);
    rc |= expect_int("disable lockout saving command", g_cmd.id, DSD_APP_CMD_TG_LOCKOUT_PERSIST_SET);
    rc |= expect_int("disable lockout saving payload size", (int)g_cmd.n, (int)sizeof(int32_t));
    rc |= expect_int("disable lockout saving value", cmd_i32(), 0);
    reset_capture();
    lockout_opts.persist_tg_lockouts = 0;
    act_tg_lockout_persist(&lockout_ctx);
    rc |= expect_int("enable lockout saving command", g_cmd.id, DSD_APP_CMD_TG_LOCKOUT_PERSIST_SET);
    rc |= expect_int("enable lockout saving value", cmd_i32(), 1);

    /* The policy context comes from the frame's state snapshot (the menu's context, issue #672 B9). */
    static dsd_state avoid_state;
    UiCtx avoid_ctx = make_ctx(&lockout_opts, &avoid_state);
    reset_capture();
    dsd_test_tg_avoids(3, 42);
    act_tg_session_avoid_clear(&avoid_ctx);
    rc |= expect_int("clear temporary command", g_cmd.id, DSD_APP_CMD_TG_SESSION_AVOID_CLEAR);
    uint64_t avoid_context = 0;
    DSD_MEMCPY(&avoid_context, g_cmd.data, sizeof avoid_context);
    rc |= expect_int("clear captures snapshot context", (int)avoid_context, 42);
    reset_capture();
    act_tg_session_avoid_clear(NULL);
    rc |= expect_int("clear without a frame sends nothing", g_cmd.calls, 0);
    dsd_test_tg_avoids(0, 0);
    reset_capture();
    /* The rows that act on the call or channel on air name the ones under the menu, as last drawn (issue #1086); the
       save setting and the hold follow the menu's own redraws, as its rows show them. */
    static dsd_opts shown_opts;
    static dsd_state shown_state;
    shown_state.tg_hold = 100U;
    shown_state.lcn_freq_roll = 3;
    ui_shown_note_screen(&shown_opts, &shown_state);
    ui_shown_settle();
    shown_state.tg_hold = 200U;
    shown_state.lcn_freq_roll = 4;
    shown_state.lcn_scan_hold = 1U;
    shown_opts.persist_tg_lockouts = 1U;
    ui_shown_note_menu(&shown_opts, &shown_state);
    ui_shown_settle();
    act_lockout_slot1(NULL);
    rc |= expect_int("lockout slot 1 command", g_cmd.id, DSD_APP_CMD_LOCKOUT_SLOT);
    dsd_app_call_action_payload shown_call = shown_action_stub_call(g_cmd.data, g_cmd.n);
    rc |= expect_int("lockout slot 1 payload", shown_call.slot, 0);
    rc |= expect_int("lockout slot 1 names the call drawn", (int)shown_call.target, 100);
    rc |= expect_int("lockout slot 1 names the save setting shown", shown_call.persist, 1);
    reset_capture();
    act_lockout_slot2(NULL);
    rc |= expect_int("lockout slot 2 command", g_cmd.id, DSD_APP_CMD_LOCKOUT_SLOT);
    shown_call = shown_action_stub_call(g_cmd.data, g_cmd.n);
    rc |= expect_int("lockout slot 2 payload", shown_call.slot, 1);
    reset_capture();
    act_scan_hold_toggle(NULL);
    rc |= expect_int("scan hold command", g_cmd.id, DSD_APP_CMD_SCAN_HOLD_TOGGLE);
    dsd_app_scan_action_payload shown_scan = shown_action_stub_scan(g_cmd.data, g_cmd.n);
    rc |= expect_int("scan hold names the channel drawn", shown_scan.on_air.row, 3);
    rc |= expect_int("scan hold asks for the opposite of the hold shown", shown_scan.hold, 0);
    reset_capture();
    act_scan_avoid(NULL);
    rc |= expect_int("scan avoid command", g_cmd.id, DSD_APP_CMD_SCAN_AVOID);
    shown_scan = shown_action_stub_scan(g_cmd.data, g_cmd.n);
    rc |= expect_int("scan avoid names the channel drawn", shown_scan.on_air.row, 3);
    ui_shown_forget();

    reset_capture();
    act_decode_mode(NULL);
    rc |= expect_str("decode mode chooser title", g_chooser.title, "Decoder mode");
    rc |= expect_int("decode mode chooser count", g_chooser.n, 17);
    rc |= expect_str("decode mode first row is auto", g_chooser.labels[0], "m1");
    rc |= expect_str("decode mode second row is p25 both phases", g_chooser.labels[1], "m13");
    rc |= expect_str("decode mode fifth row is dmr", g_chooser.labels[4], "m4");
    rc |= expect_str("decode mode TETRA row, after M17", g_chooser.labels[14], "m17");
    rc |= expect_str("decode mode analog row", g_chooser.labels[15], "m14");
    rc |= expect_str("decode mode last row is AM, after analog", g_chooser.labels[16], "m16");
    rc |= expect_int("decode mode opens without posting", g_cmd.calls, 0);
    g_chooser.on_done(g_chooser.user, 4);
    rc |= expect_int("decode mode set command", g_cmd.id, DSD_APP_CMD_DECODE_MODE_SET);
    rc |= expect_int("decode mode set payload", cmd_i32(), (int)DSDCFG_MODE_DMR);

    reset_capture();
    act_decode_mode(NULL);
    g_chooser.on_done(g_chooser.user, -1);
    rc |= expect_int("decode mode cancel posts nothing", g_cmd.calls, 0);
    g_chooser.on_done(g_chooser.user, 17);
    rc |= expect_int("decode mode out-of-range posts nothing", g_cmd.calls, 0);
    g_chooser.on_done(g_chooser.user, 16);
    rc |= expect_int("decode mode AM posts AM", g_cmd.id == DSD_APP_CMD_DECODE_MODE_SET && cmd_i32() == DSDCFG_MODE_AM,
                     1);
    reset_capture();
    act_decode_mode(NULL);
    g_chooser.on_done(g_chooser.user, 14);
    rc |= expect_int("decode mode TETRA posts TETRA",
                     g_cmd.id == DSD_APP_CMD_DECODE_MODE_SET && cmd_i32() == DSDCFG_MODE_TETRA, 1);

    /* The picker opens on the mode in effect. Row 0 is Auto, and Auto is the one
       choice the command layer never treats as a no-op, so opening there turned a
       second Enter into a full decoder reset. */
    static dsd_opts mode_opts;
    static dsd_state mode_state;
    DSD_MEMSET(&mode_opts, 0, sizeof mode_opts);
    DSD_MEMSET(&mode_state, 0, sizeof mode_state);
    static UiCtx mode_ctx;
    mode_ctx = make_ctx(&mode_opts, &mode_state);
    reset_capture();
    g_infer_mode = DSDCFG_MODE_P25P2;
    act_decode_mode(&mode_ctx);
    rc |= expect_int("decode mode opens on the live preset", g_chooser.initial_sel, 3);
    reset_capture();
    g_infer_mode = DSDCFG_MODE_AUTO;
    act_decode_mode(&mode_ctx);
    rc |= expect_int("decode mode opens on auto when auto is live", g_chooser.initial_sel, 0);
    reset_capture();
    g_infer_mode = DSDCFG_MODE_TETRA;
    act_decode_mode(&mode_ctx);
    rc |= expect_int("decode mode opens on TETRA when TETRA is live", g_chooser.initial_sel, 14);
    g_infer_mode = DSDCFG_MODE_AUTO;

    /* Issue #524: on an input that is not an I/Q radio (the snapshot's input type) the AM row keeps its place but
     * says why it is off, and choosing it repeats the reason instead of posting a command the decoder would refuse.
     * On a radio input it is AM again. */
    reset_capture();
    dsd_test_scan_labels_input_type(AUDIO_IN_PULSE);
    act_decode_mode(&mode_ctx);
    rc |= expect_int("decode mode on pcm keeps every row", g_chooser.n, 17);
    rc |= expect_str("decode mode on pcm says why AM is off", g_chooser.labels[16], "AM (needs an I/Q radio input)");
    g_chooser.on_done(g_chooser.user, 16);
    rc |= expect_int("decode mode on pcm AM posts nothing", g_cmd.calls, 0);
    rc |= expect_str("decode mode on pcm AM gives the reason", g_status,
                     "AM demodulation needs an I/Q radio input; monitor externally demodulated AM audio with -fA");
    g_chooser.on_done(g_chooser.user, 15);
    rc |= expect_int("decode mode on pcm analog still posts",
                     g_cmd.id == DSD_APP_CMD_DECODE_MODE_SET && cmd_i32() == 14, 1);
    /* TETRA likewise: its pi/4-DQPSK symbols cannot be read from demodulated audio. A symbol capture carries them. */
    reset_capture();
    act_decode_mode(&mode_ctx);
    rc |= expect_str("decode mode on pcm says why TETRA is off", g_chooser.labels[14],
                     "TETRA (needs an I/Q radio input)");
    g_chooser.on_done(g_chooser.user, 14);
    rc |= expect_int("decode mode on pcm TETRA posts nothing", g_cmd.calls, 0);
    rc |= expect_str("decode mode on pcm TETRA gives the reason", g_status,
                     "TETRA needs an I/Q radio input or a symbol capture: its pi/4-DQPSK symbols cannot be read from "
                     "demodulated audio");
    reset_capture();
    dsd_test_scan_labels_input_type(AUDIO_IN_SYMBOL_BIN);
    act_decode_mode(&mode_ctx);
    rc |= expect_str("decode mode on a symbol capture offers TETRA", g_chooser.labels[14], "m17");
    rc |= expect_str("decode mode on a symbol capture keeps AM off", g_chooser.labels[16],
                     "AM (needs an I/Q radio input)");
    reset_capture();
    dsd_test_scan_labels_input_type(AUDIO_IN_RTL);
    act_decode_mode(&mode_ctx);
    rc |= expect_str("decode mode on a radio offers AM", g_chooser.labels[16], "m16");
    rc |= expect_str("decode mode on a radio offers TETRA", g_chooser.labels[14], "m17");
    g_chooser.on_done(g_chooser.user, 16);
    rc |= expect_int("decode mode on a radio AM posts AM",
                     g_cmd.id == DSD_APP_CMD_DECODE_MODE_SET && cmd_i32() == DSDCFG_MODE_AM, 1);
    reset_capture();
    act_decode_mode(&mode_ctx);
    g_chooser.on_done(g_chooser.user, 14);
    rc |= expect_int("decode mode on a radio TETRA posts TETRA",
                     g_cmd.id == DSD_APP_CMD_DECODE_MODE_SET && cmd_i32() == DSDCFG_MODE_TETRA, 1);
    dsd_test_scan_labels_input_type(AUDIO_IN_PULSE);

    return rc;
}

static int
test_config_and_pulse_failure_variants(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    static UiCtx ctx;
    ctx = make_ctx(&opts, &state);

    reset_capture();
    act_config_load(&ctx);
    rc |= expect_str("config load default path", g_prompt.prefill, "/tmp/default.toml");

    reset_capture();
    g_save_rc = -1;
    act_config_save_current(&ctx);
    rc |= expect_int("save current failure asks the service", g_save_calls, 1);
    rc |= expect_str("save current failure path", g_save_path, "/tmp/default.toml");
    rc |= expect_str("save current failure status", g_status, "Failed to save config to /tmp/default.toml");

    /* The default file becomes the autosave once written (the service submits the metadata; APP_CONTROL_CONFIG_FILES
       pins it). */
    reset_capture();
    act_config_save_default(&ctx);
    rc |= expect_int("save default asks the service once", g_save_calls, 1);
    rc |= expect_str("save default path", g_save_path, "/tmp/default.toml");
    rc |= expect_int("save default adopts the file as the autosave", g_save_adopt, 1);
    rc |= expect_str("save default status", g_status, "Config saved to /tmp/default.toml");

    reset_capture();
    g_save_rc = -1;
    act_config_save_default(&ctx);
    rc |= expect_str("save default failure status", g_status, "Failed to save config to /tmp/default.toml");

    /* Issue #1024: written, but the queue did not take the autosave change: the status line does not claim it. */
    reset_capture();
    g_save_rc = 1;
    act_config_save_default(&ctx);
    rc |= expect_str("save default unnamed status", g_status,
                     "Config saved; autosave target not changed: /tmp/default.toml");

    /* A file that the session has to leave as it is: said as that, not as a failure. */
    for (int i = 0; i < 2; i++) {
        reset_capture();
        g_save_rc = DSD_APP_CONFIG_SAVE_KEPT;
        (i == 0 ? act_config_save_current : act_config_save_default)(&ctx);
        rc |= expect_str("save kept status", g_status, UI_CONFIG_SAVE_KEPT_TEXT);
    }

    reset_capture();
    g_default_config_path = "";
    act_config_save_default(&ctx);
    rc |= expect_int("save default missing writes nothing", g_save_calls, 0);
    rc |= expect_str("save default missing status", g_status, "No default config path; nothing saved");

    reset_capture();
    g_list_profiles_rc = -1;
    act_config_load_profile(&ctx);
    rc |= expect_str("profile read failure", g_status,
                     "Failed to read profiles (exit autosave held, see log): /tmp/default.toml");

    reset_capture();
    g_list_profiles_rc = 0;
    act_config_load_profile(&ctx);
    rc |= expect_str("profile empty status", g_status, "No profiles found in /tmp/default.toml");

    reset_capture();
    g_audio_enum_rc = -1;
    io_set_pulse_in(&ctx);
    rc |= expect_str("pulse input enum failure", g_status, "Failed to get audio device list");

    reset_capture();
    io_set_pulse_out(&ctx);
    rc |= expect_str("pulse output empty status", g_status, "No Pulse outputs found");

    reset_capture();
    g_audio_inputs[0].initialized = 1;
    g_audio_inputs[0].index = 4;
    DSD_SNPRINTF(g_audio_inputs[0].name, sizeof g_audio_inputs[0].name, "in0");
    DSD_SNPRINTF(g_audio_inputs[0].description, sizeof g_audio_inputs[0].description, "Input Zero");
    io_set_pulse_in(&ctx);
    rc |= expect_str("pulse input chooser", g_chooser.title, "Select Pulse Input");
    rc |= expect_int("pulse input count", g_chooser.n, 1);
    rc |= expect_int("pulse input label has index", strstr(g_chooser.labels[0], "[4] in0") != NULL, 1);
    rc |= expect_int("pulse in chooser owns its context", g_chooser.dispose == pulse_sel_ctx_dispose, 1);
    g_chooser.dispose(g_chooser.user);

    return rc;
}

/*
 * Voice-gated scan rows (#381): the on/off row posts the toggled value, and
 * the qualify/hold rows open async int prompts seeded from the live options.
 */
static int
test_scan_voice_gate_actions(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    static UiCtx ctx;
    ctx = make_ctx(&opts, &state);

    opts.scan_voice_only = 0;
    reset_capture();
    act_scan_voice_only(&ctx);
    rc |= expect_int("voice-only command", g_cmd.id, DSD_APP_CMD_SCAN_VOICE_ONLY_SET);
    rc |= expect_int("voice-only toggles on", cmd_i32(), 1);
    rc |= expect_int("voice-only posts once", g_cmd.calls, 1);

    opts.scan_voice_only = 1;
    reset_capture();
    act_scan_voice_only(&ctx);
    rc |= expect_int("voice-only off command", g_cmd.id, DSD_APP_CMD_SCAN_VOICE_ONLY_SET);
    rc |= expect_int("voice-only toggles off", cmd_i32(), 0);

    opts.scan_voice_qualify_ms = 1500;
    reset_capture();
    act_scan_voice_qualify(&ctx);
    rc |= expect_str("voice qualify prompt", g_prompt.title, "Voice qualify (ms)");
    rc |= expect_int("voice qualify initial", g_prompt.initial_int, 1500);
    rc |= expect_int("voice qualify opens int prompt", g_prompt.calls, 1);
    rc |= expect_int("voice qualify wires callback", g_prompt.int_cb == cb_scan_voice_qualify, 1);
    rc |= expect_int("voice qualify posts nothing yet", g_cmd.calls, 0);

    opts.scan_voice_hold_ms = 2500;
    reset_capture();
    act_scan_voice_hold(&ctx);
    rc |= expect_str("voice hold prompt", g_prompt.title, "Voice hold (ms)");
    rc |= expect_int("voice hold initial", g_prompt.initial_int, 2500);
    rc |= expect_int("voice hold opens int prompt", g_prompt.calls, 1);
    rc |= expect_int("voice hold wires callback", g_prompt.int_cb == cb_scan_voice_hold, 1);
    rc |= expect_int("voice hold posts nothing yet", g_cmd.calls, 0);

    dsd_scan_settings configured = {0};
    configured.scan_voice_qualify_ms = 1800;
    configured.scan_voice_hold_ms = 2800;
    dsd_test_scan_labels_configured(&configured);
    reset_capture();
    act_scan_voice_only(&ctx);
    rc |= expect_int("voice-only toggles configured default", cmd_i32(), 1);
    act_scan_voice_qualify(&ctx);
    rc |= expect_int("voice qualify configured initial", g_prompt.initial_int, 1800);
    act_scan_voice_hold(&ctx);
    rc |= expect_int("voice hold configured initial", g_prompt.initial_int, 2800);
    /* Session-wide (#834): the toggle reads the live value, never an entered row's configured view. */
    opts.scan_skip_silent = 1;
    reset_capture();
    act_scan_skip_silent(&ctx);
    rc |= expect_int("skip-silent ignores the configured view", cmd_i32(), 0);
    dsd_test_scan_labels_configured(NULL);

    opts.scan_skip_silent = 0;
    reset_capture();
    act_scan_skip_silent(&ctx);
    rc |= expect_int("skip-silent command", g_cmd.id, DSD_APP_CMD_SCAN_SKIP_SILENT_SET);
    rc |= expect_int("skip-silent toggles on", cmd_i32(), 1);
    rc |= expect_int("skip-silent posts once", g_cmd.calls, 1);
    opts.scan_skip_silent = 1;
    reset_capture();
    act_scan_skip_silent(&ctx);
    rc |= expect_int("skip-silent off command", g_cmd.id, DSD_APP_CMD_SCAN_SKIP_SILENT_SET);
    rc |= expect_int("skip-silent toggles off", cmd_i32(), 0);
    reset_capture();
    act_scan_skip_silent(NULL);
    rc |= expect_int("skip-silent without a context toggles on", cmd_i32(), 1);

    return rc;
}

/*
 * Issue #525: the NFM bandwidth row is offered while the configured analog preset runs FM on a radio input. A typed
 * digital scan row on an analog session does not end that preset (its leave returns to the width set under it), so the
 * row reads the configured preset, as the status line's "Analog:" field does, not the row's options. Under another
 * preset it is offered while an explicit width is configured: a switch to Analog is held to that width, and where the
 * device or capture forces a rate that cannot filter it the refusal says to narrow it, which this row then does.
 */
static int
test_nfm_bandwidth_row_follows_the_configured_preset(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    static UiCtx ctx;
    ctx = make_ctx(&opts, &state);

    opts.audio_in_type = AUDIO_IN_RTL;
    rc |= expect_int("nfm row: hidden on a digital session", is_nfm_width_editable(&ctx), 0);
    /* An explicit width on a digital session, from a config or an earlier analog session. */
    opts.analog_nfm_bandwidth_hz = 25000;
    rc |= expect_int("nfm row: shown for an explicit width on a digital session", is_nfm_width_editable(&ctx), 1);
    opts.audio_in_type = AUDIO_IN_PULSE;
    rc |= expect_int("nfm row: hidden for an explicit width on PCM input", is_nfm_width_editable(&ctx), 0);
    opts.audio_in_type = AUDIO_IN_RTL;
    opts.analog_nfm_bandwidth_hz = 0;
    opts.analog_only = 1;
    opts.analog_demod = DSD_ANALOG_DEMOD_FM;
    rc |= expect_int("nfm row: shown under -fA on a radio", is_nfm_width_editable(&ctx), 1);

    /* A typed DMR row over the -fA session: its options are digital, the configured preset is still NFM. */
    dsd_scan_settings configured = {0};
    configured.analog_only = 1;
    configured.analog_demod = DSD_ANALOG_DEMOD_FM;
    dsd_test_scan_labels_configured(&configured);
    opts.analog_only = 0;
    opts.frame_dmr = 1;
    rc |= expect_int("nfm row: shown under a typed digital row", is_nfm_width_editable(&ctx), 1);
    /* ...and the reverse: a digital configured preset under a row whose options read analog. */
    configured.analog_only = 0;
    dsd_test_scan_labels_configured(&configured);
    opts.analog_only = 1;
    rc |= expect_int("nfm row: hidden when the configured preset is digital", is_nfm_width_editable(&ctx), 0);
    /* Issue #526: unless that row is an nfm scan row, which runs the width on a digital session. */
    dsd_test_scan_labels_set(DSD_SCAN_MODE_NFM);
    rc |= expect_int("nfm row: shown under an nfm scan row on a digital session", is_nfm_width_editable(&ctx), 1);
    /* An am scan row there runs AM: the AM width row is offered and the NFM one is not (no NFM width is set). */
    opts.analog_demod = DSD_ANALOG_DEMOD_AM;
    dsd_test_scan_labels_set(DSD_SCAN_MODE_AM);
    rc |= expect_int("am row: shown under an am scan row on a digital session", is_am_width_editable(&ctx), 1);
    rc |= expect_int("nfm row: hidden under an am scan row on a digital session", is_nfm_width_editable(&ctx), 0);
    opts.analog_demod = DSD_ANALOG_DEMOD_FM;
    dsd_test_scan_labels_set(DSD_SCAN_MODE_INHERIT);
    dsd_test_scan_labels_configured(NULL);

    opts.m17encoder = 1;
    rc |= expect_int("nfm row: hidden for the M17 encoder's monitor", is_nfm_width_editable(&ctx), 0);
    opts.m17encoder = 0;
    opts.audio_in_type = AUDIO_IN_PULSE;
    rc |= expect_int("nfm row: hidden on PCM input", is_nfm_width_editable(&ctx), 0);
    return rc;
}

/*
 * Issue #621: on audio input (TCP, UDP, Pulse, WAV) with a rigctl peer (-U) the peer demodulates, and the width rows
 * edit the passband it is asked for. They are offered as on a radio input -- the configured preset's kind, the kind an
 * analog scan row on air runs, an explicit width -- but never for a DSP rate, which audio input has none of; without a
 * live peer they are not offered. The default prompts say passband and name what an unset width stands for (-B, or the
 * peer's own passband for NFM; the 6 kHz default for AM), and the value goes to the command as typed.
 */
static int
test_width_rows_on_rigctl_audio(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    static UiCtx ctx;
    ctx = make_ctx(&opts, &state);

    opts.analog_only = 1;
    opts.analog_demod = DSD_ANALOG_DEMOD_FM;
    opts.use_rigctl = 1;
    opts.rigctl_sockfd = (dsd_socket_t)5;
    static const int inputs[] = {AUDIO_IN_TCP, AUDIO_IN_UDP, AUDIO_IN_PULSE, AUDIO_IN_WAV};
    static const char* const names[] = {"tcp", "udp", "pulse", "wav"};
    for (size_t i = 0; i < sizeof inputs / sizeof inputs[0]; i++) {
        char tag[96];
        opts.audio_in_type = inputs[i];
        DSD_SNPRINTF(tag, sizeof tag, "%s -fA rigctl: nfm row offered", names[i]);
        rc |= expect_int(tag, is_nfm_width_editable(&ctx), 1);
        DSD_SNPRINTF(tag, sizeof tag, "%s -fA rigctl: am row not offered", names[i]);
        rc |= expect_int(tag, is_am_width_editable(&ctx), 0);
        opts.playfiles = 1;
        DSD_SNPRINTF(tag, sizeof tag, "%s -fA rigctl, files playing: nfm row not offered", names[i]);
        rc |= expect_int(tag, is_nfm_width_editable(&ctx), 0);
        opts.playfiles = 0;
        opts.rigctl_sockfd = DSD_INVALID_SOCKET;
        DSD_SNPRINTF(tag, sizeof tag, "%s -fA, rigctl socket closed: nfm row not offered", names[i]);
        rc |= expect_int(tag, is_nfm_width_editable(&ctx), 0);
        opts.rigctl_sockfd = (dsd_socket_t)5;
        opts.use_rigctl = 0;
        DSD_SNPRINTF(tag, sizeof tag, "%s -fA without rigctl: nfm row not offered", names[i]);
        rc |= expect_int(tag, is_nfm_width_editable(&ctx), 0);
        opts.use_rigctl = 1;
    }
    opts.audio_in_type = AUDIO_IN_TCP;

    /* An am scan row on a digital session runs AM: the AM row is offered, the NFM one is not. */
    opts.analog_only = 0;
    opts.analog_demod = DSD_ANALOG_DEMOD_AM;
    dsd_test_scan_labels_set(DSD_SCAN_MODE_AM);
    rc |= expect_int("rigctl audio: am row under an am scan row on a digital session", is_am_width_editable(&ctx), 1);
    rc |= expect_int("rigctl audio: nfm row not under an am scan row", is_nfm_width_editable(&ctx), 0);
    dsd_test_scan_labels_set(DSD_SCAN_MODE_INHERIT);
    /* An explicit AM width under -fA (NFM): a switch to AM asks the peer for it. */
    opts.analog_only = 1;
    opts.analog_demod = DSD_ANALOG_DEMOD_FM;
    opts.analog_am_bandwidth_hz = 8000;
    rc |= expect_int("rigctl audio: am row for an explicit AM width under -fA", is_am_width_editable(&ctx), 1);
    opts.analog_am_bandwidth_hz = 0;
    /* No DSP rate limits a peer's passband: a rate that cannot filter the AM default offers nothing here. */
    g_metrics_demod_rate_hz = 7500;
    rc |= expect_int("rigctl audio: no am row for a rate", is_am_width_editable(&ctx), 0);
    g_metrics_demod_rate_hz = 0;

    /* The default prompts: -B stands in for an unset NFM width, else the peer's own passband. */
    opts.setmod_bw = 12500;
    reset_capture();
    act_set_nfm_bw(&ctx);
    rc |= expect_int("rigctl audio: nfm prompt at once", g_chooser.calls == 0 && g_prompt.calls == 1, 1);
    rc |= expect_str("rigctl audio: nfm prompt names -B", g_prompt.title,
                     "NFM passband Hz (8000..25000; 0 = -B 12.5 kHz)");
    rc |= expect_int("rigctl audio: nfm prompt offers the configured width", g_prompt.initial_int, 0);
    g_prompt.int_cb(g_prompt.user, 1, 30000);
    rc |= expect_int("rigctl audio: nfm command", g_cmd.id, DSD_APP_CMD_NFM_BANDWIDTH_SET);
    rc |= expect_int("rigctl audio: nfm sent as typed", cmd_i32(), 30000);
    opts.setmod_bw = 0;
    reset_capture();
    act_set_nfm_bw(&ctx);
    rc |= expect_str("rigctl audio: nfm prompt names the peer's own", g_prompt.title,
                     "NFM passband Hz (8000..25000; 0 = peer's own)");
    opts.analog_nfm_bandwidth_hz = 20000;
    reset_capture();
    act_set_nfm_bw(&ctx);
    rc |= expect_int("rigctl audio: nfm prompt offers an explicit width", g_prompt.initial_int, 20000);
    opts.analog_nfm_bandwidth_hz = 0;
    reset_capture();
    act_set_am_bw(&ctx);
    rc |= expect_str("rigctl audio: am prompt", g_prompt.title, "AM passband Hz (5000..20000; 0 = default 6000)");
    g_prompt.int_cb(g_prompt.user, 1, 4000);
    rc |= expect_int("rigctl audio: am command", g_cmd.id, DSD_APP_CMD_AM_BANDWIDTH_SET);
    rc |= expect_int("rigctl audio: am sent as typed", cmd_i32(), 4000);
    /* Without a live peer the prompts keep the radio wording. */
    opts.rigctl_sockfd = DSD_INVALID_SOCKET;
    reset_capture();
    act_set_nfm_bw(&ctx);
    rc |= expect_str("no peer: nfm prompt", g_prompt.title, "NFM bandwidth Hz (8000..25000; 0 = default 16000)");
    reset_capture();
    act_set_am_bw(&ctx);
    rc |= expect_str("no peer: am prompt", g_prompt.title, "AM bandwidth Hz (5000..20000; 0 = default 6000)");
    return rc;
}

/* The tone-filter edit captured last: its mode and list. */
static dsd_app_tone_filter_payload
cmd_tone_filter(void) {
    dsd_app_tone_filter_payload payload;
    DSD_MEMSET(&payload, 0, sizeof payload);
    assert(g_cmd.n == sizeof payload);
    DSD_MEMCPY(&payload, g_cmd.data, sizeof payload);
    return payload;
}

static dsd_tone_set
tone_list(const char* text) {
    dsd_tone_set set;
    DSD_MEMSET(&set, 0, sizeof set);
    assert(dsd_tone_set_parse(text, &set, NULL, 0) == 0);
    return set;
}

/*
 * The live tone-filter editor (Audio > Tone filter...): a picker opened on the configured mode; Off posts the mode
 * alone (keep_list), so the decoder keeps the list it holds when the edit runs, and Off and clear list posts off with
 * no list, the one way to remove it; Allow or Block prompt for the list, prefilled with the configured one, and post it
 * as typed -- DSD_APP_CMD_TONE_FILTER_SET validates and refuses. Under a scan row with its own policy the picker and
 * the prompt offer the configured policy, the one the command edits, never the row's, and before the first snapshot
 * the menu's own options' policy, as the row's label reads it. Cancelling either posts nothing.
 */
static int
test_tone_filter_editor(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    static UiCtx ctx;
    ctx = make_ctx(&opts, &state);
    const dsd_tone_set configured_list = tone_list("D023I/100");
    dsd_test_scan_labels_tone_policy(DSD_TONE_FILTER_BLOCK, &configured_list);

    reset_capture();
    act_tone_filter(&ctx);
    rc |= expect_str("tone picker title", g_chooser.title, "Tone filter");
    rc |= expect_int("tone picker rows", g_chooser.n, 4);
    rc |= expect_str("tone picker off", g_chooser.labels[0], "Off");
    rc |= expect_str("tone picker allow", g_chooser.labels[1], "Allow list...");
    rc |= expect_str("tone picker block", g_chooser.labels[2], "Block list...");
    rc |= expect_str("tone picker clear", g_chooser.labels[3], "Off and clear list");
    rc |= expect_int("tone picker opens on the configured mode", g_chooser.initial_sel, DSD_TONE_FILTER_BLOCK);
    rc |= expect_int("tone picker opens without posting", g_cmd.calls, 0);

    /* Allow: a prompt with the configured list, posted as typed. */
    g_chooser.on_done(g_chooser.user, DSD_TONE_FILTER_ALLOW);
    rc |= expect_int("tone allow prompts", g_prompt.calls == 1 && g_prompt.str_cb != NULL, 1);
    rc |= expect_str("tone allow prompt title", g_prompt.title, "Allow tones/codes (/ between, e.g. 67.0/D023N)");
    rc |= expect_str("tone allow prompt offers the configured list", g_prompt.prefill, "100.0/D023I");
    rc |= expect_int("tone allow prompt holds a whole list", (int)g_prompt.cap, DSD_APP_TONE_FILTER_LIST_SIZE);
    rc |= expect_int("tone prompt opens without posting", g_cmd.calls, 0);
    g_prompt.str_cb(g_prompt.user, "67,100");
    dsd_app_tone_filter_payload posted = cmd_tone_filter();
    rc |= expect_int("tone allow command", g_cmd.id, DSD_APP_CMD_TONE_FILTER_SET);
    rc |= expect_int("tone allow mode", posted.mode, DSD_TONE_FILTER_ALLOW);
    rc |= expect_str("tone allow list as typed", posted.list, "67,100");

    /* Block: the same, cancelled. */
    reset_capture();
    act_tone_filter(&ctx);
    g_chooser.on_done(g_chooser.user, DSD_TONE_FILTER_BLOCK);
    rc |= expect_str("tone block prompt title", g_prompt.title, "Block tones/codes (/ between, e.g. 67.0/D023N)");
    g_prompt.str_cb(g_prompt.user, NULL);
    rc |= expect_int("tone block cancel posts nothing", g_cmd.calls, 0);
    /* An empty list goes to the command, which refuses it with the reason. */
    act_tone_filter(&ctx);
    g_chooser.on_done(g_chooser.user, DSD_TONE_FILTER_BLOCK);
    g_prompt.str_cb(g_prompt.user, "");
    posted = cmd_tone_filter();
    rc |= expect_int("tone block empty posted", posted.mode == DSD_TONE_FILTER_BLOCK && posted.list[0] == '\0', 1);

    /* Off keeps the list, with no prompt: the mode alone, for the decoder to keep the list it holds. */
    reset_capture();
    act_tone_filter(&ctx);
    g_chooser.on_done(g_chooser.user, DSD_TONE_FILTER_OFF);
    rc |= expect_int("tone off does not prompt", g_prompt.calls, 0);
    posted = cmd_tone_filter();
    rc |= expect_int("tone off mode", posted.mode, DSD_TONE_FILTER_OFF);
    rc |= expect_int("tone off keeps the decoder's list", posted.keep_list, 1);
    rc |= expect_str("tone off sends no list of its own", posted.list, "");

    /* Off and clear list: off with no list, with no prompt. */
    reset_capture();
    act_tone_filter(&ctx);
    g_chooser.on_done(g_chooser.user, 3);
    rc |= expect_int("tone clear does not prompt", g_prompt.calls, 0);
    posted = cmd_tone_filter();
    rc |= expect_int("tone clear posts off without a list",
                     posted.mode == DSD_TONE_FILTER_OFF && posted.keep_list == 0 && posted.list[0] == '\0', 1);

    /* Cancelled or out of range: nothing. */
    reset_capture();
    act_tone_filter(&ctx);
    g_chooser.on_done(g_chooser.user, -1);
    g_chooser.on_done(g_chooser.user, 4);
    rc |= expect_int("tone picker cancel posts nothing", g_cmd.calls + g_prompt.calls, 0);

    /* The frame's options' policy (issue #672, B9: the menu's context is the frame's published pair, so another frame
       opens on its own), the one its label reads. */
    static dsd_opts own;
    DSD_MEMSET(&own, 0, sizeof own);
    own.analog_tone_filter = DSD_TONE_FILTER_ALLOW;
    own.analog_tone_set = tone_list("71.9");
    static UiCtx own_ctx;
    own_ctx = make_ctx(&own, &state);
    reset_capture();
    act_tone_filter(&own_ctx);
    rc |= expect_int("tone picker opens on the frame's policy", g_chooser.initial_sel, DSD_TONE_FILTER_ALLOW);
    g_chooser.on_done(g_chooser.user, DSD_TONE_FILTER_BLOCK);
    rc |= expect_str("tone prompt offers the frame's list", g_prompt.prefill, "71.9");
    ctx = make_ctx(&opts, &state);

    /* Under an nfm row with its own policy, dsd_opts holds the row's: the editor offers the configured one. */
    dsd_scan_settings configured = {0};
    configured.analog_tone_filter = DSD_TONE_FILTER_ALLOW;
    configured.analog_tone_set = tone_list("82.5");
    dsd_test_scan_labels_configured(&configured);
    dsd_scan_option_values row = {0};
    row.present = DSD_SCAN_OPT_TONE;
    row.tone_filter = DSD_TONE_FILTER_BLOCK;
    row.tone_set = configured_list;
    dsd_test_scan_labels_row_options(&row);
    reset_capture();
    act_tone_filter(&ctx);
    rc |= expect_int("tone picker under a row opens on the configured mode", g_chooser.initial_sel,
                     DSD_TONE_FILTER_ALLOW);
    g_chooser.on_done(g_chooser.user, DSD_TONE_FILTER_BLOCK);
    rc |= expect_str("tone prompt under a row offers the configured list", g_prompt.prefill, "82.5");
    dsd_test_scan_labels_row_options(NULL);
    dsd_test_scan_labels_configured(NULL);
    dsd_test_scan_labels_tone_policy(DSD_TONE_FILTER_OFF, NULL);
    return rc;
}

/*
 * The NFM bandwidth row prompts for Hz, seeded with the configured width (0 for the default), and hands the command
 * whatever was typed: DSD_APP_CMD_NFM_BANDWIDTH_SET refuses what it cannot apply with the reason, rather than the
 * prompt rounding or clamping a value into one the operator did not ask for. A cancelled prompt submits nothing.
 */
static int
test_nfm_bandwidth_prompt_submits_as_typed(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    static UiCtx ctx;
    ctx = make_ctx(&opts, &state);

    opts.analog_nfm_bandwidth_hz = 12500;
    reset_capture();
    act_set_nfm_bw(&ctx);
    rc |= expect_str("nfm prompt", g_prompt.title, "NFM bandwidth Hz (8000..25000; 0 = default 16000)");
    rc |= expect_int("nfm prompt seeds the configured width", g_prompt.initial_int, 12500);
    rc |= expect_int("nfm prompt is an int prompt", g_prompt.calls == 1 && g_prompt.int_cb != NULL, 1);
    opts.analog_nfm_bandwidth_hz = 0;
    reset_capture();
    act_set_nfm_bw(&ctx);
    rc |= expect_int("nfm prompt seeds the default as 0", g_prompt.initial_int, 0);
    /* Issue #526: under an nfm scan row with its own width, dsd_opts holds the row's; the prompt offers the configured
       width, the one the command edits. */
    dsd_scan_settings configured = {0};
    configured.analog_nfm_bandwidth_hz = 20000;
    dsd_test_scan_labels_configured(&configured);
    opts.analog_nfm_bandwidth_hz = 12500;
    reset_capture();
    act_set_nfm_bw(&ctx);
    rc |= expect_int("nfm prompt under a width row seeds the configured width", g_prompt.initial_int, 20000);
    dsd_test_scan_labels_configured(NULL);
    opts.analog_nfm_bandwidth_hz = 0;
    reset_capture();
    act_set_nfm_bw(&ctx);

    ui_prompt_int_done_fn cb = g_prompt.int_cb;
    void* user = g_prompt.user;
    static const int typed[] = {12345, 30000, 0, 7999, -1};
    for (size_t i = 0; i < sizeof typed / sizeof typed[0]; i++) {
        char tag[64];
        DSD_MEMSET(&g_cmd, 0, sizeof g_cmd);
        cb(user, 1, typed[i]);
        DSD_SNPRINTF(tag, sizeof tag, "nfm %d submitted once", typed[i]);
        rc |= expect_int(tag, g_cmd.calls, 1);
        DSD_SNPRINTF(tag, sizeof tag, "nfm %d command", typed[i]);
        rc |= expect_int(tag, g_cmd.id, DSD_APP_CMD_NFM_BANDWIDTH_SET);
        DSD_SNPRINTF(tag, sizeof tag, "nfm %d sent as typed", typed[i]);
        rc |= expect_int(tag, cmd_i32(), typed[i]);
    }
    DSD_MEMSET(&g_cmd, 0, sizeof g_cmd);
    cb(user, 0, 12500);
    rc |= expect_int("nfm cancelled submits nothing", g_cmd.calls, 0);
    return rc;
}

static dsd_app_scan_row_edit_payload
cmd_scan_row_edit(void) {
    dsd_app_scan_row_edit_payload p;
    assert(g_cmd.id == DSD_APP_CMD_SCAN_ROW_EDIT && g_cmd.n == sizeof p);
    DSD_MEMCPY(&p, g_cmd.data, sizeof p);
    return p;
}

/* Issue #518: under a scan row that takes a session edit of the row's setting, the squelch, width, gain and tone rows
   open the scope chooser: the default goes on to the row's own prompt; this channel prompts on what the row runs and
   posts a session edit naming the row; "use the default" is offered when the list sets the field and "back to the list
   value" when the row runs an edit, each posted with no prompt. Without such a row, or for a width of the other
   demodulator, the row's own prompt opens at once. */
static int
test_scan_row_scope_chooser(void) {
    static dsd_opts opts;
    static dsd_state state;
    /* Choosers and prompts retain this context between callbacks, as they do the menu's static context. */
    static UiCtx ctx;
    ctx = make_ctx(&opts, &state);
    int rc = 0;
    opts.audio_in_type = AUDIO_IN_RTL;
    dsd_test_scan_labels_input_type(AUDIO_IN_RTL);

    /* No scan row: straight to the prompt. */
    dsd_test_scan_labels_scan_row(DSD_SCAN_ROW_SCANNER_NONE, 0U, -1, 0U, 0U, 0U, NULL);
    reset_capture();
    act_set_squelch(&ctx);
    rc |= expect_int("no row: squelch prompt at once", g_chooser.calls == 0 && g_prompt.calls == 1, 1);
    rc |= expect_str("no row: the default prompt", g_prompt.title, "Squelch (dB, off, auto[+N] or noise[+N])");

    /* A trunk target (nfm) that sets its own squelch and width, with a squelch edit running. */
    dsd_test_scan_labels_set(DSD_SCAN_MODE_NFM);
    const uint32_t editable =
        DSD_SCAN_ROW_FIELD_SQUELCH | DSD_SCAN_ROW_FIELD_WIDTH | DSD_SCAN_ROW_FIELD_TONE | DSD_SCAN_ROW_FIELD_GAIN;
    dsd_test_scan_labels_scan_row(DSD_SCAN_ROW_SCANNER_TRUNK_SCAN, 42U, 3, editable,
                                  DSD_SCAN_ROW_FIELD_SQUELCH | DSD_SCAN_ROW_FIELD_WIDTH, DSD_SCAN_ROW_FIELD_SQUELCH,
                                  "fire");
    dsd_scan_option_values row = {0};
    row.present = DSD_SCAN_OPT_SQUELCH | DSD_SCAN_OPT_BANDWIDTH;
    row.squelch_db = -55;
    row.channel_bw_hz = 12500;
    dsd_test_scan_labels_row_options(&row);

    reset_capture();
    act_set_squelch(&ctx);
    rc |= expect_str("squelch scope title", g_chooser.title, "Squelch");
    rc |= expect_int("squelch scope rows", g_chooser.n, 4);
    rc |= expect_str("scope default", g_chooser.labels[0], "All channels (default)...");
    rc |= expect_str("scope this channel", g_chooser.labels[1], "This channel (fire)...");
    rc |= expect_str("scope inherit", g_chooser.labels[2], "This channel: use the default");
    rc |= expect_str("scope reset", g_chooser.labels[3], "This channel: back to the list value");
    rc |= expect_int("scope opens without posting", g_cmd.calls + g_prompt.calls, 0);

    g_chooser.on_done(g_chooser.user, 1);
    rc |= expect_str("this channel squelch prompt", g_prompt.title,
                     "Squelch on this channel (dB -120..0, off, auto[+N], noise[+N])");
    rc |= expect_str("this channel squelch prompt opens on the row's", g_prompt.prefill, "-55");
    g_prompt.str_cb(g_prompt.user, "-48");
    dsd_app_scan_row_edit_payload p = cmd_scan_row_edit();
    rc |= expect_int("squelch edit names the row",
                     p.session == 42U && p.scanner == DSD_SCAN_ROW_SCANNER_TRUNK_SCAN && p.row == 3
                         && strcmp(p.target_id, "fire") == 0 && p.mode == DSD_SCAN_MODE_NFM,
                     1);
    rc |= expect_int(
        "squelch edit set -48",
        p.field == (int32_t)DSD_SCAN_ROW_FIELD_SQUELCH && p.action == DSD_SCAN_ROW_EDIT_SET && p.squelch_db == -48, 1);
    rc |= expect_int("squelch edit set -48 is a level", p.squelch_mode, DSD_SQUELCH_MODE_LEVEL);
    /* auto[+N] for this channel (issue #518 follow-up), and off; anything else stays on the status line. */
    reset_capture();
    act_set_squelch(&ctx);
    g_chooser.on_done(g_chooser.user, 1);
    g_prompt.str_cb(g_prompt.user, "auto+6");
    p = cmd_scan_row_edit();
    rc |= expect_int(
        "squelch edit set auto+6",
        p.action == DSD_SCAN_ROW_EDIT_SET && p.squelch_mode == DSD_SQUELCH_MODE_AUTO && p.squelch_margin_db == 6, 1);
    reset_capture();
    act_set_squelch(&ctx);
    g_chooser.on_done(g_chooser.user, 1);
    g_prompt.str_cb(g_prompt.user, "noise+12");
    p = cmd_scan_row_edit();
    rc |= expect_int(
        "squelch edit set noise+12",
        p.action == DSD_SCAN_ROW_EDIT_SET && p.squelch_mode == DSD_SQUELCH_MODE_NOISE && p.squelch_margin_db == 12, 1);
    reset_capture();
    act_set_squelch(&ctx);
    g_chooser.on_done(g_chooser.user, 1);
    g_prompt.str_cb(g_prompt.user, "off");
    p = cmd_scan_row_edit();
    rc |= expect_int("squelch edit set off", p.squelch_mode == DSD_SQUELCH_MODE_LEVEL && p.squelch_db == 0, 1);
    reset_capture();
    act_set_squelch(&ctx);
    g_chooser.on_done(g_chooser.user, 1);
    g_prompt.str_cb(g_prompt.user, "-60.5");
    rc |= expect_int("squelch edit refuses half a dB", g_cmd.calls, 0);
    /* Issue #899: whole dB down to -120, the range a row loads; below it the status line says what it takes. */
    g_prompt.str_cb(g_prompt.user, "-110");
    rc |= expect_int("squelch edit posts -110", g_cmd.calls, 1);
    if (g_cmd.calls == 1) {
        p = cmd_scan_row_edit();
        rc |= expect_int(
            "squelch edit set -110",
            p.action == DSD_SCAN_ROW_EDIT_SET && p.squelch_db == -110 && p.squelch_mode == DSD_SQUELCH_MODE_LEVEL, 1);
    }
    reset_capture();
    act_set_squelch(&ctx);
    g_chooser.on_done(g_chooser.user, 1);
    g_prompt.str_cb(g_prompt.user, "-120");
    rc |= expect_int("squelch edit posts -120", g_cmd.calls, 1);
    if (g_cmd.calls == 1) {
        p = cmd_scan_row_edit();
        rc |= expect_int("squelch edit set -120", p.squelch_db, -120);
    }
    reset_capture();
    act_set_squelch(&ctx);
    g_chooser.on_done(g_chooser.user, 1);
    g_prompt.str_cb(g_prompt.user, "-121");
    rc |= expect_int("squelch edit refuses -121", g_cmd.calls, 0);
    rc |= expect_str("squelch edit -121 says what it takes", g_status,
                     "Squelch on this channel: whole dB from -120 to 0, off, auto[+N] or noise[+N]");
    g_prompt.str_cb(g_prompt.user, NULL);
    rc |= expect_int("squelch edit cancelled", g_cmd.calls, 0);

    reset_capture();
    act_set_squelch(&ctx);
    g_chooser.on_done(g_chooser.user, 2);
    p = cmd_scan_row_edit();
    rc |= expect_int("inherit posted at once", g_prompt.calls == 0 && p.action == DSD_SCAN_ROW_EDIT_INHERIT, 1);
    reset_capture();
    act_set_squelch(&ctx);
    g_chooser.on_done(g_chooser.user, 3);
    p = cmd_scan_row_edit();
    rc |= expect_int("reset posted at once", g_prompt.calls == 0 && p.action == DSD_SCAN_ROW_EDIT_RESET, 1);
    reset_capture();
    act_set_squelch(&ctx);
    g_chooser.on_done(g_chooser.user, 0);
    rc |=
        expect_str("default goes to the row's own prompt", g_prompt.title, "Squelch (dB, off, auto[+N] or noise[+N])");
    rc |= expect_int("default posts nothing yet", g_cmd.calls, 0);
    reset_capture();
    act_set_squelch(&ctx);
    g_chooser.on_done(g_chooser.user, -1);
    g_chooser.on_done(g_chooser.user, 4);
    rc |= expect_int("cancelled scope posts nothing", g_cmd.calls + g_prompt.calls, 0);

    /* A row that follows a noise default opens on it; an am row runs that default as auto and refuses noise of its
       own, so it opens on auto+N, and taking or changing the number posts auto. */
    dsd_scan_option_values follows = {0};
    dsd_test_scan_labels_row_options(&follows);
    dsd_test_scan_labels_squelch(DSD_SQUELCH_MODE_NOISE, 12, 0.0);
    reset_capture();
    act_set_squelch(&ctx);
    g_chooser.on_done(g_chooser.user, 1);
    rc |= expect_str("an nfm row opens on the noise default", g_prompt.prefill, "noise+12");
    dsd_test_scan_labels_set(DSD_SCAN_MODE_AM);
    reset_capture();
    act_set_squelch(&ctx);
    g_chooser.on_done(g_chooser.user, 1);
    rc |= expect_str("an am row opens on the noise default as auto", g_prompt.prefill, "auto+12");
    g_prompt.str_cb(g_prompt.user, g_prompt.prefill);
    p = cmd_scan_row_edit();
    rc |= expect_int("an am row takes the prefill as auto",
                     p.action == DSD_SCAN_ROW_EDIT_SET && p.squelch_mode == DSD_SQUELCH_MODE_AUTO
                         && p.squelch_margin_db == 12 && p.mode == DSD_SCAN_MODE_AM,
                     1);
    reset_capture();
    act_set_squelch(&ctx);
    g_chooser.on_done(g_chooser.user, 1);
    g_prompt.str_cb(g_prompt.user, "auto+14");
    p = cmd_scan_row_edit();
    rc |= expect_int("an am row's changed margin stays auto",
                     p.squelch_mode == DSD_SQUELCH_MODE_AUTO && p.squelch_margin_db == 14, 1);

    /* On audio input (issue #628) the prompt takes a level or noise: a noise default opens as itself on an nfm row, and
       on an am row, where neither runs, as off. */
    dsd_test_scan_labels_input_type(AUDIO_IN_UDP);
    reset_capture();
    act_set_squelch(&ctx);
    g_chooser.on_done(g_chooser.user, 1);
    rc |= expect_str("audio input: this channel squelch prompt", g_prompt.title,
                     "Squelch on this channel (dB -120..0, off, noise[+N])");
    rc |= expect_str("audio input: an am row's noise default opens as off", g_prompt.prefill, "off");
    dsd_test_scan_labels_set(DSD_SCAN_MODE_NFM);
    reset_capture();
    act_set_squelch(&ctx);
    g_chooser.on_done(g_chooser.user, 1);
    rc |= expect_str("audio input: an nfm row opens on the noise default", g_prompt.prefill, "noise+12");
    dsd_test_scan_labels_squelch(DSD_SQUELCH_MODE_AUTO, 9, 0.0);
    reset_capture();
    act_set_squelch(&ctx);
    g_chooser.on_done(g_chooser.user, 1);
    rc |= expect_str("audio input: an auto default opens as off", g_prompt.prefill, "off");
    g_prompt.str_cb(g_prompt.user, "auto");
    rc |= expect_str("audio input: a refusal says what it takes", g_status,
                     "Squelch on this channel: whole dB from -120 to 0, off or noise[+N]");
    dsd_test_scan_labels_input_type(AUDIO_IN_RTL);

    /* Issue #899: a row that follows a session level opens on that level's nearest whole dB from -120 to -1, so the
       prompt takes its own prefill back: never truncated (-65.5 dB is -66, -0.25 dB is -1, not 0 = off), and a level
       below -120 (from the CLI) opens at -120. */
    dsd_test_scan_labels_set(DSD_SCAN_MODE_NFM);

    static const struct {
        double db;
        const char* prefill;
        int posted_db;
    } inherited[] = {{-65.5, "-66", -66}, {-0.25, "-1", -1}, {-130.0, "-120", -120}, {-60.0, "-60", -60}};

    for (size_t i = 0; i < sizeof inherited / sizeof inherited[0]; ++i) {
        char what[96];
        dsd_test_scan_labels_squelch(DSD_SQUELCH_MODE_LEVEL, 0, pow(10.0, inherited[i].db / 10.0));
        reset_capture();
        act_set_squelch(&ctx);
        g_chooser.on_done(g_chooser.user, 1);
        DSD_SNPRINTF(what, sizeof what, "a row following %.2f dB opens on", inherited[i].db);
        rc |= expect_str(what, g_prompt.prefill, inherited[i].prefill);
        g_prompt.str_cb(g_prompt.user, g_prompt.prefill);
        DSD_SNPRINTF(what, sizeof what, "a row following %.2f dB takes its prefill", inherited[i].db);
        rc |= expect_int(what, g_cmd.calls, 1);
        if (g_cmd.calls == 1) {
            p = cmd_scan_row_edit();
            DSD_SNPRINTF(what, sizeof what, "a row following %.2f dB posts its prefill", inherited[i].db);
            rc |=
                expect_int(what, p.squelch_mode == DSD_SQUELCH_MODE_LEVEL && p.squelch_db == inherited[i].posted_db, 1);
        }
    }

    dsd_test_scan_labels_squelch(DSD_SQUELCH_MODE_LEVEL, 0, 0.0);
    dsd_test_scan_labels_set(DSD_SCAN_MODE_NFM);
    dsd_test_scan_labels_row_options(&row);

    /* On audio input with a rigctl peer (issue #621) the width is the passband the peer is asked for: the chooser and
       its prompts say so. This channel opens on what the row runs: its own width, else what stands in for an unset
       one, -B. The default goes to the passband prompt. */
    dsd_test_scan_labels_input_type(AUDIO_IN_UDP);
    dsd_test_scan_labels_rigctl(1, 11250);
    opts.audio_in_type = AUDIO_IN_UDP;
    opts.use_rigctl = 1;
    opts.rigctl_sockfd = (dsd_socket_t)5;
    opts.setmod_bw = 11250;
    reset_capture();
    act_set_nfm_bw(&ctx);
    rc |= expect_str("peer: nfm width scope title", g_chooser.title, "NFM passband");
    rc |= expect_int("peer: nfm width scope rows", g_chooser.n, 3);
    g_chooser.on_done(g_chooser.user, 1);
    rc |=
        expect_str("peer: this channel width prompt", g_prompt.title, "NFM passband Hz on this channel (8000..25000)");
    rc |= expect_int("peer: this channel width opens on the row's", g_prompt.initial_int, 12500);
    g_prompt.int_cb(g_prompt.user, 1, 16000);
    p = cmd_scan_row_edit();
    rc |= expect_int("peer: width edit", p.field == (int32_t)DSD_SCAN_ROW_FIELD_WIDTH && p.width_hz == 16000, 1);
    dsd_scan_option_values follows_width = {0};
    follows_width.present = DSD_SCAN_OPT_SQUELCH;
    follows_width.squelch_db = -55;
    dsd_test_scan_labels_row_options(&follows_width);
    reset_capture();
    act_set_nfm_bw(&ctx);
    g_chooser.on_done(g_chooser.user, 1);
    rc |= expect_int("peer: a row following an unset width opens on -B", g_prompt.initial_int, 11250);
    /* A torn snapshot pair: the state names an nfm row while the options run the AM monitor, whose passband (the 6 kHz
       AM default here) is no NFM width. The prompt opens on the NFM default rather than on it. */
    dsd_test_scan_labels_analog(1, DSD_ANALOG_DEMOD_AM);
    reset_capture();
    act_set_nfm_bw(&ctx);
    g_chooser.on_done(g_chooser.user, 1);
    rc |= expect_str("peer: torn pair: this channel width prompt", g_prompt.title,
                     "NFM passband Hz on this channel (8000..25000)");
    rc |= expect_int("peer: torn pair: no AM passband in the NFM prompt", g_prompt.initial_int, 16000);
    /* An am row on the AM monitor: the AM words, and a row that follows an unset width opens on the AM default the
       peer is asked for. */
    dsd_test_scan_labels_set(DSD_SCAN_MODE_AM);
    reset_capture();
    act_set_am_bw(&ctx);
    rc |= expect_str("peer: am width scope title", g_chooser.title, "AM passband");
    g_chooser.on_done(g_chooser.user, 1);
    rc |= expect_str("peer: this channel am width prompt", g_prompt.title,
                     "AM passband Hz on this channel (5000..20000)");
    rc |= expect_int("peer: an am row following an unset width opens on the AM default", g_prompt.initial_int, 6000);
    dsd_test_scan_labels_set(DSD_SCAN_MODE_NFM);
    dsd_test_scan_labels_analog(0, DSD_ANALOG_DEMOD_FM);
    reset_capture();
    act_set_nfm_bw(&ctx);
    g_chooser.on_done(g_chooser.user, 0);
    rc |= expect_str("peer: the default goes to the passband prompt", g_prompt.title,
                     "NFM passband Hz (8000..25000; 0 = -B 11.25 kHz)");
    rc |= expect_int("peer: the default posts nothing yet", g_cmd.calls, 0);
    dsd_test_scan_labels_row_options(&row);
    dsd_test_scan_labels_rigctl(0, 0);
    dsd_test_scan_labels_input_type(AUDIO_IN_RTL);
    opts.audio_in_type = AUDIO_IN_RTL;
    opts.use_rigctl = 0;
    opts.setmod_bw = 0;

    /* The NFM width: no edit running, so no reset row; the AM width row is the other demodulator's. */
    reset_capture();
    act_set_nfm_bw(&ctx);
    rc |= expect_str("nfm width scope title", g_chooser.title, "NFM bandwidth");
    rc |= expect_int("nfm width scope rows", g_chooser.n, 3);
    g_chooser.on_done(g_chooser.user, 1);
    rc |= expect_str("this channel width prompt", g_prompt.title, "NFM bandwidth Hz on this channel (8000..25000)");
    rc |= expect_int("this channel width opens on the row's", g_prompt.initial_int, 12500);
    g_prompt.int_cb(g_prompt.user, 1, 16000);
    p = cmd_scan_row_edit();
    rc |= expect_int("width edit", p.field == (int32_t)DSD_SCAN_ROW_FIELD_WIDTH && p.width_hz == 16000, 1);
    reset_capture();
    act_set_am_bw(&ctx);
    rc |= expect_int("am width under an nfm row: own prompt", g_chooser.calls == 0 && g_prompt.calls == 1, 1);
    /* The AM width under an am row: the chooser and its prompt in the radio's words. */
    dsd_test_scan_labels_set(DSD_SCAN_MODE_AM);
    reset_capture();
    act_set_am_bw(&ctx);
    rc |= expect_str("am width scope title", g_chooser.title, "AM bandwidth");
    g_chooser.on_done(g_chooser.user, 1);
    rc |= expect_str("this channel am width prompt", g_prompt.title, "AM bandwidth Hz on this channel (5000..20000)");
    rc |= expect_int("this channel am width opens on the row's", g_prompt.initial_int, 12500);
    dsd_test_scan_labels_set(DSD_SCAN_MODE_NFM);

    /* The gain: the list sets none, so two rows; the prompt opens on the gain in force. */
    dsd_test_scan_labels_rtl_gain(25);
    reset_capture();
    rtl_set_gain(&ctx);
    rc |= expect_int("gain scope rows", g_chooser.n, 2);
    g_chooser.on_done(g_chooser.user, 1);
    rc |= expect_int("this channel gain opens on the gain in force", g_prompt.initial_int, 25);
    g_prompt.int_cb(g_prompt.user, 1, 0);
    p = cmd_scan_row_edit();
    rc |= expect_int("gain edit AGC", p.field == (int32_t)DSD_SCAN_ROW_FIELD_GAIN && p.gain_db == 0, 1);
    g_prompt.int_cb = NULL;
    dsd_test_scan_labels_rtl_gain(0);

    /* The tone policy: a mode picker, then the list. */
    reset_capture();
    act_tone_filter(&ctx);
    rc |= expect_str("tone scope title", g_chooser.title, "Tone filter");
    g_chooser.on_done(g_chooser.user, 1);
    rc |= expect_str("this channel tone picker", g_chooser.title, "Tone filter on this channel");
    rc |= expect_int("this channel tone picker rows", g_chooser.n, 3);
    g_chooser.on_done(g_chooser.user, DSD_TONE_FILTER_BLOCK);
    rc |= expect_str("this channel tone list prompt", g_prompt.title,
                     "Block on this channel (/ between, e.g. 67.0/D023N)");
    g_prompt.str_cb(g_prompt.user, "100.0/D023N");
    p = cmd_scan_row_edit();
    rc |= expect_int("tone edit block",
                     p.field == (int32_t)DSD_SCAN_ROW_FIELD_TONE && p.tone_mode == DSD_TONE_FILTER_BLOCK
                         && strcmp(p.tone_list, "100.0/D023N") == 0,
                     1);
    /* Off keeps the list the row runs, so allow or block takes it up again. */
    dsd_tone_set row_list;
    rc |= expect_int("row list parses", dsd_tone_set_parse("100.0/D023N", &row_list, NULL, 0U), 0);
    dsd_test_scan_labels_tone_policy(DSD_TONE_FILTER_ALLOW, &row_list);
    reset_capture();
    act_tone_filter(&ctx);
    g_chooser.on_done(g_chooser.user, 1);
    g_chooser.on_done(g_chooser.user, DSD_TONE_FILTER_OFF);
    p = cmd_scan_row_edit();
    rc |= expect_int("tone edit off, no prompt", g_prompt.calls == 0 && p.tone_mode == DSD_TONE_FILTER_OFF, 1);
    rc |= expect_str("tone edit off keeps the row's list", p.tone_list, "100.0/D023N");
    dsd_test_scan_labels_tone_policy(DSD_TONE_FILTER_OFF, NULL);

    /* The options snapshot is of another row's scope (read between the decoder's two publishes): no chooser to start
       from values that are not this row's, the default's prompt as with no row on air. */
    dsd_test_scan_labels_scope_seq(7U, 8U);
    reset_capture();
    act_set_squelch(&ctx);
    rc |= expect_int("snapshots of two rows: the default prompt", g_chooser.calls == 0 && g_prompt.calls == 1, 1);
    rc |= expect_str("snapshots of two rows: its title", g_prompt.title, "Squelch (dB, off, auto[+N] or noise[+N])");
    dsd_test_scan_labels_scope_seq(0U, 0U);

    /* The scan moves on between the chooser and the prompt: the prompt opens on what the row named ran, not on the row
       now on air, so accepting it does not hand the first row the second one's value. */
    reset_capture();
    act_set_squelch(&ctx);
    dsd_scan_option_values other = row;
    other.squelch_db = -80;
    dsd_test_scan_labels_row_options(&other);
    dsd_test_scan_labels_scan_row(DSD_SCAN_ROW_SCANNER_TRUNK_SCAN, 42U, 4, editable, DSD_SCAN_ROW_FIELD_SQUELCH, 0U,
                                  "county");
    g_chooser.on_done(g_chooser.user, 1);
    rc |= expect_str("prompt opens on the row named", g_prompt.prefill, "-55");
    g_prompt.str_cb(g_prompt.user, "-55");
    p = cmd_scan_row_edit();
    rc |= expect_int("the edit goes to the row named", p.row == 3 && strcmp(p.target_id, "fire") == 0, 1);
    dsd_test_scan_labels_row_options(&row);
    dsd_test_scan_labels_scan_row(DSD_SCAN_ROW_SCANNER_TRUNK_SCAN, 42U, 3, editable,
                                  DSD_SCAN_ROW_FIELD_SQUELCH | DSD_SCAN_ROW_FIELD_WIDTH, DSD_SCAN_ROW_FIELD_SQUELCH,
                                  "fire");

    /* A field the row does not take: its own prompt. */
    dsd_test_scan_labels_scan_row(DSD_SCAN_ROW_SCANNER_TRUNK_SCAN, 42U, 3, DSD_SCAN_ROW_FIELD_SQUELCH, 0U, 0U, "fire");
    reset_capture();
    rtl_set_gain(&ctx);
    rc |= expect_int("gain the row does not take: own prompt", g_chooser.calls == 0 && g_prompt.calls == 1, 1);

    dsd_test_scan_labels_scan_row(DSD_SCAN_ROW_SCANNER_NONE, 0U, -1, 0U, 0U, 0U, NULL);
    dsd_test_scan_labels_row_options(NULL);
    dsd_test_scan_labels_set(DSD_SCAN_MODE_INHERIT);
    dsd_test_scan_labels_input_type(AUDIO_IN_PULSE);
    return rc;
}

static dsd_app_scan_avoid_remove_payload
captured_avoid_remove(void) {
    dsd_app_scan_avoid_remove_payload p;
    DSD_MEMCPY(&p, g_cmd.data, sizeof p);
    return p;
}

/* Trunking > Avoids > Avoided channels... (issue #672): the list comes from the frame's pair, the chooser owns a copy
   of every label and identity, and a pick submits the identity it showed, however the state moved since. */
static int
test_scan_avoid_list_chooser(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    UiCtx ctx = make_ctx(&opts, &state);

    reset_capture();
    act_scan_avoid_list(NULL);
    rc |= expect_int("avoid list without a frame opens nothing", g_chooser.calls + g_cmd.calls, 0);

    /* A stopped -Y list with three rows: D2 keeps its avoids manageable. */
    state.state_instance = 7U;
    state.lcn_list_rev = 11U;
    state.lcn_avoid_rev = 12U;
    state.lcn_freq_count = 3;
    state.trunk_lcn_avoid_capacity = 3;
    state.trunk_lcn_freq[0] = 462012500;
    state.trunk_lcn_freq[1] = 462025000;
    state.trunk_lcn_freq[2] = 462037500;

    /* A copy that could not hold the whole store: no list yet. */
    reset_capture();
    act_scan_avoid_list(&ctx);
    rc |= expect_str("incomplete copy", g_status, "Avoided channel list not ready; try again");
    rc |= expect_int("incomplete copy opens nothing", g_chooser.calls + g_cmd.calls, 0);

    state.scan_avoids_complete = 1;
    reset_capture();
    act_scan_avoid_list(&ctx);
    rc |= expect_str("nothing avoided", g_status, "No avoided channels");
    rc |= expect_int("nothing avoided opens nothing", g_chooser.calls + g_cmd.calls, 0);

    g_lcn_avoided[0] = 1;
    g_lcn_avoided[2] = 1;
    g_lcn_names[2] = "Feuerwehr S\xC3\xBC"
                     "d";
    state.lcn_avoid_count = 2;
    state.lcn_avoid_total = 2;
    reset_capture();
    act_scan_avoid_list(&ctx);
    rc |= expect_int("one chooser", g_chooser.calls, 1);
    rc |= expect_str("chooser title", g_chooser.title, "Avoided channels (2)");
    rc |= expect_int("chooser rows", g_chooser.n, 2);
    rc |= expect_int("opens on the first row", g_chooser.initial_sel, 0);
    rc |= expect_str("unnamed row label", g_chooser.labels[0], "Row 1  462.012500 MHz");
    rc |= expect_str("named row label", g_chooser.labels[1],
                     "Row 3  462.037500 MHz  Feuerwehr S\xC3\xBC"
                     "d");
    rc |= expect_int("the chooser owns its context", g_chooser.dispose != NULL && g_chooser.user != NULL, 1);
    rc |= expect_int("opening submits nothing", g_cmd.calls, 0);

    /* Newer frames move the live pair: the context still holds what the chooser shows. */
    g_lcn_avoided[0] = 0;
    g_lcn_avoided[2] = 0;
    g_lcn_names[2] = NULL;
    state.trunk_lcn_freq[2] = 463000000;
    state.lcn_list_rev = 99U;
    rc |= expect_str("labels survive the state", g_chooser.labels[1],
                     "Row 3  462.037500 MHz  Feuerwehr S\xC3\xBC"
                     "d");
    g_chooser.on_done(g_chooser.user, -1);
    rc |= expect_int("Esc submits nothing", g_cmd.calls, 0);
    g_chooser.on_done(g_chooser.user, 2);
    rc |= expect_int("a row past the list submits nothing", g_cmd.calls, 0);
    g_chooser.on_done(g_chooser.user, 1);
    rc |= expect_int("pick submits put back", g_cmd.id, DSD_APP_CMD_SCAN_AVOID_REMOVE);
    rc |= expect_int("pick submits once", g_cmd.calls, 1);
    rc |= expect_int("put back payload size", (int)g_cmd.n, (int)sizeof(dsd_app_scan_avoid_remove_payload));
    dsd_app_scan_avoid_remove_payload p = captured_avoid_remove();
    rc |= expect_int("identity kind", (int)p.kind, DSD_APP_SCAN_AVOID_KIND_LCN);
    rc |= expect_int("identity instance", p.instance == 7U, 1);
    rc |= expect_int("identity list as shown", p.list_rev == 11U, 1);
    rc |= expect_int("identity row", p.row, 2);
    rc |= expect_int("identity frequency as shown", p.frequency_hz == 462037500U, 1);
    g_chooser.dispose(g_chooser.user);

    /* A trunk scan's targets, paused (D3): listed and put back by session and id. Static, as the state holding it. */
    static dsd_trunk_scan_avoid_entry target;
    DSD_MEMSET(&target, 0, sizeof target);
    target.ordinal = 2U;
    target.frequency_hz = 851012500U;
    DSD_SNPRINTF(target.id, sizeof target.id, "%s", "county-p25");
    DSD_SNPRINTF(target.label, sizeof target.label, "%s", "County Fire");
    opts.trunk_scan_enabled = 1;
    state.trunk_scan_paused = 1;
    state.trunk_scan_session = 5U;
    state.trunk_scan_avoids = &target;
    state.trunk_scan_avoid_count = 1U;
    state.trunk_scan_avoid_rev = 3U;
    state.trunk_scan_avoids_ok = 0;
    reset_capture();
    act_scan_avoid_list(&ctx);
    rc |= expect_str("trunk list not published", g_status, "Avoided channel list not ready; try again");
    rc |= expect_int("trunk list not published opens nothing", g_chooser.calls, 0);
    state.trunk_scan_avoids_ok = 1;
    reset_capture();
    act_scan_avoid_list(&ctx);
    rc |= expect_str("trunk chooser title", g_chooser.title, "Avoided channels (1)");
    rc |= expect_str("trunk row label", g_chooser.labels[0], "#2  county-p25  851.012500 MHz  County Fire");
    g_chooser.on_done(g_chooser.user, 0);
    p = captured_avoid_remove();
    rc |= expect_int("trunk identity kind", (int)p.kind, DSD_APP_SCAN_AVOID_KIND_TRUNK_SCAN);
    rc |= expect_int("trunk identity session", (int)p.session, 5);
    rc |= expect_str("trunk identity id", p.target_id, "county-p25");
    g_chooser.dispose(g_chooser.user);

    state.trunk_scan_avoids = NULL;
    DSD_MEMSET(g_lcn_avoided, 0, sizeof g_lcn_avoided);
    reset_capture();
    return rc;
}

/* A menu action reads the frame's context it is handed, and one handed none opens nothing and reads nothing (each
   used to dereference it, unlike the other context readers). */
#ifdef USE_RADIO
/* The DC shift prompt opens on the setting and sends the number typed, held to the shift's range: a difference would be
   from the shift this frame shows, not from the one in force when the command runs (issue #1072). */
static int
test_iq_dc_shift_prompt_sends_the_number(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof opts);
    UiCtx ctx = {.opts = &opts, .state = &state};
    static const int k_typed[][2] = {{13, 13}, {11, 11}, {99, 15}, {1, 6}};
    int rc = 0;
    for (size_t i = 0; i < sizeof k_typed / sizeof k_typed[0]; i++) {
        reset_capture();
        act_iq_dc_k_prompt(&ctx);
        rc |= expect_int("DC shift prompt starts at the setting", g_prompt.initial_int, 11);
        g_prompt.int_cb(g_prompt.user, 1, k_typed[i][0]);
        dsd_app_dsp_payload sent;
        DSD_MEMSET(&sent, 0, sizeof sent);
        rc |= expect_int("DC shift prompt command", g_cmd.id, DSD_APP_CMD_DSP_OP);
        DSD_MEMCPY(&sent, g_cmd.data, sizeof sent);
        rc |= expect_int("DC shift prompt operation", sent.op, DSD_APP_DSP_OP_IQ_DC_K_SET);
        rc |= expect_int("DC shift prompt value", sent.a, k_typed[i][1]);
    }
    return rc;
}
#endif

static int
test_context_actions_without_a_context(void) {
    int rc = 0;
    reset_capture();
    act_set_squelch(NULL);
    rc |= expect_int("squelch with no context: no prompt", g_prompt.title[0] != '\0', 0);
    rc |= expect_int("squelch with no context: no chooser", g_chooser.calls, 0);
#ifdef USE_RADIO
    reset_capture();
    act_iq_dc_k_prompt(NULL);
    rc |= expect_int("IQ DC k with no context: no prompt", g_prompt.title[0] != '\0', 0);
    reset_capture();
    act_ted_gain_prompt(NULL);
    rc |= expect_int("TED gain with no context: no prompt", g_prompt.title[0] != '\0', 0);
#endif
    return rc;
}

/* Scan lists... and `#` (issue #697): the modal on the frame's pair, or, where it has nothing to switch, one line of
   help saying what it needs, and nothing open over it. */
static int
test_scan_lists_action(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    UiCtx ctx = {&opts, &state};
    reset_capture();
    g_help_calls = 0;
    g_scan_list_modal_open_calls = 0;
    g_scan_list_modal_opens = 1;
    act_scan_lists(&ctx);
    rc |= expect_int("lists: modal asked", g_scan_list_modal_open_calls, 1);
    rc |= expect_int("lists: on the frame's pair", g_scan_list_modal_opts == &opts && g_scan_list_modal_state == &state,
                     1);
    rc |= expect_int("lists: no help when it opens", g_help_calls, 0);
    rc |= expect_int("lists: no command of its own", g_cmd.calls, 0);
    g_scan_list_modal_opens = 0;
    act_scan_lists(&ctx);
    rc |= expect_int("lists: none to switch says so", g_help_calls, 1);
    rc |= expect_str("lists: what it needs", g_help,
                     "Nothing to switch: scan lists need a trunk scan with two or more lists (one --trunk-scan or "
                     "--trunk-scan-off per list).");
    act_scan_lists(NULL);
    rc |= expect_int("lists: no frame says so too", g_help_calls, 2);
    rc |= expect_int("lists: no frame asks nothing", g_scan_list_modal_open_calls, 2);
    g_scan_list_modal_opens = 1;
    g_help_calls = 0;
    return rc;
}

/* Issue #743: the tuner rows (gain, PPM, autogain, bias tee, device, Auto-PPM & rtl_tcp) are hidden on a radio input
   DSD-neo cannot tune, an I/Q replay or I/Q stream, as on an Airspy; a live RTL-SDR or rtl_tcp radio shows them, and so
   does an audio input, whose rows set up the RTL-SDR a switch opens. */
static int
test_tuner_rows_follow_tunability(void) {
    /* The Device... row follows the same rule, except on a running rtl_tcp input: the server chose its dongle, and the
       row's every answer would be refused there. A PCM session staging an rtl_tcp spec keeps it. */
    static const struct {
        const char* dev;
        int type;
        bool offered;
        bool device_offered;
    } rows[] = {
        {"rtl:0:851.0125M", AUDIO_IN_RTL, true, true},
        {"rtltcp:127.0.0.1:1234", AUDIO_IN_RTL, true, false},
        {"airspy", AUDIO_IN_RTL, false, false},
        {"iqreplay:capture.iq.json", AUDIO_IN_RTL, false, false},
        {"iqtcp:127.0.0.1:1234:240000:cs16", AUDIO_IN_RTL, false, false},
        {"iqudp:0.0.0.0:7355:48000:cu8", AUDIO_IN_RTL, false, false},
        {"pulse", AUDIO_IN_PULSE, true, true},
        {"rtltcp:127.0.0.1:1234", AUDIO_IN_PULSE, true, true},
    };

    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    UiCtx ctx = {&opts, &state};
    for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
        opts.audio_in_type = rows[i].type;
        DSD_SNPRINTF(opts.audio_in_dev, sizeof opts.audio_in_dev, "%s", rows[i].dev);
        rc |= expect_int(rows[i].dev, tuner_rows_offered(&ctx), rows[i].offered);
        rc |= expect_int(rows[i].dev, rtl_device_row_offered(&ctx), rows[i].device_offered);
    }
    /* The Airspy's own rows go while -r plays files: nothing reads the receiver (issue #1093). */
    opts.audio_in_type = AUDIO_IN_RTL;
    DSD_SNPRINTF(opts.audio_in_dev, sizeof opts.audio_in_dev, "%s", "airspy");
    rc |= expect_int("airspy rows on a live airspy", is_airspy_input(&ctx), 1);
    opts.playfiles = 1;
    rc |= expect_int("airspy rows while files play", is_airspy_input(&ctx), 0);
    opts.playfiles = 0;
    opts.audio_in_dev[0] = '\0';
    opts.audio_in_type = 0;
    return rc;
}

int
main(void) {
    int rc = 0;
#if DSD_RUNTIME_FP_MODE_HAVE_MXCSR
    /* FTZ/DAZ is a start-time setting no menu action writes: the UI thread's mode is the one it started with. */
    const unsigned int ftz_daz_before = _mm_getcsr() & DSD_RUNTIME_FP_MODE_FTZ_DAZ_BITS;
#endif
    rc |= test_simple_commands_and_prompts();
    rc |= test_scan_avoid_list_chooser();
    rc |= test_scan_lists_action();
    rc |= test_scan_voice_gate_actions();
    rc |= test_nfm_bandwidth_row_follows_the_configured_preset();
    rc |= test_width_rows_on_rigctl_audio();
    rc |= test_nfm_bandwidth_prompt_submits_as_typed();
    rc |= test_tone_filter_editor();
    rc |= test_scan_row_scope_chooser();
    rc |= test_p25_bandplan_actions();
    rc |= test_config_profile_and_env_actions();
    rc |= test_io_actions_and_choosers();
    rc |= test_key_lrrp_and_display_actions();
    rc |= test_additional_prompt_and_toggle_actions();
    rc |= test_signal_chain_rows();
    rc |= test_config_and_pulse_failure_variants();
    rc |= test_context_actions_without_a_context();
#ifdef USE_RADIO
    rc |= test_iq_dc_shift_prompt_sends_the_number();
#endif
    rc |= test_tuner_rows_follow_tunability();
#if DSD_RUNTIME_FP_MODE_HAVE_MXCSR
    rc |= expect_int("menu actions leave FTZ/DAZ as it was", (int)(_mm_getcsr() & DSD_RUNTIME_FP_MODE_FTZ_DAZ_BITS),
                     (int)ftz_daz_before);
#endif
    if (rc == 0) {
        printf("UI_MENU_ACTIONS: OK\n");
    }
    return rc;
}
