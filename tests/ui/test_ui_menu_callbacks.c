// SPDX-License-Identifier: GPL-3.0-or-later
// Coverage fixtures intentionally use private-source inclusion, synthetic sentinels,
// invalid-value negative vectors, or wrapper symbols to exercise guarded behavior.
// NOLINTBEGIN(bugprone-branch-clone,misc-redundant-expression)
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * Deterministic contracts for terminal UI menu prompt callbacks.
 */

#include <assert.h>
#include <dsd-neo/app_control/commands.h>
#include <dsd-neo/app_control/config_files.h>
#include <dsd-neo/app_control/library_start.h>
#include <dsd-neo/app_control/rr_import_apply.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/power.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/platform/env.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/log.h>
#include <errno.h>
#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "command_dispatch.h"

#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/state_fwd.h"
#include "dsd-neo/ui/menu_core.h"
#include "menu_actions.h"
#include "menu_callbacks.h"
#include "menu_env.h"
#include "menu_internal.h"
#include "menu_prompts.h"

typedef struct {
    int id;
    size_t n;
    uint8_t data[DSD_APP_CMD_DISPATCH_DATA_MAX];
    int calls;
} CmdCapture;

typedef struct {
    char title[128];
    char prefill[256];
    size_t cap;
    void* user;
    ui_prompt_string_done_fn str_cb;
    ui_prompt_int_done_fn int_cb;
    ui_context_dispose_fn dispose; /* an owned prompt's (issue #672, B8) */
    int initial_int;
    int calls;
} PromptCapture;

static CmdCapture g_cmd;
/* What a submission answers: the queue's real results (QUEUED, or REJECTED for a decoder not taking commands). */
static int g_submit_result = DSD_APP_COMMAND_SUBMIT_QUEUED;
/* What ui_prompt_whole_refusal() answers inside a prompt callback. */
static int g_overflow_refused;
static PromptCapture g_prompt;
static char g_status[256];
static int g_status_calls;
static int g_freq_prompt_calls;
static char g_freq_prompt_prefill[256];
static char g_env_name[128];
static char g_env_value[128];
static int g_env_set_calls;
static int g_env_unset_calls;
static int g_env_set_fails;
static char g_env_int_name[128];
static char g_env_double_name[128];
static double g_env_double_value;
static int g_reparse_calls;
static int g_reparse_rc; /* what the re-parse returns: -1 when no config could be published */
/* The checked edits the numeric rows hand their value to (menu_env.c; UI_MENU_ENV runs the real ones). */
static char g_edit_name[128];
static double g_edit_value;
static int g_edit_calls;
static env_edit_result g_edit_result;
static const char* g_env_get_value;
static int g_config_load_rc;
static int g_profile_load_rc;
static int g_config_save_rc;
static dsd_app_config_metadata_payload g_config_metadata;
static int g_config_metadata_calls;

/* The config file services the callbacks call (issue #672, B11/B18): what each was asked. The callbacks read and write
   no file themselves: this test defines no dsd_user_config_* function, so a callback that called one would not link. */
static struct {
    int load_calls;
    int profile_calls;
    int save_calls;
    char path[1024];
    char profile[64];
    const dsd_opts* opts;
    const dsd_state* state;
    int adopt_autosave;
} g_cfg_svc;

static int
capture_command(int cmd_id, const void* payload, size_t payload_sz) {
    g_cmd.id = cmd_id;
    g_cmd.n = payload_sz;
    if (payload_sz > sizeof(g_cmd.data)) {
        payload_sz = sizeof(g_cmd.data);
    }
    DSD_MEMSET(g_cmd.data, 0, sizeof(g_cmd.data));
    if (payload && payload_sz > 0) {
        DSD_MEMCPY(g_cmd.data, payload, payload_sz);
    }
    g_cmd.calls++;
    return g_submit_result;
}

int
dsd_app_command_action(int cmd_id) {
    return capture_command(cmd_id, NULL, 0U);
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
dsd_app_command_submit(int cmd_id, const void* payload, size_t payload_sz) {
    return capture_command(cmd_id, payload, payload_sz);
}

int
dsd_app_command_set_float(int cmd_id, float value) {
    return capture_command(cmd_id, &value, sizeof value);
}

int
dsd_app_command_set_string(int cmd_id, const char* value) {
    return capture_command(cmd_id, value, value ? strlen(value) + 1U : 0U);
}

static dsd_app_lists g_lists = DSD_APP_LISTS_OLD;
static const char* g_managed_refusal = "";

dsd_app_lists
dsd_app_library_source(void) {
    return g_lists;
}

const char*
dsd_managed_refusal(void) {
    return g_managed_refusal;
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
dsd_app_command_load_config(const dsd_app_config_load_payload* payload) {
    return capture_command(DSD_APP_CMD_CONFIG_APPLY, payload, payload ? sizeof *payload : 0U);
}

int
dsd_app_command_set_config_metadata(const dsd_app_config_metadata_payload* payload) {
    DSD_MEMSET(&g_config_metadata, 0, sizeof g_config_metadata);
    if (payload) {
        g_config_metadata = *payload;
    }
    g_config_metadata_calls++;
    return capture_command(DSD_APP_CMD_CONFIG_METADATA_SET, payload, payload ? sizeof *payload : 0U);
}

int
dsd_app_command_set_rr_account(const dsd_app_rr_account_payload* payload) {
    return capture_command(DSD_APP_CMD_RR_ACCOUNT_SET, payload, payload ? sizeof *payload : 0U);
}

void ui_statusf(const char* fmt, ...) DSD_ATTR_FORMAT(printf, 1, 2);

void
ui_statusf(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    (void)DSD_VSNPRINTF(g_status, sizeof g_status, fmt, ap);
    va_end(ap);
    g_status_calls++;
}

void
ui_prompt_open_string_async(const char* title, const char* prefill, size_t cap, ui_prompt_string_done_fn on_done,
                            void* user) {
    DSD_SNPRINTF(g_prompt.title, sizeof g_prompt.title, "%s", title ? title : "");
    DSD_SNPRINTF(g_prompt.prefill, sizeof g_prompt.prefill, "%s", prefill ? prefill : "");
    g_prompt.cap = cap;
    g_prompt.user = user;
    g_prompt.str_cb = on_done;
    g_prompt.int_cb = NULL;
    g_prompt.dispose = NULL;
    g_prompt.calls++;
}

void
ui_prompt_open_string_owned(const char* title, const char* prefill, size_t cap, ui_prompt_string_done_fn on_done,
                            void* user, ui_context_dispose_fn dispose) {
    ui_prompt_open_string_async(title, prefill, cap, on_done, user);
    g_prompt.dispose = dispose;
}

/* The owned context of the prompt whose callback answer_owned_prompt() is running, as menu_prompts.c keeps it. */
static void* g_pending_context;

int
ui_prompt_whole_refusal(void) {
    return g_overflow_refused;
}

void*
ui_prompt_take_context(void) {
    void* user = g_pending_context;
    g_pending_context = NULL;
    return user;
}

/* Answer an owned widget as menu_prompts.c does: the callback, then the dispose unless the callback took the context. */
static void
answer_owned_prompt(ui_prompt_string_done_fn cb, void* user, ui_context_dispose_fn dispose, const char* text) {
    g_pending_context = user;
    cb(user, text);
    if (g_pending_context != NULL) {
        g_pending_context = NULL;
        dispose(user);
    }
}

static void
answer_owned_chooser(ui_chooser_done_fn cb, void* user, ui_context_dispose_fn dispose, int sel) {
    cb(user, sel);
    dispose(user);
}

/* The input spec parser the device prompt reads its answer with logs through this; nothing here reads the log. */
void
dsd_neo_log_write(dsd_neo_log_level_t level, const char* format, ...) {
    (void)level;
    (void)format;
}

/* menu_actions.c owns the RTL-SDR device prompt too (UI_MENU_ACTIONS pins its title and capacity). */
static char g_dev_prompt_prefill[160];
static int g_dev_prompt_calls;

void
ui_open_rtl_device_prompt(UiCtx* c, const char* prefill) {
    (void)c;
    DSD_SNPRINTF(g_dev_prompt_prefill, sizeof g_dev_prompt_prefill, "%s", prefill ? prefill : "(null)");
    g_dev_prompt_calls++;
}

/* menu_actions.c owns the frequency prompt (UI_MENU_ACTIONS pins its title and capacity); a refusal reopens it. */
void
ui_open_freq_prompt(UiCtx* c, const char* prefill) {
    (void)c;
    DSD_SNPRINTF(g_freq_prompt_prefill, sizeof g_freq_prompt_prefill, "%s", prefill ? prefill : "(null)");
    g_freq_prompt_calls++;
}

void
ui_prompt_open_int_async(const char* title, int initial, ui_prompt_int_done_fn cb, void* user) {
    DSD_SNPRINTF(g_prompt.title, sizeof g_prompt.title, "%s", title ? title : "");
    g_prompt.initial_int = initial;
    g_prompt.user = user;
    g_prompt.int_cb = cb;
    g_prompt.str_cb = NULL;
    g_prompt.calls++;
}

void
ui_prompt_open_double_async(const char* title, double initial, ui_prompt_double_done_fn cb, void* user) {
    (void)title;
    (void)initial;
    (void)user;
    (void)cb;
    assert(!"double prompt should not be opened by this test batch");
}

void
env_set_int(const char* name, int v) {
    (void)v; /* the rows that write an integer go through env_edit_int() now; only the name is checked */
    DSD_SNPRINTF(g_env_int_name, sizeof g_env_int_name, "%s", name ? name : "");
}

void
env_set_double(const char* name, double v) {
    DSD_SNPRINTF(g_env_double_name, sizeof g_env_double_name, "%s", name ? name : "");
    g_env_double_value = v;
}

double
env_get_double(const char* name, double defv) {
    (void)name;
    return defv;
}

int
env_reparse_runtime_cfg(void) {
    g_reparse_calls++;
    return g_reparse_rc;
}

static env_edit_result
record_edit(const char* name, double v, char* why, size_t why_size) {
    DSD_SNPRINTF(g_edit_name, sizeof g_edit_name, "%s", name ? name : "");
    g_edit_value = v;
    g_edit_calls++;
    DSD_SNPRINTF(why, why_size, "why %d", (int)g_edit_result);
    return g_edit_result;
}

env_edit_result
env_edit_double(const char* name, double v, char* why, size_t why_size) {
    return record_edit(name, v, why, why_size);
}

env_edit_result
env_edit_int(const char* name, int v, char* why, size_t why_size) {
    return record_edit(name, (double)v, why, why_size);
}

/* The callbacks override a variable for the session only (#782): never the host layer, never the environment. */
int
dsd_env_set(dsd_env_layer layer, const char* name, const char* value) {
    assert(layer == DSD_ENV_LAYER_SESSION);
    DSD_SNPRINTF(g_env_name, sizeof g_env_name, "%s", name ? name : "");
    if (g_env_set_fails) {
        errno = g_env_set_fails; /* the errno the store sets: ENOMEM or EINVAL */
        return -1;
    }
    if (value == NULL) {
        g_env_unset_calls++;
        return 0;
    }
    DSD_SNPRINTF(g_env_value, sizeof g_env_value, "%s", value);
    g_env_set_calls++;
    return 0;
}

/* The start's variables (runtime/config.cpp), one of them. */
const char*
dsd_start_environment_setting(const char* name) {
    return strcmp(name, "DSD_NEO_AUTO_PPM") == 0 ? "Auto-PPM" : NULL;
}

size_t
dsd_env_copy(const char* name, char* buf, size_t cap) {
    (void)name;
    const char* v = g_env_get_value;
    if (buf != NULL && cap > 0) {
        DSD_SNPRINTF(buf, cap, "%s", v ? v : "");
    }
    return v ? strlen(v) + 1U : 0U;
}

int
dsd_app_config_load_submit(const char* path) {
    g_cfg_svc.load_calls++;
    DSD_SNPRINTF(g_cfg_svc.path, sizeof g_cfg_svc.path, "%s", path ? path : "");
    return g_config_load_rc;
}

int
dsd_app_config_load_profile_submit(const char* path, const char* profile) {
    g_cfg_svc.profile_calls++;
    DSD_SNPRINTF(g_cfg_svc.path, sizeof g_cfg_svc.path, "%s", path ? path : "");
    DSD_SNPRINTF(g_cfg_svc.profile, sizeof g_cfg_svc.profile, "%s", profile ? profile : "");
    return g_profile_load_rc;
}

int
dsd_app_config_save(const char* path, const dsd_opts* opts, const dsd_state* state, int adopt_autosave) {
    g_cfg_svc.save_calls++;
    DSD_SNPRINTF(g_cfg_svc.path, sizeof g_cfg_svc.path, "%s", path ? path : "");
    g_cfg_svc.opts = opts;
    g_cfg_svc.state = state;
    g_cfg_svc.adopt_autosave = adopt_autosave;
    return g_config_save_rc;
}

static void
reset_capture(void) {
    DSD_MEMSET(&g_cmd, 0, sizeof g_cmd);
    g_submit_result = DSD_APP_COMMAND_SUBMIT_QUEUED;
    g_overflow_refused = 0;
    DSD_MEMSET(&g_prompt, 0, sizeof g_prompt);
    DSD_MEMSET(g_status, 0, sizeof g_status);
    g_status_calls = 0;
    g_freq_prompt_calls = 0;
    DSD_MEMSET(g_freq_prompt_prefill, 0, sizeof g_freq_prompt_prefill);
    g_dev_prompt_calls = 0;
    DSD_MEMSET(g_dev_prompt_prefill, 0, sizeof g_dev_prompt_prefill);
    DSD_MEMSET(g_env_name, 0, sizeof g_env_name);
    DSD_MEMSET(g_env_value, 0, sizeof g_env_value);
    g_env_set_calls = 0;
    g_env_unset_calls = 0;
    g_env_set_fails = 0;
    DSD_MEMSET(g_env_int_name, 0, sizeof g_env_int_name);
    DSD_MEMSET(g_env_double_name, 0, sizeof g_env_double_name);
    g_env_double_value = 0.0;
    g_reparse_calls = 0;
    g_reparse_rc = 0;
    DSD_MEMSET(g_edit_name, 0, sizeof g_edit_name);
    g_edit_value = 0.0;
    g_edit_calls = 0;
    g_edit_result = ENV_EDIT_APPLIED;
    g_env_get_value = NULL;
    g_config_load_rc = 0;
    g_profile_load_rc = 0;
    g_config_save_rc = 0;
    DSD_MEMSET(&g_cfg_svc, 0, sizeof g_cfg_svc);
    DSD_MEMSET(&g_config_metadata, 0, sizeof g_config_metadata);
    g_config_metadata_calls = 0;
}

static UiCtx
make_ctx(dsd_opts* opts, dsd_state* state) {
    UiCtx ctx;
    ctx.opts = opts;
    ctx.state = state;
    return ctx;
}

static int
expect_str(const char* tag, const char* got, const char* want) {
    if (strcmp(got, want) != 0) {
        DSD_FPRINTF(stderr, "%s: got '%s' want '%s'\n", tag, got, want);
        return 1;
    }
    return 0;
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
expect_cmd_string(const char* tag, int want_id, const char* want_payload) {
    int rc = 0;
    rc |= expect_int(tag, g_cmd.calls, 1);
    rc |= expect_int(tag, g_cmd.id, want_id);
    rc |= expect_str(tag, (const char*)g_cmd.data, want_payload);
    return rc;
}

static int32_t
cmd_i32(void) {
    int32_t v = 0;
    assert(g_cmd.n >= sizeof v);
    DSD_MEMCPY(&v, g_cmd.data, sizeof v);
    return v;
}

static uint32_t
cmd_u32(void) {
    uint32_t v = 0;
    assert(g_cmd.n >= sizeof v);
    DSD_MEMCPY(&v, g_cmd.data, sizeof v);
    return v;
}

static uint64_t
cmd_u64(void) {
    uint64_t v = 0;
    assert(g_cmd.n >= sizeof v);
    DSD_MEMCPY(&v, g_cmd.data, sizeof v);
    return v;
}

static double
cmd_double(void) {
    double v = 0.0;
    assert(g_cmd.n >= sizeof v);
    DSD_MEMCPY(&v, g_cmd.data, sizeof v);
    return v;
}

static char*
dup_test_string(const char* s) {
    size_t n = strlen(s) + 1U;
    char* out = (char*)malloc(n);
    assert(out != NULL);
    DSD_MEMCPY(out, s, n);
    return out;
}

static ProfileSelCtx*
make_profile_ctx(const char* path, const char* profile) {
    ProfileSelCtx* pctx = (ProfileSelCtx*)calloc(1, sizeof *pctx);
    assert(pctx != NULL);
    DSD_SNPRINTF(pctx->path, sizeof pctx->path, "%s", path);
    pctx->n = 1;
    pctx->labels = (const char**)calloc(1, sizeof(char*));
    pctx->names = (const char**)calloc(1, sizeof(char*));
    assert(pctx->labels != NULL && pctx->names != NULL);
    pctx->names[0] = dup_test_string(profile);
    pctx->labels[0] = pctx->names[0];
    return pctx;
}

static PulseSelCtx*
make_pulse_ctx(dsd_state* state, const char* first, const char* second) {
    (void)state;
    PulseSelCtx* pctx = (PulseSelCtx*)calloc(1, sizeof *pctx);
    assert(pctx != NULL);
    pctx->n = 2;
    pctx->labels = (const char**)calloc(2, sizeof(char*));
    pctx->names = (const char**)calloc(2, sizeof(char*));
    pctx->bufs = (char**)calloc(2, sizeof(char*));
    assert(pctx->labels != NULL && pctx->names != NULL && pctx->bufs != NULL);
    pctx->names[0] = dup_test_string(first);
    pctx->names[1] = dup_test_string(second);
    pctx->bufs[0] = dup_test_string("label-buffer-0");
    pctx->bufs[1] = dup_test_string("label-buffer-1");
    pctx->labels[0] = pctx->bufs[0];
    pctx->labels[1] = pctx->bufs[1];
    return pctx;
}

static int
test_path_and_file_callbacks(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    static UiCtx ctx;
    ctx = make_ctx(&opts, &state);

    reset_capture();
    cb_event_log_set(&ctx, "");
    rc |= expect_int("empty event path no command", g_cmd.calls, 0);

    reset_capture();
    cb_event_log_set(&ctx, "/tmp/events.log");
    rc |= expect_cmd_string("event path command", DSD_APP_CMD_EVENT_LOG_SET, "/tmp/events.log");

    reset_capture();
    cb_static_wav(&ctx, "static.wav");
    rc |= expect_cmd_string("static wav command", DSD_APP_CMD_WAV_STATIC_OPEN, "static.wav");

    reset_capture();
    cb_raw_wav(&ctx, "raw.wav");
    rc |= expect_cmd_string("raw wav command", DSD_APP_CMD_WAV_RAW_OPEN, "raw.wav");

    reset_capture();
    cb_dsp_out(&ctx, "capture-base");
    rc |= expect_cmd_string("dsp out command", DSD_APP_CMD_DSP_OUT_SET, "capture-base");

    reset_capture();
    cb_import_chan(&ctx, "channels.csv");
    rc |= expect_cmd_string("channel import command", DSD_APP_CMD_IMPORT_CHANNEL_MAP, "channels.csv");

    reset_capture();
    cb_import_src(&ctx, "sources.csv");
    rc |= expect_cmd_string("source import command", DSD_APP_CMD_IMPORT_SRC_LIST, "sources.csv");
    rc |= expect_str("source import status", g_status, "Importing source ID list...");

    reset_capture();
    cb_import_src(&ctx, "");
    cb_import_src(&ctx, NULL);
    rc |= expect_int("source cancel no status", g_status_calls, 0);

    reset_capture();
    cb_import_group(&ctx, "groups.csv");
    rc |= expect_cmd_string("group import command", DSD_APP_CMD_IMPORT_GROUP_LIST, "groups.csv");

    /* With files that are shared an import can be refused, and says so; everybody else is told what they were. */
    static void (*const importers[])(void*, const char*) = {cb_import_chan, cb_import_group, cb_import_src,
                                                            cb_import_p25_bandplan};
    static const char* const importing[] = {"Importing channel map...", "Importing group list...",
                                            "Importing source ID list...", "Importing P25 band plan..."};
    for (size_t i = 0; i < sizeof importers / sizeof importers[0]; i++) {
        g_submit_result = DSD_APP_COMMAND_SUBMIT_REJECTED;
        importers[i](&ctx, "list.csv");
        rc |= expect_str("refused import, not shared", g_status, importing[i]);
        g_lists = DSD_APP_LISTS_LIBRARY;
        g_managed_refusal = "in use by the desktop window";
        importers[i](&ctx, "list.csv");
        rc |= expect_str("refused import", g_status, "Nothing was imported: the file is in use by the desktop window.");
        g_managed_refusal = "not protected: the list of files in use cannot be written (No space left on device)";
        importers[i](&ctx, "list.csv");
        rc |= expect_str("refused import, a long reason", g_status,
                         "Nothing was imported: the file is not to be used now; the log says why.");
        g_managed_refusal = "";
        importers[i](&ctx, "list.csv");
        rc |= expect_str("import without a session", g_status,
                         "The decoder is not accepting commands; nothing was imported.");
        g_submit_result = DSD_APP_COMMAND_SUBMIT_QUEUED;
        importers[i](&ctx, "list.csv");
        rc |= expect_str("shared import", g_status, importing[i]);
        g_lists = DSD_APP_LISTS_OLD;
    }

    reset_capture();
    cb_keys_dec(&ctx, "keys-dec.csv");
    rc |= expect_cmd_string("keys dec command", DSD_APP_CMD_IMPORT_KEYS_DEC, "keys-dec.csv");

    reset_capture();
    cb_keys_hex(&ctx, "keys-hex.csv");
    rc |= expect_cmd_string("keys hex command", DSD_APP_CMD_IMPORT_KEYS_HEX, "keys-hex.csv");

    reset_capture();
    cb_io_save_symbol_capture(&ctx, "symbols.bin");
    rc |= expect_cmd_string("symbol capture command", DSD_APP_CMD_SYMCAP_OPEN, "symbols.bin");

    reset_capture();
    cb_switch_to_wav(&ctx, "input.wav");
    rc |= expect_cmd_string("wav input command", DSD_APP_CMD_INPUT_WAV_SET, "input.wav");

    reset_capture();
    cb_switch_to_symbol(&ctx, "capture.bin");
    rc |= expect_cmd_string("symbol bin route", DSD_APP_CMD_SYMBOL_IN_OPEN, "capture.bin");

    reset_capture();
    cb_switch_to_symbol(&ctx, "stream.raw");
    rc |= expect_cmd_string("symbol stream route", DSD_APP_CMD_INPUT_SYM_STREAM_SET, "stream.raw");

    reset_capture();
    cb_switch_to_symbol(&ctx, "stream.sym");
    rc |= expect_cmd_string("symbol sym stream route", DSD_APP_CMD_INPUT_SYM_STREAM_SET, "stream.sym");

    /* Nothing appends ".bin" to a capture the operator named, so an unsuffixed path
       is a capture, not a stream. */
    reset_capture();
    cb_switch_to_symbol(&ctx, "site-769");
    rc |= expect_cmd_string("unsuffixed capture route", DSD_APP_CMD_SYMBOL_IN_OPEN, "site-769");

    return rc;
}

/* A config that the session has to leave as it is: said as that, not as a failure. */
static int
test_config_save_kept(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    UiCtx ctx = make_ctx(&opts, &state);

    reset_capture();
    g_config_save_rc = DSD_APP_CONFIG_SAVE_KEPT;
    cb_config_save_as(&ctx, "/tmp/save.toml");
    return expect_str("config save kept status", g_status, UI_CONFIG_SAVE_KEPT_TEXT);
}

static int
test_config_callbacks_apply_and_report_failures(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    static UiCtx ctx;
    ctx = make_ctx(&opts, &state);

    reset_capture();
    cb_config_load(&ctx, "");
    rc |= expect_str("config load cancel status", g_status, "Config load canceled");
    rc |= expect_int("config load cancel reads nothing", g_cfg_svc.load_calls, 0);
    rc |= expect_int("config load cancel no command", g_cmd.calls, 0);

    reset_capture();
    g_config_load_rc = -1;
    cb_config_load(&ctx, "/tmp/bad.toml");
    rc |= expect_int("config load failure asks the service", g_cfg_svc.load_calls, 1);
    rc |= expect_str("config load failure", g_status,
                     "Failed to load config (exit autosave held, see log): /tmp/bad.toml");

    /* Issue #672 (B11/B18): the service reads the file and submits it with the autosave it brings
       (APP_CONTROL_CONFIG_FILES pins the payload); the decoder, not this callback, says whether it loaded. */
    reset_capture();
    cb_config_load(&ctx, "/tmp/good.toml");
    rc |= expect_int("config load asks the service once", g_cfg_svc.load_calls, 1);
    rc |= expect_str("config load path", g_cfg_svc.path, "/tmp/good.toml");
    rc |= expect_int("config load sets no autosave of its own", g_config_metadata_calls, 0);
    rc |= expect_int("config load claims nothing", g_status_calls, 0);

    reset_capture();
    cb_config_save_as(&ctx, NULL);
    rc |= expect_str("config save cancel status", g_status, "Config save canceled");
    rc |= expect_int("config save cancel writes nothing", g_cfg_svc.save_calls, 0);

    reset_capture();
    cb_config_save_as(&ctx, "/tmp/save.toml");
    rc |= expect_int("config save asks the service once", g_cfg_svc.save_calls, 1);
    rc |= expect_str("config save path", g_cfg_svc.path, "/tmp/save.toml");
    /* The frame's published pair the menu holds (issue #672, B9). This test defines no snapshot accessor, so a callback
       that acquired one again would not link. */
    rc |= expect_int("config save writes the frame's options", g_cfg_svc.opts == &opts, 1);
    rc |= expect_int("config save writes the frame's state", g_cfg_svc.state == &state, 1);
    rc |= expect_int("config save adopts the file as the autosave", g_cfg_svc.adopt_autosave, 1);
    rc |= expect_str("config save success status", g_status, "Config saved to /tmp/save.toml");

    reset_capture();
    g_config_save_rc = -1;
    cb_config_save_as(&ctx, "/tmp/save-fail.toml");
    rc |= expect_int("config save failure asks the service", g_cfg_svc.save_calls, 1);
    rc |= expect_str("config save failure status", g_status, "Failed to save config to /tmp/save-fail.toml");

    /* Issue #1024: written, but the queue did not take the autosave change. */
    reset_capture();
    g_config_save_rc = 1;
    cb_config_save_as(&ctx, "/tmp/save.toml");
    rc |=
        expect_str("config save unnamed status", g_status, "Config saved; autosave target not changed: /tmp/save.toml");

    reset_capture();
    ProfileSelCtx* pctx = make_profile_ctx("/tmp/profiles.toml", "mobile");
    answer_owned_chooser(chooser_done_config_profile, pctx, config_profile_ctx_dispose, 0);
    rc |= expect_int("profile load asks the service once", g_cfg_svc.profile_calls, 1);
    rc |= expect_str("profile load path", g_cfg_svc.path, "/tmp/profiles.toml");
    rc |= expect_str("profile load names the profile", g_cfg_svc.profile, "mobile");
    rc |= expect_int("profile load sets no autosave of its own", g_config_metadata_calls, 0);
    rc |= expect_int("profile load claims nothing", g_status_calls, 0);

    reset_capture();
    pctx = make_profile_ctx("/tmp/profiles.toml", "field");
    g_profile_load_rc = -1;
    answer_owned_chooser(chooser_done_config_profile, pctx, config_profile_ctx_dispose, 0);
    rc |= expect_int("profile failure asks the service", g_cfg_svc.profile_calls, 1);
    rc |= expect_str("profile load failure", g_status,
                     "Failed to load profile (exit autosave held, see log): field from /tmp/profiles.toml");

    /* Issue #1043: a section name holding an escape is looked up as it is and shown with it as '?'. */
    reset_capture();
    pctx = make_profile_ctx("/tmp/profiles.toml", "fi\x1b[2Jeld");
    g_profile_load_rc = -1;
    answer_owned_chooser(chooser_done_config_profile, pctx, config_profile_ctx_dispose, 0);
    rc |= expect_str("profile failure: the name looked up as it is", g_cfg_svc.profile, "fi\x1b[2Jeld");
    rc |= expect_str("profile failure: the name shown without its escape", g_status,
                     "Failed to load profile (exit autosave held, see log): fi?[2Jeld from /tmp/profiles.toml");

    /* Issue #1024: a listed name far too long to load comes after the outcome, which shows first. */
    reset_capture();
    static char long_name[400];
    DSD_MEMSET(long_name, 'p', sizeof long_name - 1U);
    long_name[sizeof long_name - 1U] = '\0';
    pctx = make_profile_ctx("/tmp/profiles.toml", long_name);
    g_profile_load_rc = -1;
    answer_owned_chooser(chooser_done_config_profile, pctx, config_profile_ctx_dispose, 0);
    static const char k_lead[] = "Failed to load profile (exit autosave held, see log): ";
    rc |= expect_int("long profile failure: the outcome leads", strncmp(g_status, k_lead, sizeof k_lead - 1U), 0);
    rc |= expect_int("long profile failure: the path still shows", strstr(g_status, " from /tmp/profiles.toml") != NULL,
                     1);

    reset_capture();
    pctx = make_profile_ctx("/tmp/profiles.toml", "base");
    answer_owned_chooser(chooser_done_config_profile, pctx, config_profile_ctx_dispose, -1);
    rc |= expect_int("profile cancel reads nothing", g_cfg_svc.profile_calls, 0);
    rc |= expect_int("profile cancel no status", g_status_calls, 0);

    return rc;
}

static int
test_typed_callbacks_clamp_and_cancel(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    static UiCtx ctx;
    ctx = make_ctx(&opts, &state);

    reset_capture();
    cb_setmod_bw(&ctx, 0, 1234);
    rc |= expect_int("canceled setmod no command", g_cmd.calls, 0);

    reset_capture();
    cb_setmod_bw(&ctx, 1, 40000);
    rc |= expect_int("setmod command", g_cmd.id, DSD_APP_CMD_RIGCTL_SET_MOD_BW);
    rc |= expect_int("setmod clamped", cmd_i32(), 25000);
    rc |= expect_int("setmod adjusted status", strstr(g_status, "adjusted") != NULL, 1);

    /* A typed hold outside 0..16777215 is refused, never clamped: a bound would hold an ID nobody typed (-7 used to
       release the hold, and a number past 24 bits to hold 2147483647). */
    reset_capture();
    cb_tg_hold(&ctx, 1, -7);
    rc |= expect_int("negative tg hold sends nothing", g_cmd.calls, 0);
    rc |= expect_int("negative tg hold refused status", strstr(g_status, "refused") != NULL, 1);

    reset_capture();
    cb_tg_hold(&ctx, 1, 16777216);
    rc |= expect_int("tg hold past 24 bits sends nothing", g_cmd.calls, 0);
    rc |= expect_int("tg hold past 24 bits refused status", strstr(g_status, "refused") != NULL, 1);

    reset_capture();
    cb_tg_hold(&ctx, 1, 16777215);
    rc |= expect_int("tg hold command", g_cmd.id, DSD_APP_CMD_TG_HOLD_SET);
    rc |= expect_int("tg hold largest id", (int)cmd_u32(), 16777215);

    reset_capture();
    cb_tg_hold(&ctx, 1, 0);
    rc |= expect_int("tg hold zero releases", g_cmd.id, DSD_APP_CMD_TG_HOLD_SET);
    rc |= expect_int("tg hold zero value", (int)cmd_u32(), 0);

    reset_capture();
    cb_hangtime(&ctx, 1, -1.25);
    rc |= expect_int("hangtime command", g_cmd.id, DSD_APP_CMD_HANGTIME_SET);
    rc |= expect_int("hangtime clamped", cmd_double() == 0.0, 1);

    reset_capture();
    cb_slot_pref(&ctx, 1, 7);
    rc |= expect_int("slot pref command", g_cmd.id, DSD_APP_CMD_SLOT_PREF_SET);
    rc |= expect_int("slot pref clamped zero-based", cmd_i32(), 1);

    reset_capture();
    cb_scan_voice_qualify(&ctx, 0, 1500);
    rc |= expect_int("canceled voice qualify no command", g_cmd.calls, 0);

    reset_capture();
    cb_scan_voice_qualify(&ctx, 1, 50);
    rc |= expect_int("voice qualify command", g_cmd.id, DSD_APP_CMD_SCAN_VOICE_QUALIFY_MS_SET);
    rc |= expect_int("voice qualify clamped low", cmd_i32(), 100);
    rc |= expect_int("voice qualify adjusted status", strstr(g_status, "adjusted") != NULL, 1);

    reset_capture();
    cb_scan_voice_qualify(&ctx, 1, 9999999);
    rc |= expect_int("voice qualify high command", g_cmd.id, DSD_APP_CMD_SCAN_VOICE_QUALIFY_MS_SET);
    rc |= expect_int("voice qualify clamped high", cmd_i32(), 600000);
    rc |= expect_int("voice qualify high adjusted status", strstr(g_status, "adjusted") != NULL, 1);

    reset_capture();
    cb_scan_voice_qualify(&ctx, 1, 1500);
    rc |= expect_int("voice qualify kept command", g_cmd.id, DSD_APP_CMD_SCAN_VOICE_QUALIFY_MS_SET);
    rc |= expect_int("voice qualify kept", cmd_i32(), 1500);
    rc |= expect_int("voice qualify applying status", strstr(g_status, "Applying voice qualify") != NULL, 1);

    reset_capture();
    cb_scan_voice_hold(&ctx, 0, 2500);
    rc |= expect_int("canceled voice hold no command", g_cmd.calls, 0);

    reset_capture();
    cb_scan_voice_hold(&ctx, 1, 50);
    rc |= expect_int("voice hold command", g_cmd.id, DSD_APP_CMD_SCAN_VOICE_HOLD_MS_SET);
    rc |= expect_int("voice hold clamped low", cmd_i32(), 100);
    rc |= expect_int("voice hold adjusted status", strstr(g_status, "adjusted") != NULL, 1);

    reset_capture();
    cb_scan_voice_hold(&ctx, 1, 9999999);
    rc |= expect_int("voice hold high command", g_cmd.id, DSD_APP_CMD_SCAN_VOICE_HOLD_MS_SET);
    rc |= expect_int("voice hold clamped high", cmd_i32(), 600000);
    rc |= expect_int("voice hold high adjusted status", strstr(g_status, "adjusted") != NULL, 1);

    reset_capture();
    cb_scan_voice_hold(&ctx, 1, 2500);
    rc |= expect_int("voice hold kept command", g_cmd.id, DSD_APP_CMD_SCAN_VOICE_HOLD_MS_SET);
    rc |= expect_int("voice hold kept", cmd_i32(), 2500);
    rc |= expect_int("voice hold applying status", strstr(g_status, "Applying voice hold") != NULL, 1);

    /* The NFM max gap (issue #756) goes to the command as typed, which refuses a value out of range with the reason
       rather than the prompt clamping it. */
    reset_capture();
    cb_analog_record_max_gap(&ctx, 0, 2000);
    rc |= expect_int("canceled nfm pause hold no command", g_cmd.calls, 0);
    const int k_gaps[] = {2000, 0, -5, 10001};
    for (size_t i = 0; i < sizeof k_gaps / sizeof k_gaps[0]; i++) {
        reset_capture();
        cb_analog_record_max_gap(&ctx, 1, k_gaps[i]);
        rc |= expect_int("nfm pause hold command", g_cmd.id, DSD_APP_CMD_ANALOG_RECORD_MAX_GAP_SET);
        rc |= expect_int("nfm pause hold as typed", cmd_i32(), k_gaps[i]);
    }

    /* The NFM pre-roll (issue #668) goes to the command as typed too. */
    reset_capture();
    cb_analog_record_preroll(&ctx, 0, 200);
    rc |= expect_int("canceled nfm pre-roll no command", g_cmd.calls, 0);
    const int k_prerolls[] = {200, 0, -5, 1001};
    for (size_t i = 0; i < sizeof k_prerolls / sizeof k_prerolls[0]; i++) {
        reset_capture();
        cb_analog_record_preroll(&ctx, 1, k_prerolls[i]);
        rc |= expect_int("nfm pre-roll command", g_cmd.id, DSD_APP_CMD_ANALOG_RECORD_PREROLL_SET);
        rc |= expect_int("nfm pre-roll as typed", cmd_i32(), k_prerolls[i]);
    }

    return rc;
}

/* The six stream-key callbacks (issue #1037): a value is sent whole and the status says whether the queue took it; a
   prompt that refused an overflow sends nothing and says why; a cancel or an empty field says nothing. */
static int
test_stream_key_callbacks_report_the_outcome(UiCtx* ctx) {
    static const struct {
        void (*cb)(void*, const char*);
        const char* name;
        int id;
        int max;
    } keys[] = {
        {cb_tyt_ap, "TYT AP keystream", DSD_APP_CMD_KEY_TYT_AP_SET, 255},
        {cb_retevis_rc2, "Retevis AP keystream", DSD_APP_CMD_KEY_RETEVIS_RC2_SET, 255},
        {cb_tyt_ep, "TYT EP keystream", DSD_APP_CMD_KEY_TYT_EP_SET, 255},
        {cb_ken_scr, "Kenwood scrambler keystream", DSD_APP_CMD_KEY_KEN_SCR_SET, 127},
        {cb_anytone_bp, "Anytone BP keystream", DSD_APP_CMD_KEY_ANYTONE_BP_SET, 127},
        {cb_xor_ks, "XOR keystream", DSD_APP_CMD_KEY_XOR_SET, 255},
    };

    int rc = 0;
    char want[160];
    for (size_t i = 0; i < sizeof keys / sizeof keys[0]; i++) {
        reset_capture();
        keys[i].cb(ctx, "1234");
        rc |= expect_cmd_string("stream key queued", keys[i].id, "1234");
        DSD_SNPRINTF(want, sizeof want, "%s set requested", keys[i].name);
        rc |= expect_str("stream key queued status", g_status, want);

        reset_capture();
        g_submit_result = DSD_APP_COMMAND_SUBMIT_REJECTED;
        keys[i].cb(ctx, "1234");
        rc |= expect_int("stream key rejected was submitted", g_cmd.calls, 1);
        DSD_SNPRINTF(want, sizeof want, "%s not sent: the decoder is not accepting commands", keys[i].name);
        rc |= expect_str("stream key rejected status", g_status, want);

        reset_capture();
        g_overflow_refused = UI_PROMPT_WHOLE_TOO_LONG;
        keys[i].cb(ctx, NULL);
        rc |= expect_int("stream key overflow sends nothing", g_cmd.calls, 0);
        DSD_SNPRINTF(want, sizeof want, "%s not sent: longer than %d characters", keys[i].name, keys[i].max);
        rc |= expect_str("stream key overflow status", g_status, want);

        reset_capture();
        keys[i].cb(ctx, NULL);
        rc |= expect_int("stream key cancel sends nothing", g_cmd.calls, 0);
        rc |= expect_int("stream key cancel says nothing", g_status_calls, 0);

        reset_capture();
        g_overflow_refused = UI_PROMPT_WHOLE_UNKEPT;
        keys[i].cb(ctx, NULL);
        rc |= expect_int("stream key unkept character sends nothing", g_cmd.calls, 0);
        DSD_SNPRINTF(want, sizeof want, "%s not sent: contains a character the field cannot hold", keys[i].name);
        rc |= expect_str("stream key unkept character status", g_status, want);

        reset_capture();
        keys[i].cb(ctx, "");
        rc |= expect_int("stream key empty sends nothing", g_cmd.calls, 0);
        rc |= expect_int("stream key empty says nothing", g_status_calls, 0);

        /* Blanks alone are no key: nothing is sent, as for an empty field. */
        reset_capture();
        keys[i].cb(ctx, "\t");
        rc |= expect_int("stream key tab only sends nothing", g_cmd.calls, 0);
        rc |= expect_int("stream key tab only says nothing", g_status_calls, 0);
        reset_capture();
        keys[i].cb(ctx, " \f\v ");
        rc |= expect_int("stream key blanks only sends nothing", g_cmd.calls, 0);
    }
    return rc;
}

static int
test_key_callbacks_validate_and_pack(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    static UiCtx ctx;
    ctx = make_ctx(&opts, &state);
    static const char tyt_ap_value[] = "fixture-tyt-ap";
    static const char retevis_rc2_value[] = "fixture-retevis-rc2";
    static const char tyt_ep_value[] = "fixture-tyt-ep";

    reset_capture();
    cb_tyt_ap(&ctx, "");
    rc |= expect_int("empty tyt ap no command", g_cmd.calls, 0);

    reset_capture();
    cb_tyt_ap(&ctx, tyt_ap_value);
    rc |= expect_cmd_string("tyt ap command", DSD_APP_CMD_KEY_TYT_AP_SET, tyt_ap_value);

    reset_capture();
    cb_retevis_rc2(&ctx, retevis_rc2_value);
    rc |= expect_cmd_string("retevis rc2 command", DSD_APP_CMD_KEY_RETEVIS_RC2_SET, retevis_rc2_value);

    reset_capture();
    cb_tyt_ep(&ctx, tyt_ep_value);
    rc |= expect_cmd_string("tyt ep command", DSD_APP_CMD_KEY_TYT_EP_SET, tyt_ep_value);

    reset_capture();
    cb_ken_scr(&ctx, "123456789");
    rc |= expect_cmd_string("kenwood scrambler command", DSD_APP_CMD_KEY_KEN_SCR_SET, "123456789");

    reset_capture();
    cb_anytone_bp(&ctx, "1A2B");
    rc |= expect_cmd_string("anytone bp command", DSD_APP_CMD_KEY_ANYTONE_BP_SET, "1A2B");

    reset_capture();
    cb_xor_ks(&ctx, "4:01020304");
    rc |= expect_cmd_string("xor keystream command", DSD_APP_CMD_KEY_XOR_SET, "4:01020304");

    rc |= test_stream_key_callbacks_report_the_outcome(&ctx);

    reset_capture();
    cb_key_basic(&ctx, 1, 999);
    rc |= expect_int("basic key command", g_cmd.id, DSD_APP_CMD_KEY_BASIC_SET);
    rc |= expect_int("basic key clamp", (int)cmd_u32(), 255);

    /* A negative number is refused; it used to wrap to the clamp ceiling. */
    reset_capture();
    cb_key_basic(&ctx, 1, -1);
    rc |= expect_int("negative basic key posts nothing", g_cmd.calls, 0);
    rc |= expect_int("negative basic key toasts", g_status_calls, 1);

    reset_capture();
    cb_key_scrambler(&ctx, 1, 999999);
    rc |= expect_int("scrambler key command", g_cmd.id, DSD_APP_CMD_KEY_SCRAMBLER_SET);
    rc |= expect_int("scrambler key clamp", (int)cmd_u32(), 0x7FFF);

    reset_capture();
    cb_key_scrambler(&ctx, 1, -1);
    rc |= expect_int("negative scrambler key posts nothing", g_cmd.calls, 0);
    rc |= expect_int("negative scrambler key toasts", g_status_calls, 1);

    reset_capture();
    cb_key_rc4des(&ctx, "not-hex");
    rc |= expect_int("invalid rc4des no command", g_cmd.calls, 0);

    reset_capture();
    cb_key_rc4des(&ctx, "1A2B");
    rc |= expect_int("rc4des command", g_cmd.id, DSD_APP_CMD_KEY_RC4DES_SET);
    rc |= expect_int("rc4des value", cmd_u64() == 0x1A2BULL, 1);

    reset_capture();
    HyCtx* hc = (HyCtx*)calloc(1, sizeof *hc);
    assert(hc != NULL);
    hc->c = &ctx;
    cb_hytera_step(hc, "not-hex");
    rc |= expect_int("invalid hytera reprompts", g_prompt.calls, 1);
    rc |= expect_int("invalid hytera no command", g_cmd.calls, 0);
    cb_hytera_step(hc, "10");
    cb_hytera_step(hc, "20");
    cb_hytera_step(hc, "30");
    cb_hytera_step(hc, "40");
    rc |= expect_int("hytera command", g_cmd.id, DSD_APP_CMD_KEY_HYTERA_SET);
    uint64_t hy[5] = {0};
    DSD_MEMCPY(hy, g_cmd.data, sizeof hy);
    rc |= expect_int("hytera H", hy[0] == 0x10ULL, 1);
    rc |= expect_int("hytera K1", hy[1] == 0x10ULL, 1);
    rc |= expect_int("hytera K4", hy[4] == 0x40ULL, 1);

    reset_capture();
    AesCtx* ac = (AesCtx*)calloc(1, sizeof *ac);
    assert(ac != NULL);
    ac->c = &ctx;
    cb_aes_step(ac, "bad-hex");
    rc |= expect_int("invalid aes reprompts", g_prompt.calls, 1);
    rc |= expect_str("invalid aes keeps bad prefill", g_prompt.prefill, "bad-hex");
    rc |= expect_int("invalid aes no command", g_cmd.calls, 0);
    cb_aes_step(ac, "1");
    cb_aes_step(ac, "2");
    cb_aes_step(ac, "3");
    cb_aes_step(ac, "4");
    rc |= expect_int("aes command", g_cmd.id, DSD_APP_CMD_KEY_AES_SET);
    uint64_t aes[4] = {0};
    DSD_MEMCPY(aes, g_cmd.data, sizeof aes);
    rc |= expect_int("aes K1", aes[0] == 1ULL, 1);
    rc |= expect_int("aes K4", aes[3] == 4ULL, 1);

    reset_capture();
    state.p2_sysid = 0x2AAU;
    state.p2_cc = 0x3BBU;
    P2Ctx* pc = (P2Ctx*)calloc(1, sizeof *pc);
    assert(pc != NULL);
    pc->c = &ctx;
    cb_p2_step(pc, "12345");
    rc |= expect_int("p2 sysid prompt", g_prompt.calls, 1);
    rc |= expect_str("p2 sysid prefill", g_prompt.prefill, "2AA");
    cb_p2_step(pc, "678");
    rc |= expect_str("p2 cc prefill", g_prompt.prefill, "3BB");
    cb_p2_step(pc, "9AB");
    rc |= expect_int("p2 params command", g_cmd.id, DSD_APP_CMD_P25_P2_PARAMS_SET);
    uint64_t p2[3] = {0};
    DSD_MEMCPY(p2, g_cmd.data, sizeof p2);
    rc |= expect_int("p2 wacn", p2[0] == 0x12345ULL, 1);
    rc |= expect_int("p2 sysid", p2[1] == 0x678ULL, 1);
    rc |= expect_int("p2 cc", p2[2] == 0x9ABULL, 1);

    return rc;
}

static int
test_network_and_io_callbacks_pack_payloads(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    opts.udp_portno = 4567;
    opts.tcp_portno = 3456;
    static UiCtx ctx;
    ctx = make_ctx(&opts, &state);

    reset_capture();
    UdpOutCtx* uo = (UdpOutCtx*)calloc(1, sizeof *uo);
    assert(uo != NULL);
    uo->c = &ctx;
    cb_udp_out_host(uo, "127.0.0.1");
    rc |= expect_int("udp out prompts for port", g_prompt.calls, 1);
    rc |= expect_int("udp out default port", g_prompt.initial_int, 4567);
    assert(g_prompt.int_cb != NULL);
    g_prompt.int_cb(g_prompt.user, 1, 9999);
    rc |= expect_int("udp out command", g_cmd.id, DSD_APP_CMD_UDP_OUT_CFG);

    struct {
        char host[256];
        int32_t port;
    } hp;

    DSD_MEMCPY(&hp, g_cmd.data, sizeof hp);
    rc |= expect_str("udp out host", hp.host, "127.0.0.1");
    rc |= expect_int("udp out port", hp.port, 9999);

    reset_capture();
    TcpLinkCtx* tc = (TcpLinkCtx*)calloc(1, sizeof *tc);
    assert(tc != NULL);
    tc->c = &ctx;
    cb_tcp_host(tc, "radio.local");
    rc |= expect_int("tcp prompts for port", g_prompt.calls, 1);
    rc |= expect_int("tcp default port", g_prompt.initial_int, 3456);
    assert(g_prompt.int_cb != NULL);
    g_prompt.int_cb(g_prompt.user, 1, 7355);
    rc |= expect_int("tcp command", g_cmd.id, DSD_APP_CMD_TCP_CONNECT_AUDIO_CFG);
    DSD_MEMCPY(&hp, g_cmd.data, sizeof hp);
    rc |= expect_str("tcp host", hp.host, "radio.local");
    rc |= expect_int("tcp port", hp.port, 7355);

    reset_capture();
    opts.udp_in_portno = 2468;
    UdpInCtx* ui = (UdpInCtx*)calloc(1, sizeof *ui);
    assert(ui != NULL);
    ui->c = &ctx;
    cb_udp_in_addr(ui, "0.0.0.0");
    rc |= expect_int("udp in prompts for port", g_prompt.calls, 1);
    rc |= expect_int("udp in default port", g_prompt.initial_int, 2468);
    assert(g_prompt.int_cb != NULL);
    g_prompt.int_cb(g_prompt.user, 1, 8899);
    rc |= expect_int("udp in command", g_cmd.id, DSD_APP_CMD_UDP_INPUT_CFG);
    DSD_MEMCPY(&hp, g_cmd.data, sizeof hp);
    rc |= expect_str("udp in bind", hp.host, "0.0.0.0");
    rc |= expect_int("udp in port", hp.port, 8899);

    reset_capture();
    opts.rigctlportno = 4444;
    RigCtx* rig_ok = (RigCtx*)calloc(1, sizeof *rig_ok);
    assert(rig_ok != NULL);
    rig_ok->c = &ctx;
    cb_rig_host(rig_ok, "rig.local");
    rc |= expect_int("rig prompts for port", g_prompt.calls, 1);
    rc |= expect_int("rig default port", g_prompt.initial_int, 4444);
    assert(g_prompt.int_cb != NULL);
    g_prompt.int_cb(g_prompt.user, 1, 4555);
    rc |= expect_int("rig command", g_cmd.id, DSD_APP_CMD_RIGCTL_CONNECT_CFG);
    DSD_MEMCPY(&hp, g_cmd.data, sizeof hp);
    rc |= expect_str("rig host", hp.host, "rig.local");
    rc |= expect_int("rig port", hp.port, 4555);

    reset_capture();
    RigCtx* rig = (RigCtx*)calloc(1, sizeof *rig);
    assert(rig != NULL);
    rig->c = &ctx;
    cb_rig_host(rig, "");
    rc |= expect_int("empty rig host frees without prompt", g_prompt.calls, 0);
    rc |= expect_int("empty rig host no command", g_cmd.calls, 0);

    return rc;
}

/* B6 (issue #518 voice level): the gain prompts send the value as typed, a double with its fraction (the digital one
   used to send (int32_t)g, so 0.5 applied auto). B5: a value the gain's rule refuses is reported with the range and
   sends nothing, never clamped (the digital gain refuses 0 < g < 0.001; the analog gain takes anything under 1 as
   auto). The prompt itself refuses nan/inf text before this. */
static int
expect_gain_sent(const char* tag, int want_id, double want) {
    int rc = expect_int(tag, g_cmd.calls, 1);
    rc |= expect_int(tag, g_cmd.id, want_id);
    rc |= expect_int(tag, (int)g_cmd.n, (int)sizeof(double));
    /* No gain setting is negative, so a typed -0 is sent as +0 (auto). */
    if (g_cmd.calls == 1 && g_cmd.n >= sizeof(double)
        && (!(fabs(cmd_double() - want) < 1e-12) || signbit(cmd_double()))) {
        DSD_FPRINTF(stderr, "%s: sent %.12g want %.12g\n", tag, cmd_double(), want);
        rc = 1;
    }
    return rc;
}

static int
expect_gain_refused(const char* tag, const char* want_status) {
    int rc = expect_int(tag, g_cmd.calls, 0);
    rc |= expect_str(tag, g_status, want_status);
    return rc;
}

static int
test_gain_prompt_callbacks(UiCtx* ctx) {
    int rc = 0;
    const double dig_ok[] = {0.001, 0.0011, 0.5, 2.5, 50.0};
    for (size_t i = 0; i < sizeof dig_ok / sizeof dig_ok[0]; i++) {
        reset_capture();
        cb_gain_dig(ctx, 1, dig_ok[i]);
        rc |= expect_gain_sent("digital gain sent as typed", DSD_APP_CMD_GAIN_SET, dig_ok[i]);
    }
    reset_capture();
    cb_gain_dig(ctx, 1, 0.5);
    rc |= expect_str("digital gain status keeps the fraction", g_status, "Applying digital gain: 0.5");
    reset_capture();
    cb_gain_dig(ctx, 1, 0.0);
    rc |= expect_gain_sent("digital gain 0 is auto", DSD_APP_CMD_GAIN_SET, 0.0);
    rc |= expect_str("digital gain auto status", g_status, "Applying digital gain: auto");
    reset_capture();
    cb_gain_dig(ctx, 1, -0.0);
    rc |= expect_gain_sent("digital gain -0 is auto", DSD_APP_CMD_GAIN_SET, 0.0);
    rc |= expect_str("digital gain -0 status", g_status, "Applying digital gain: auto");
    const double dig_bad[] = {0.0004, 1e-50, 50.0001, 70.0, -1.0, 1e39, NAN, INFINITY, -INFINITY};
    for (size_t i = 0; i < sizeof dig_bad / sizeof dig_bad[0]; i++) {
        reset_capture();
        cb_gain_dig(ctx, 1, dig_bad[i]);
        rc |= expect_gain_refused("digital gain refused", "Digital gain must be 0 (auto) or 0.001..50");
    }
    reset_capture();
    cb_gain_dig(ctx, 0, 0.0);
    rc |= expect_int("digital gain prompt cancelled sends nothing", g_cmd.calls, 0);

    /* The analog gain keeps -n's rule: anything under 1 is auto, sent as 0. */
    const struct {
        double value;
        double want;
    } ana_ok[] = {{1.0, 1.0}, {1.5, 1.5}, {37.5, 37.5}, {100.0, 100.0}, {0.0, 0.0}, {0.5, 0.0}, {-3.0, 0.0}};

    for (size_t i = 0; i < sizeof ana_ok / sizeof ana_ok[0]; i++) {
        reset_capture();
        cb_gain_ana(ctx, 1, ana_ok[i].value);
        rc |= expect_gain_sent("analog gain sent (under 1 is auto)", DSD_APP_CMD_AGAIN_SET, ana_ok[i].want);
    }
    reset_capture();
    cb_gain_ana(ctx, 1, 0.5);
    rc |= expect_str("analog gain under 1 status", g_status, "Applying analog gain: auto");
    reset_capture();
    cb_gain_ana(ctx, 1, 37.5);
    rc |= expect_str("analog gain status keeps the fraction", g_status, "Applying analog gain: 37.5");
    const double ana_bad[] = {100.5, 150.0, 1e39, NAN, INFINITY, -INFINITY};
    for (size_t i = 0; i < sizeof ana_bad / sizeof ana_bad[0]; i++) {
        reset_capture();
        cb_gain_ana(ctx, 1, ana_bad[i]);
        rc |= expect_gain_refused("analog gain refused", "Analog gain must be 0 (auto) or 1..100");
    }
    return rc;
}

static int
test_gain_rtl_and_env_callbacks(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    static UiCtx ctx;
    ctx = make_ctx(&opts, &state);

    rc |= test_gain_prompt_callbacks(&ctx);

    reset_capture();
    cb_input_vol(&ctx, 1, 99);
    rc |= expect_int("input volume command", g_cmd.id, DSD_APP_CMD_INPUT_VOL_SET);
    rc |= expect_int("input volume upper clamp", cmd_i32(), 16);

    /* The RTL-SDR as typed: an index, a serial (a serial of digits through serial=), or the hint and the prompt again
       with the text kept. A blank field or a cancel sends nothing. */
    {
        reset_capture();
        g_dev_prompt_calls = 0;
        cb_rtl_dev_text(&ctx, "2");
        rc |= expect_int("rtl dev index command", g_cmd.id, DSD_APP_CMD_RTL_SET_DEV);
        rc |= expect_int("rtl dev index value", cmd_i32(), 2);

        static const struct {
            const char* typed;
            const char* serial;
        } k_serials[] = {{"00000001", "00000001"}, {"serial=1090", "1090"}, {"A1B2", "A1B2"}, {"SN 1#", "SN 1#"}};

        for (size_t i = 0; i < sizeof k_serials / sizeof k_serials[0]; i++) {
            reset_capture();
            cb_rtl_dev_text(&ctx, k_serials[i].typed);
            rc |= expect_int("rtl dev serial command", g_cmd.id, DSD_APP_CMD_RTL_SET_DEV_SERIAL);
            rc |= expect_str("rtl dev serial value", (const char*)g_cmd.data, k_serials[i].serial);
        }
        static const char* const blanks[] = {NULL, ""};
        for (size_t i = 0; i < sizeof blanks / sizeof blanks[0]; i++) {
            reset_capture();
            cb_rtl_dev_text(&ctx, blanks[i]);
            rc |= expect_int("rtl dev blank sends nothing", g_cmd.calls + g_status_calls + g_dev_prompt_calls, 0);
        }
        static const char* const refused[] = {"A:B", "serial=", " A", "A\"B"};
        for (size_t i = 0; i < sizeof refused / sizeof refused[0]; i++) {
            reset_capture();
            g_dev_prompt_calls = 0;
            cb_rtl_dev_text(&ctx, refused[i]);
            rc |= expect_int("rtl dev refused sends nothing", g_cmd.calls, 0);
            rc |= expect_str("rtl dev refused says what to enter", g_status,
                             "Enter an index like 0 or a serial like 00000001");
            rc |= expect_int("rtl dev refused reopens", g_dev_prompt_calls, 1);
            rc |= expect_str("rtl dev refused keeps the text", g_dev_prompt_prefill, refused[i]);
        }
    }

    /* The frequency as typed (issue #670): MHz, or Hz from 1000000 up. A blank field cancels silently; a refusal says
       why and reopens the prompt with the text kept, so a typo is fixed in place. */
    {
        static const char* const blanks[] = {NULL, "", "   "};
        for (size_t i = 0; i < sizeof blanks / sizeof blanks[0]; i++) {
            reset_capture();
            cb_rtl_freq_text(&ctx, blanks[i]);
            rc |= expect_int("rtl freq blank sends nothing", g_cmd.calls, 0);
            rc |= expect_int("rtl freq blank says nothing", g_status_calls, 0);
            rc |= expect_int("rtl freq blank does not reopen", g_freq_prompt_calls, 0);
        }
        reset_capture();
        cb_rtl_freq_text(&ctx, "146.52");
        rc |= expect_int("rtl freq MHz command", g_cmd.id, DSD_APP_CMD_RTL_SET_FREQ);
        rc |= expect_int("rtl freq MHz value", (int)cmd_u32(), 146520000);
        rc |= expect_int("rtl freq MHz no reopen", g_freq_prompt_calls, 0);
        reset_capture();
        cb_rtl_freq_text(&ctx, "851012500");
        rc |= expect_int("rtl freq Hz command", g_cmd.id, DSD_APP_CMD_RTL_SET_FREQ);
        rc |= expect_int("rtl freq Hz value", (int)cmd_u32(), 851012500);
        reset_capture();
        cb_rtl_freq_text(&ctx, "146,52");
        rc |= expect_int("rtl freq comma sends nothing", g_cmd.calls, 0);
        rc |= expect_str("rtl freq comma says why", g_status, "Use '.' for decimals, e.g. 146.52");
        rc |= expect_int("rtl freq comma reopens", g_freq_prompt_calls, 1);
        rc |= expect_str("rtl freq comma keeps the text", g_freq_prompt_prefill, "146,52");
        /* The prompt keeps cap-1 = 33 bytes: a paste cut there is still over the parser's 32 and refused, never read
           as a shorter valid value. */
        static const char paste[] = "146.52000000000000000000000000000";
        rc |= expect_int("rtl freq paste is the prompt's 33 bytes", (int)strlen(paste), 33);
        reset_capture();
        cb_rtl_freq_text(&ctx, paste);
        rc |= expect_int("rtl freq over-long sends nothing", g_cmd.calls, 0);
        rc |= expect_str("rtl freq over-long says why", g_status, "Too long: at most 32 characters");
        rc |= expect_int("rtl freq over-long reopens", g_freq_prompt_calls, 1);
    }

    reset_capture();
    cb_rtl_gain(&ctx, 1, 77);
    rc |= expect_int("rtl gain command", g_cmd.id, DSD_APP_CMD_RTL_SET_GAIN);
    rc |= expect_int("rtl gain clamped", cmd_i32(), 49);

    reset_capture();
    cb_rtl_ppm(&ctx, 1, -250);
    rc |= expect_int("rtl ppm command", g_cmd.id, DSD_APP_CMD_RTL_SET_PPM);
    rc |= expect_int("rtl ppm clamped", cmd_i32(), -200);

    reset_capture();
    cb_rtl_bw(&ctx, 1, 13);
    rc |= expect_int("rtl bw command", g_cmd.id, DSD_APP_CMD_RTL_SET_BW);
    rc |= expect_int("rtl bw nearest", cmd_i32(), 12);
    rc |= expect_str("rtl bw snap names the list", g_status,
                     "RTL BW adjusted to 12 kHz (allowed: 4, 6, 8, 12, 16, 24, 48 or 72)");

    /* 72 kHz (TETRA's) is kept; a value past it snaps to it, and halfway to 48 the narrower one wins. */
    reset_capture();
    cb_rtl_bw(&ctx, 1, 72);
    rc |= expect_int("rtl bw 72 kept", cmd_i32(), 72);
    rc |= expect_str("rtl bw 72 applying", g_status, "Applying RTL BW: 72 kHz");
    reset_capture();
    cb_rtl_bw(&ctx, 1, 200);
    rc |= expect_int("rtl bw 200 snaps to 72", cmd_i32(), 72);
    reset_capture();
    cb_rtl_bw(&ctx, 1, 60);
    rc |= expect_int("rtl bw 60 snaps to 48", cmd_i32(), 48);

    reset_capture();
    cb_rtl_sql(&ctx, 1, -42.5);
    rc |= expect_int("rtl sql command", g_cmd.id, DSD_APP_CMD_RTL_SET_SQL_DB);
    rc |= expect_int("rtl sql value", cmd_double() == -42.5, 1);

    /* The setting as typed (issue #518 follow-up): the grammar, whole; a refusal says why on the status line and never
       repeats the text. */
    {
        dsd_app_squelch_setting_payload sql;
        reset_capture();
        cb_rtl_sql_text(&ctx, "auto+6");
        rc |= expect_int("rtl sql setting command", g_cmd.id, DSD_APP_CMD_RTL_SET_SQL_SETTING);
        rc |= expect_int("rtl sql setting size", (int)g_cmd.n, (int)sizeof sql);
        DSD_MEMCPY(&sql, g_cmd.data, sizeof sql);
        rc |= expect_int("rtl sql setting auto", sql.mode == DSD_SQUELCH_MODE_AUTO && sql.margin_db == 6, 1);
        reset_capture();
        cb_rtl_sql_text(&ctx, "-60");
        DSD_MEMCPY(&sql, g_cmd.data, sizeof sql);
        rc |= expect_int("rtl sql setting level",
                         g_cmd.id == DSD_APP_CMD_RTL_SET_SQL_SETTING && sql.mode == DSD_SQUELCH_MODE_LEVEL
                             && fabs(sql.level - 1e-6) < 1e-15,
                         1);
        reset_capture();
        cb_rtl_sql_text(&ctx, "SECRET");
        rc |= expect_int("rtl sql setting refused", g_cmd.calls, 0);
        rc |= expect_int("rtl sql setting says why", strstr(g_status, "Squelch: ") != NULL, 1);
        rc |= expect_int("rtl sql setting never repeats the text", strstr(g_status, "SECRET") == NULL, 1);
        reset_capture();
        cb_rtl_sql_text(&ctx, NULL);
        rc |= expect_int("rtl sql setting cancelled", g_cmd.calls, 0);
    }

    reset_capture();
    cb_rtl_vol(&ctx, 1, 9);
    rc |= expect_int("rtl vol command", g_cmd.id, DSD_APP_CMD_RTL_SET_VOL_MULT);
    rc |= expect_int("rtl vol clamped", cmd_i32(), 3);

    reset_capture();
    cb_input_warn(&ctx, 1, 5.0);
    rc |= expect_int("input warn command", g_cmd.id, DSD_APP_CMD_INPUT_WARN_DB_SET);
    rc |= expect_int("input warn clamp", cmd_double() == 0.0, 1);
    rc |= expect_str("input warn env name", g_env_double_name, "DSD_NEO_INPUT_WARN_DB");
    rc |= expect_int("input warn env value", g_env_double_value == 0.0, 1);

    /* Issue #672 (B10): the re-parse hands the config to the decoder (env_reparse_runtime_cfg() submits it; UI_MENU_ENV
       pins that), and a cancel re-parses nothing. That the callback writes no options is a compile-time fact: the
       re-parse takes none and the context is read-only. */
    reset_capture();
    cb_audio_lpf(&ctx, 1, 0);
    rc |= expect_str("audio lpf off env name", g_env_name, "DSD_NEO_AUDIO_LPF");
    rc |= expect_str("audio lpf off env value", g_env_value, "off");
    rc |= expect_int("audio lpf off reparse", g_reparse_calls, 1);
    reset_capture();
    cb_audio_lpf(&ctx, 0, 3000);
    rc |= expect_int("audio lpf cancel reparses nothing", g_reparse_calls, 0);

    reset_capture();
    g_reparse_rc = -1;
    cb_audio_lpf(&ctx, 1, 3000);
    rc |= expect_int("audio lpf unpublished reparse", g_reparse_calls, 1);
    rc |= expect_str("audio lpf unpublished status", g_status, "Not applied (out of memory)");

    /* Issue #1037 (A2a's rows, migrated): an SNR outside 0..60 dB, NaN or an infinity goes to the checked edit, which
       refuses it (UI_MENU_ENV runs the real refusal for these values); the callback writes and publishes nothing itself
       and says why. */
    static const double refused_snr[] = {60.5, -0.5, NAN, INFINITY};
    for (size_t i = 0; i < sizeof refused_snr / sizeof refused_snr[0]; i++) {
        reset_capture();
        g_edit_result = ENV_EDIT_OUT_OF_RANGE;
        cb_auto_ppm_snr(&ctx, 1, refused_snr[i]);
        rc |= expect_int("auto ppm snr refused: handed to the checked edit", g_edit_calls, 1);
        rc |= expect_str("auto ppm snr refused: nothing written", g_env_double_name, "");
        rc |= expect_int("auto ppm snr refused: nothing published", g_reparse_calls, 0);
        rc |= expect_int("auto ppm snr refused: a status", g_status_calls, 1);
    }

    /* Issue #1037: each numeric row hands its value to the checked edit of its own variable (range, round-trip write
       and publication: UI_MENU_ENV), says nothing when it applied, says why when it did not, and does nothing on a
       cancel. */
    static const struct {
        const char* name;
        double value;
    } edits[] = {
        {"DSD_NEO_AUTO_PPM_SNR_DB", 27.5},    {"DSD_NEO_AUTO_PPM_PWR_DB", -31.25}, {"DSD_NEO_P25_VC_GRACE", 1.5},
        {"DSD_NEO_P25P1_ERR_HOLD_PCT", 40.0}, {"DSD_NEO_P25P1_ERR_HOLD_S", 3.25},
    };

    /* ENV_EDIT_UNCHANGED: the default an unset variable gives, accepted unchanged (issue #1037 review): no status. */
    static const env_edit_result results[] = {ENV_EDIT_APPLIED, ENV_EDIT_OUT_OF_RANGE, ENV_EDIT_NOT_WRITTEN,
                                              ENV_EDIT_NOT_PUBLISHED, ENV_EDIT_UNCHANGED};
    for (size_t i = 0; i < sizeof edits / sizeof edits[0]; i++) {
        for (size_t r = 0; r < sizeof results / sizeof results[0]; r++) {
            for (int ok = 0; ok <= 1; ok++) {
                char what[96];
                DSD_SNPRINTF(what, sizeof what, "%s result %d ok %d", edits[i].name, (int)results[r], ok);
                reset_capture();
                g_edit_result = results[r];
                switch (i) {
                    case 0: cb_auto_ppm_snr(&ctx, ok, edits[i].value); break;
                    case 1: cb_auto_ppm_pwr(&ctx, ok, edits[i].value); break;
                    default: {
                        P25NumCtx* pc = (P25NumCtx*)calloc(1, sizeof *pc);
                        assert(pc != NULL);
                        pc->c = &ctx;
                        pc->name = edits[i].name;
                        cb_set_p25_num(pc, ok, edits[i].value);
                        break;
                    }
                }
                rc |= expect_int(what, g_edit_calls, ok);
                rc |= expect_int(what, g_env_set_calls, 0);
                rc |= expect_int(what, g_env_double_name[0] == '\0' && g_env_int_name[0] == '\0', 1);
                if (ok) {
                    rc |= expect_str(what, g_edit_name, edits[i].name);
                    rc |= expect_int(what, fabs(g_edit_value - edits[i].value) < 1e-12, 1);
                }
                char want[32] = "";
                if (ok && !env_edit_took(results[r])) {
                    DSD_SNPRINTF(want, sizeof want, "why %d", (int)results[r]);
                }
                rc |= expect_str(what, g_status, want);
            }
        }
    }

    /* Issue #1037: each rtl_tcp row hands its value to the checked edit of its own variable (range, the 0 that clears
       SO_RCVBUF and SO_RCVTIMEO, publication: UI_MENU_ENV), restarts a running rtl_tcp stream only once it applied,
       and says why when it did not. */
    static const char* const tcp_names[] = {"DSD_NEO_TCP_PREBUF_MS", "DSD_NEO_TCP_RCVBUF", "DSD_NEO_TCP_RCVTIMEO"};
    for (size_t i = 0; i < sizeof tcp_names / sizeof tcp_names[0]; i++) {
        for (size_t r = 0; r < sizeof results / sizeof results[0]; r++) {
            for (int input = 0; input <= 1; input++) {
                for (int ok = 0; ok <= 1; ok++) {
                    char what[96];
                    DSD_SNPRINTF(what, sizeof what, "%s result %d rtl %d ok %d", tcp_names[i], (int)results[r], input,
                                 ok);
                    reset_capture();
                    g_edit_result = results[r];
                    opts.audio_in_type = input ? AUDIO_IN_RTL : AUDIO_IN_PULSE;
                    switch (i) {
                        case 0: cb_tcp_prebuf(&ctx, ok, 250); break;
                        case 1: cb_tcp_rcvbuf(&ctx, ok, 0); break;
                        default: cb_tcp_rcvtimeo(&ctx, ok, 1500); break;
                    }
                    rc |= expect_int(what, g_edit_calls, ok);
                    rc |= expect_int(what, g_env_set_calls, 0);
                    if (ok) {
                        rc |= expect_str(what, g_edit_name, tcp_names[i]);
                        rc |= expect_int(what, (int)g_edit_value, i == 0 ? 250 : (i == 1 ? 0 : 1500));
                    }
                    const int applied = ok && results[r] == ENV_EDIT_APPLIED;
                    rc |= expect_int(what, g_cmd.calls, (applied && input) ? 1 : 0);
                    if (applied && input) {
                        rc |= expect_int(what, g_cmd.id, DSD_APP_CMD_RTL_RESTART);
                    }
                    char want[32] = "";
                    if (ok && !env_edit_took(results[r])) {
                        DSD_SNPRINTF(want, sizeof want, "why %d", (int)results[r]);
                    }
                    rc |= expect_str(what, g_status, want);
                }
            }
        }
    }
    opts.audio_in_type = AUDIO_IN_PULSE;

    return rc;
}

static int
test_env_editor_and_protocol_callbacks(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    static UiCtx ctx;
    ctx = make_ctx(&opts, &state);

    reset_capture();
    EnvEditCtx* bad = (EnvEditCtx*)calloc(1, sizeof *bad);
    assert(bad != NULL);
    bad->c = &ctx;
    answer_owned_prompt(cb_env_edit_name, bad, env_edit_ctx_dispose, "PATH");
    rc |= expect_int("invalid env name no prompt", g_prompt.calls, 0);
    rc |= expect_int("invalid env name status", strstr(g_status, "DSD_NEO_") != NULL, 1);

    reset_capture();
    g_env_get_value = "old";
    EnvEditCtx* ec = (EnvEditCtx*)calloc(1, sizeof *ec);
    assert(ec != NULL);
    ec->c = &ctx;
    answer_owned_prompt(cb_env_edit_name, ec, env_edit_ctx_dispose, "DSD_NEO_TEST_VALUE");
    rc |= expect_int("valid env name prompts", g_prompt.calls, 1);
    rc |= expect_str("env prompt prefill", g_prompt.prefill, "old");
    /* Issue #672 (B8): the name prompt hands its context to the value prompt, which owns it from here. */
    rc |= expect_int("env value prompt owns the context", g_prompt.user == ec, 1);
    rc |= expect_int("env value prompt disposes it", g_prompt.dispose == env_edit_ctx_dispose, 1);
    assert(g_prompt.str_cb != NULL);
    answer_owned_prompt(g_prompt.str_cb, g_prompt.user, g_prompt.dispose, "new");
    rc |= expect_str("env set name", g_env_name, "DSD_NEO_TEST_VALUE");
    rc |= expect_str("env set value", g_env_value, "new");
    rc |= expect_int("env set sets once", g_env_set_calls, 1);
    rc |= expect_int("env set reparse", g_reparse_calls, 1);

    reset_capture();
    EnvEditCtx* canceled = (EnvEditCtx*)calloc(1, sizeof *canceled);
    assert(canceled != NULL);
    canceled->c = &ctx;
    DSD_SNPRINTF(canceled->name, sizeof canceled->name, "%s", "DSD_NEO_CANCELED");
    answer_owned_prompt(cb_env_edit_value, canceled, env_edit_ctx_dispose, NULL);
    rc |= expect_int("env cancel sets nothing", g_env_set_calls, 0);
    rc |= expect_int("env cancel reparses nothing", g_reparse_calls, 0);

    reset_capture();
    EnvEditCtx* clear = (EnvEditCtx*)calloc(1, sizeof *clear);
    assert(clear != NULL);
    clear->c = &ctx;
    DSD_SNPRINTF(clear->name, sizeof clear->name, "%s", "DSD_NEO_CLEAR_ME");
    answer_owned_prompt(cb_env_edit_value, clear, env_edit_ctx_dispose, "");
    rc |= expect_str("env clear name", g_env_name, "DSD_NEO_CLEAR_ME");
    rc |= expect_int("env clear calls unset", g_env_unset_calls, 1);
    rc |= expect_int("env clear does not set an empty value", g_env_set_calls, 0);
    rc |= expect_int("env clear reparses", g_reparse_calls, 1);

    /* A full override table refuses the edit, and the status says so rather than "Set". */
    reset_capture();
    g_env_set_fails = ENOMEM;
    EnvEditCtx* full = (EnvEditCtx*)calloc(1, sizeof *full);
    assert(full != NULL);
    full->c = &ctx;
    DSD_SNPRINTF(full->name, sizeof full->name, "%s", "DSD_NEO_TOO_MANY");
    answer_owned_prompt(cb_env_edit_value, full, env_edit_ctx_dispose, "1");
    rc |= expect_str("env refused names a full table", g_status,
                     "Could not set DSD_NEO_TOO_MANY: too many variables changed");

    /* A name the store refuses says so, not that the table is full. */
    reset_capture();
    g_env_set_fails = EINVAL;
    EnvEditCtx* bad_store = (EnvEditCtx*)calloc(1, sizeof *bad_store);
    assert(bad_store != NULL);
    bad_store->c = &ctx;
    DSD_SNPRINTF(bad_store->name, sizeof bad_store->name, "%s", "DSD_NEO_REFUSED");
    answer_owned_prompt(cb_env_edit_value, bad_store, env_edit_ctx_dispose, "1");
    rc |= expect_str("env refused names an invalid name", g_status,
                     "Could not set DSD_NEO_REFUSED: invalid variable name");
    g_env_set_fails = 0;

    /* A name with '=' never reaches the prompt. */
    reset_capture();
    EnvEditCtx* equals = (EnvEditCtx*)calloc(1, sizeof *equals);
    assert(equals != NULL);
    equals->c = &ctx;
    answer_owned_prompt(cb_env_edit_name, equals, env_edit_ctx_dispose, "DSD_NEO_X=1");
    rc |= expect_int("env name with = no prompt", g_prompt.calls, 0);
    rc |= expect_str("env name with = status", g_status, "Variable name cannot contain =");

    /* One the start alone reads: an edit would reach nothing, so the row that sets it is named (issue #1072). */
    reset_capture();
    EnvEditCtx* start_only = (EnvEditCtx*)calloc(1, sizeof *start_only);
    assert(start_only != NULL);
    start_only->c = &ctx;
    answer_owned_prompt(cb_env_edit_name, start_only, env_edit_ctx_dispose, "DSD_NEO_AUTO_PPM");
    rc |= expect_int("a start's variable no prompt", g_prompt.calls, 0);
    rc |= expect_int("a start's variable not set", g_env_set_calls, 0);
    rc |= expect_str("a start's variable status", g_status,
                     "DSD_NEO_AUTO_PPM not changed: the menu row \"Auto-PPM\" sets it");

    reset_capture();
    cb_lr_custom(&ctx, "lrrp.txt");
    rc |= expect_cmd_string("lrrp custom", DSD_APP_CMD_LRRP_SET_CUSTOM, "lrrp.txt");

    reset_capture();
    M17Ctx* mc = (M17Ctx*)calloc(1, sizeof *mc);
    assert(mc != NULL);
    mc->c = &ctx;
    cb_m17_user_data(mc, "0,DEST,SOURCE");
    rc |= expect_cmd_string("m17 user data", DSD_APP_CMD_M17_USER_DATA_SET, "0,DEST,SOURCE");

    return rc;
}

static int
test_pulse_chooser_callbacks_pack_selected_names(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);

    reset_capture();
    PulseSelCtx* out = make_pulse_ctx(&state, "speaker.monitor", "headphones");
    answer_owned_chooser(chooser_done_pulse_out, out, pulse_sel_ctx_dispose, 1);
    rc |= expect_cmd_string("pulse out selected command", DSD_APP_CMD_PULSE_OUT_SET, "headphones");
    rc |= expect_int("pulse out status", strstr(g_status, "Pulse out requested: headphones") != NULL, 1);

    reset_capture();
    PulseSelCtx* in = make_pulse_ctx(&state, "mic0", "line-in");
    answer_owned_chooser(chooser_done_pulse_in, in, pulse_sel_ctx_dispose, 0);
    rc |= expect_cmd_string("pulse in selected command", DSD_APP_CMD_PULSE_IN_SET, "mic0");
    rc |= expect_int("pulse in status", strstr(g_status, "Pulse in requested: mic0") != NULL, 1);

    /* Issue #947 B1: a device marked too long to open by (name_too_long) submits nothing when picked, and says why; a
       name the chooser failed to copy also submits nothing, and says that instead, never that the name is too long. */
    for (int dir = 0; dir < 2; dir++) {
        reset_capture();
        PulseSelCtx* nameless = make_pulse_ctx(&state, "mic0", "unused");
        free((void*)nameless->names[1]);
        nameless->names[1] = NULL;
        nameless->too_long = (unsigned char*)calloc(2, sizeof(unsigned char));
        assert(nameless->too_long != NULL);
        nameless->too_long[1] = 1U;
        answer_owned_chooser(dir ? chooser_done_pulse_in : chooser_done_pulse_out, nameless, pulse_sel_ctx_dispose, 1);
        rc |= expect_int("too-long name picks nothing", g_cmd.calls, 0);
        rc |= expect_int("too-long name says why", strstr(g_status, "longer than 511 bytes") != NULL, 1);

        reset_capture();
        PulseSelCtx* failed = make_pulse_ctx(&state, "mic0", "unused");
        free((void*)failed->names[1]);
        failed->names[1] = NULL;
        answer_owned_chooser(dir ? chooser_done_pulse_in : chooser_done_pulse_out, failed, pulse_sel_ctx_dispose, 1);
        rc |= expect_int("failed copy picks nothing", g_cmd.calls, 0);
        rc |= expect_int("failed copy says so", strstr(g_status, "out of memory") != NULL, 1);
        rc |= expect_int("failed copy is no too-long name", strstr(g_status, "longer than") == NULL, 1);
    }

    reset_capture();
    PulseSelCtx* cancel = make_pulse_ctx(&state, "unused0", "unused1");
    answer_owned_chooser(chooser_done_pulse_in, cancel, pulse_sel_ctx_dispose, -1);
    rc |= expect_int("pulse cancel no command", g_cmd.calls, 0);
    rc |= expect_int("pulse cancel no status", g_status_calls, 0);

    return rc;
}

int
main(void) {
    int rc = 0;
    rc |= test_path_and_file_callbacks();
    rc |= test_config_save_kept();
    rc |= test_config_callbacks_apply_and_report_failures();
    rc |= test_typed_callbacks_clamp_and_cancel();
    rc |= test_key_callbacks_validate_and_pack();
    rc |= test_network_and_io_callbacks_pack_payloads();
    rc |= test_gain_rtl_and_env_callbacks();
    rc |= test_env_editor_and_protocol_callbacks();
    rc |= test_pulse_chooser_callbacks_pack_selected_names();
    if (rc == 0) {
        printf("UI_MENU_CALLBACKS: OK\n");
    }
    return rc;
}

// NOLINTEND(bugprone-branch-clone,misc-redundant-expression)
