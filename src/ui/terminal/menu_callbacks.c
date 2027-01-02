// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Async callback handlers for menu prompts.
 */

#include "menu_callbacks.h"
#include <dsd-neo/app_control/commands.h>
#include <dsd-neo/app_control/config_files.h>
#include <dsd-neo/app_control/library_start.h>
#include <dsd-neo/app_control/rr_import_apply.h>
#include <dsd-neo/core/gain_setting.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/parse.h>
#include <dsd-neo/core/power.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/tg_hold.h>
#include <dsd-neo/platform/audio.h>
#include <dsd-neo/platform/env.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/runtime/analog_channel.h>
#include <dsd-neo/runtime/freq_parse.h>
#include <dsd-neo/runtime/input_spec.h>
#include <dsd-neo/runtime/squelch.h>
#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "dsd-neo/runtime/config.h"
#include "dsd-neo/ui/menu_core.h"
#include "menu_actions.h"
#include "menu_env.h"
#include "menu_internal.h"
#include "menu_prompts.h"
#include "ui_refusal.h"

static int
clamp_int_with_notice(const char* label, int value, int min_v, int max_v, int* adjusted) {
    int out = value;
    if (out < min_v) {
        out = min_v;
    }
    if (out > max_v) {
        out = max_v;
    }
    if (adjusted) {
        *adjusted = (out != value) ? 1 : 0;
    }
    if (out != value) {
        ui_statusf("%s adjusted to %d (range %d..%d)", label ? label : "Value", out, min_v, max_v);
    }
    return out;
}

static double
clamp_double_with_notice(const char* label, double value, double min_v, double max_v, int* adjusted) {
    double out = value;
    int was_adjusted = 0;
    if (out < min_v) {
        out = min_v;
        was_adjusted = 1;
    }
    if (out > max_v) {
        out = max_v;
        was_adjusted = 1;
    }
    if (adjusted) {
        *adjusted = was_adjusted;
    }
    if (was_adjusted) {
        ui_statusf("%s adjusted to %.3f (range %.3f..%.3f)", label ? label : "Value", out, min_v, max_v);
    }
    return out;
}

static UiCtx*
mutable_ui_ctx_from_callback(void* user) {
    return (UiCtx*)user;
}

/* An owned chooser's or prompt's context (issue #672, B8): the callback reads it, the widget's dispose frees it. The
   parameter stays void*, as the widgets' callback types have it. */
static const void*
owned_context(void* user) {
    return user;
}

// ---- Simple path callbacks ----

/* The runtime config re-parsed after an edit: 0, or -1 when it could not be published, which is said, since the config
   in force is still the earlier one (issue #1037). */
static int
reparse_or_report(void) {
    if (env_reparse_runtime_cfg() != 0) {
        ui_statusf("Not applied (out of memory)");
        return -1;
    }
    return 0;
}

/* A session override (#782). A refused one is reported: the row would otherwise flip back with no word. */
static void
ui_env_override(const char* name, const char* value) {
    if (dsd_env_set(DSD_ENV_LAYER_SESSION, name, value) != 0) {
        ui_statusf("Could not set %s: too many variables changed", name);
    }
}

void
cb_event_log_set(void* v, const char* path) {
    const UiCtx* c = mutable_ui_ctx_from_callback(v);
    if (!c) {
        return;
    }
    if (path && *path) {
        (void)dsd_app_command_set_string(DSD_APP_CMD_EVENT_LOG_SET, path);
        ui_statusf("Applying event log output...");
    }
}

static void
rr_post_account(const UiCtx* c, const char* username, const char* app_key) {
    dsd_app_rr_account_payload account;
    DSD_MEMSET(&account, 0, sizeof account);
    DSD_SNPRINTF(account.username, sizeof account.username, "%s", username ? username : "");
    DSD_SNPRINTF(account.app_key, sizeof account.app_key, "%s", app_key ? app_key : "");
    (void)c;
    (void)dsd_app_command_set_rr_account(&account);
    ui_statusf("Applying RadioReference account...");
}

void
cb_rr_account_user(void* v, const char* text) {
    const UiCtx* c = mutable_ui_ctx_from_callback(v);
    if (!c || !c->opts || text == NULL) {
        return; /* NULL is a cancel (ui_prompt_close_all delivers it); leave opts alone. */
    }
    rr_post_account(c, text, c->opts->rr_app_key);
}

void
cb_rr_account_key(void* v, const char* text) {
    const UiCtx* c = mutable_ui_ctx_from_callback(v);
    if (!c || !c->opts || text == NULL) {
        return;
    }
    rr_post_account(c, c->opts->rr_username, text);
}

void
cb_static_wav(void* v, const char* path) {
    const UiCtx* c = mutable_ui_ctx_from_callback(v);
    if (!c) {
        return;
    }
    if (path && *path) {
        (void)dsd_app_command_set_string(DSD_APP_CMD_WAV_STATIC_OPEN, path);
        ui_statusf("Applying static WAV output...");
    }
}

void
cb_raw_wav(void* v, const char* path) {
    const UiCtx* c = mutable_ui_ctx_from_callback(v);
    if (!c) {
        return;
    }
    if (path && *path) {
        (void)dsd_app_command_set_string(DSD_APP_CMD_WAV_RAW_OPEN, path);
        ui_statusf("Applying raw WAV output...");
    }
}

void
cb_dsp_out(void* v, const char* name) {
    const UiCtx* c = mutable_ui_ctx_from_callback(v);
    if (!c) {
        return;
    }
    if (name && *name) {
        (void)dsd_app_command_set_string(DSD_APP_CMD_DSP_OUT_SET, name);
        ui_statusf("Applying DSP output path...");
    }
}

/* Send the import of the file @p path. On the shared library the command has to protect it first, which can be refused:
   then nothing is imported, and the reason is said. */
static void
ui_import_send(int cmd_id, const char* path, const char* saying) {
    const int is_shared = dsd_app_library_source() == DSD_APP_LISTS_LIBRARY;
    if (dsd_app_command_set_string(cmd_id, path) > 0 || !is_shared) {
        ui_statusf("%s", saying);
        return;
    }
    const char* refusal = dsd_managed_refusal();
    if (refusal[0] != '\0') {
        ui_statusf("Nothing was imported: the file is %s.", ui_refusal_said(refusal));
    } else {
        ui_statusf("The decoder is not accepting commands; nothing was imported.");
    }
}

void
cb_import_chan(void* v, const char* p) {
    const UiCtx* c = mutable_ui_ctx_from_callback(v);
    if (!c) {
        return;
    }
    if (p && *p) {
        ui_import_send(DSD_APP_CMD_IMPORT_CHANNEL_MAP, p, "Importing channel map...");
    }
}

void
cb_import_group(void* v, const char* p) {
    const UiCtx* c = mutable_ui_ctx_from_callback(v);
    if (!c) {
        return;
    }
    if (p && *p) {
        ui_import_send(DSD_APP_CMD_IMPORT_GROUP_LIST, p, "Importing group list...");
    }
}

void
cb_import_src(void* v, const char* p) {
    const UiCtx* c = mutable_ui_ctx_from_callback(v);
    if (!c) {
        return;
    }
    if (p && *p) {
        ui_import_send(DSD_APP_CMD_IMPORT_SRC_LIST, p, "Importing source ID list...");
    }
}

void
cb_import_p25_bandplan(void* v, const char* p) {
    const UiCtx* c = mutable_ui_ctx_from_callback(v);
    if (!c) {
        return;
    }
    if (p && *p) {
        ui_import_send(DSD_APP_CMD_IMPORT_P25_BANDPLAN, p, "Importing P25 band plan...");
    }
}

void
cb_export_p25_bandplan(void* v, const char* p) {
    const UiCtx* c = mutable_ui_ctx_from_callback(v);
    if (!c) {
        return;
    }
    if (p && *p) {
        (void)dsd_app_command_set_string(DSD_APP_CMD_EXPORT_P25_BANDPLAN, p);
        ui_statusf("Exporting P25 band plan...");
    }
}

void
cb_keys_dec(void* v, const char* p) {
    const UiCtx* c = mutable_ui_ctx_from_callback(v);
    if (!c) {
        return;
    }
    if (p && *p) {
        (void)dsd_app_command_set_string(DSD_APP_CMD_IMPORT_KEYS_DEC, p);
        ui_statusf("Importing keys (DEC)...");
    }
}

void
cb_keys_hex(void* v, const char* p) {
    const UiCtx* c = mutable_ui_ctx_from_callback(v);
    if (!c) {
        return;
    }
    if (p && *p) {
        (void)dsd_app_command_set_string(DSD_APP_CMD_IMPORT_KEYS_HEX, p);
        ui_statusf("Importing keys (HEX)...");
    }
}

// ---- Config callbacks ----

void
cb_config_load(void* v, const char* path) {
    const UiCtx* c = mutable_ui_ctx_from_callback(v);
    if (!c) {
        return;
    }
    if (!path || !*path) {
        ui_statusf("Config load canceled");
        return;
    }
    /* The decoder says whether it loaded: "Config loaded from ..." or "Config not applied: ...". One that did not read
       holds the exit autosave (issue #1024); the path gives way to saying so. */
    if (dsd_app_config_load_submit(path) != 0) {
        ui_statusf("Failed to load config (exit autosave held, see log): %.*s", UI_CONFIG_STATUS_PATH_MAX, path);
    }
}

void
config_profile_ctx_dispose(void* u) {
    ProfileSelCtx* pctx = (ProfileSelCtx*)u;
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

void
chooser_done_config_profile(void* u, int sel) {
    const ProfileSelCtx* pctx = (const ProfileSelCtx*)owned_context(u);
    if (!pctx) {
        return;
    }

    if (sel >= 0 && sel < pctx->n && pctx->names && pctx->names[sel] && pctx->path[0] != '\0') {
        const char* profile = pctx->names[sel];
        /* The decoder says whether it loaded: "Profile loaded: ..." or "Config not applied: ...". */
        if (dsd_app_config_load_profile_submit(pctx->path, profile) != 0) {
            char shown[64];
            dsd_text_copy_for_display(shown, sizeof shown, profile); /* the name looked up stays as it is (#1043) */
            ui_statusf("Failed to load profile (exit autosave held, see log): %.*s from %.*s",
                       UI_CONFIG_STATUS_NAME_MAX, shown, UI_CONFIG_STATUS_PATH_MAX, pctx->path);
        }
    }
}

_Static_assert(UI_CONFIG_PATH_PROMPT_CAP == sizeof(((dsd_state*)0)->config_autosave_path),
               "a config path prompt holds what the autosave path holds");

void
cb_config_save_as(void* v, const char* path) {
    const UiCtx* c = mutable_ui_ctx_from_callback(v);
    if (!c) {
        return;
    }
    if (!path || !*path) {
        ui_statusf("Config save canceled");
        return;
    }
    /* The frame this answer arrives in (the menu's context), not the one the prompt opened in. */
    if (!c->opts || !c->state) {
        ui_statusf("Decoder settings are not available yet");
        return;
    }
    const int saved = dsd_app_config_save(path, c->opts, c->state, 1);
    if (saved == 0) {
        ui_statusf("Config saved to %.*s", UI_CONFIG_STATUS_PATH_MAX, path);
    } else if (saved > 0) {
        /* Written, but the session's autosave does not name it: a held exit autosave stays held (issue #1024). */
        ui_statusf("Config saved; autosave target not changed: %.*s", UI_CONFIG_STATUS_PATH_MAX, path);
    } else if (saved == DSD_APP_CONFIG_SAVE_KEPT) {
        ui_statusf("%s", UI_CONFIG_SAVE_KEPT_TEXT);
    } else {
        ui_statusf("Failed to save config to %.*s", UI_CONFIG_STATUS_PATH_MAX, path);
    }
}

// ---- Typed value callbacks ----

void
cb_setmod_bw(void* v, int ok, int bw) {
    const UiCtx* c = mutable_ui_ctx_from_callback(v);
    if (!c) {
        return;
    }
    if (ok) {
        int adjusted = 0;
        int32_t hz = (int32_t)clamp_int_with_notice("Rigctl BW", bw, 0, 25000, &adjusted);
        (void)dsd_app_command_set_i32(DSD_APP_CMD_RIGCTL_SET_MOD_BW, hz);
        if (!adjusted) {
            ui_statusf("Applying Rigctl BW: %d Hz", (int)hz);
        }
    }
}

void
cb_scan_voice_qualify(void* v, int ok, int ms) {
    const UiCtx* c = mutable_ui_ctx_from_callback(v);
    if (!c) {
        return;
    }
    if (ok) {
        int adjusted = 0;
        int32_t vms = (int32_t)clamp_int_with_notice("Voice qualify", ms, 100, 600000, &adjusted);
        (void)dsd_app_command_set_i32(DSD_APP_CMD_SCAN_VOICE_QUALIFY_MS_SET, vms);
        if (!adjusted) {
            ui_statusf("Applying voice qualify: %d ms", (int)vms);
        }
    }
}

void
cb_scan_voice_hold(void* v, int ok, int ms) {
    const UiCtx* c = mutable_ui_ctx_from_callback(v);
    if (!c) {
        return;
    }
    if (ok) {
        int adjusted = 0;
        int32_t vms = (int32_t)clamp_int_with_notice("Voice hold", ms, 100, 600000, &adjusted);
        (void)dsd_app_command_set_i32(DSD_APP_CMD_SCAN_VOICE_HOLD_MS_SET, vms);
        if (!adjusted) {
            ui_statusf("Applying voice hold: %d ms", (int)vms);
        }
    }
}

/* The NFM max gap (issue #756) goes to the command as typed: it refuses a value out of range with the reason, rather
   than the prompt clamping it to one the operator did not ask for. */
void
cb_analog_record_max_gap(void* v, int ok, int ms) {
    (void)v;
    if (ok) {
        (void)dsd_app_command_set_i32(DSD_APP_CMD_ANALOG_RECORD_MAX_GAP_SET, (int32_t)ms);
    }
}

/* The NFM pre-roll (issue #668) goes to the command as typed too, which refuses a value out of range with the reason. */
void
cb_analog_record_preroll(void* v, int ok, int ms) {
    (void)v;
    if (ok) {
        (void)dsd_app_command_set_i32(DSD_APP_CMD_ANALOG_RECORD_PREROLL_SET, (int32_t)ms);
    }
}

void
cb_tg_hold(void* v, int ok, int tg) {
    const UiCtx* c = mutable_ui_ctx_from_callback(v);
    if (!c) {
        return;
    }
    if (!ok) {
        return;
    }
    /* Refused, not clamped: a bound in place of the typed number would hold an ID nobody asked for. */
    if (tg < 0 || (unsigned)tg > DSD_TG_HOLD_ID_MAX) {
        ui_statusf("TG Hold refused: %d is not a talkgroup or radio ID (1..%u, 0 releases)", tg,
                   (unsigned)DSD_TG_HOLD_ID_MAX);
        return;
    }
    const uint32_t t = (uint32_t)tg;
    (void)dsd_app_command_set_u32(DSD_APP_CMD_TG_HOLD_SET, t);
    ui_statusf("Applying TG Hold: %u", t);
}

void
cb_hangtime(void* v, int ok, double s) {
    const UiCtx* c = mutable_ui_ctx_from_callback(v);
    if (!c) {
        return;
    }
    if (ok) {
        int adjusted = 0;
        double d = s;
        if (d < 0.0) {
            d = 0.0;
            adjusted = 1;
            ui_statusf("Hangtime adjusted to %.3f (range >= 0)", d);
        }
        (void)dsd_app_command_set_double(DSD_APP_CMD_HANGTIME_SET, d);
        if (!adjusted) {
            ui_statusf("Applying hangtime: %.3f s", d);
        }
    }
}

void
cb_slot_pref(void* v, int ok, int p) {
    const UiCtx* c = mutable_ui_ctx_from_callback(v);
    if (!c) {
        return;
    }
    if (ok) {
        int adjusted = 0;
        p = clamp_int_with_notice("Slot preference", p, 1, 2, &adjusted);
        int32_t pref01 = p - 1;
        (void)dsd_app_command_set_i32(DSD_APP_CMD_SLOT_PREF_SET, pref01);
        if (!adjusted) {
            ui_statusf("Applying slot preference: %d", p);
        }
    }
}

// ---- Keystream callbacks ----

/* A stream key from its whole-value prompt (issue #1037): sent whole, the status saying whether the queue took it. A
   prompt that refused its value sends nothing and says why; a cancel, or a field empty or holding only blanks, says
   nothing. */
static void
send_stream_key(void* v, const char* s, int cmd_id, const char* name, int max_len) {
    const UiCtx* c = mutable_ui_ctx_from_callback(v);
    if (!c) {
        return;
    }
    if (!s) {
        const int why = ui_prompt_whole_refusal();
        if (why == UI_PROMPT_WHOLE_TOO_LONG) {
            ui_statusf("%s not sent: longer than %d characters", name, max_len);
        } else if (why == UI_PROMPT_WHOLE_UNKEPT) {
            ui_statusf("%s not sent: contains a character the field cannot hold", name);
        }
        return;
    }
    if (s[strspn(s, " \t\n\v\f\r")] == '\0') {
        return; /* empty, or blanks alone: no key */
    }
    const int submitted = dsd_app_command_set_string(cmd_id, s);
    if (submitted == DSD_APP_COMMAND_SUBMIT_QUEUED || submitted == DSD_APP_COMMAND_SUBMIT_COALESCED) {
        ui_statusf("%s set requested", name);
    } else {
        ui_statusf("%s not sent: the decoder is not accepting commands", name);
    }
}

void
cb_tyt_ap(void* v, const char* s) {
    send_stream_key(v, s, DSD_APP_CMD_KEY_TYT_AP_SET, "TYT AP keystream", UI_STREAM_KEY_MAX);
}

void
cb_retevis_rc2(void* v, const char* s) {
    send_stream_key(v, s, DSD_APP_CMD_KEY_RETEVIS_RC2_SET, "Retevis AP keystream", UI_STREAM_KEY_MAX);
}

void
cb_tyt_ep(void* v, const char* s) {
    send_stream_key(v, s, DSD_APP_CMD_KEY_TYT_EP_SET, "TYT EP keystream", UI_STREAM_KEY_MAX);
}

void
cb_ken_scr(void* v, const char* s) {
    send_stream_key(v, s, DSD_APP_CMD_KEY_KEN_SCR_SET, "Kenwood scrambler keystream", UI_STREAM_KEY_SHORT_MAX);
}

void
cb_anytone_bp(void* v, const char* s) {
    send_stream_key(v, s, DSD_APP_CMD_KEY_ANYTONE_BP_SET, "Anytone BP keystream", UI_STREAM_KEY_SHORT_MAX);
}

void
cb_xor_ks(void* v, const char* s) {
    send_stream_key(v, s, DSD_APP_CMD_KEY_XOR_SET, "XOR keystream", UI_STREAM_KEY_MAX);
}

// ---- Key entry callbacks ----

void
cb_key_basic(void* v, int ok, int val) {
    const UiCtx* c = mutable_ui_ctx_from_callback(v);
    if (!c) {
        return;
    }
    if (ok && val < 0) {
        ui_statusf("Basic privacy key must be 0..255");
    } else if (ok) {
        unsigned long long vdec = (unsigned long long)val;
        if (vdec > 255ULL) {
            vdec = 255ULL;
        }
        uint32_t k = (uint32_t)vdec;
        (void)dsd_app_command_set_u32(DSD_APP_CMD_KEY_BASIC_SET, k);
    }
}

void
cb_key_scrambler(void* v, int ok, int val) {
    const UiCtx* c = mutable_ui_ctx_from_callback(v);
    if (!c) {
        return;
    }
    if (ok && val < 0) {
        ui_statusf("Scrambler key must be 0..32767");
    } else if (ok) {
        unsigned long long vdec = (unsigned long long)val;
        if (vdec > 0x7FFFULL) {
            vdec = 0x7FFFULL;
        }
        uint32_t r = (uint32_t)vdec;
        (void)dsd_app_command_set_u32(DSD_APP_CMD_KEY_SCRAMBLER_SET, r);
    }
}

void
cb_key_rc4des(void* v, const char* text) {
    const UiCtx* c = mutable_ui_ctx_from_callback(v);
    if (!c) {
        return;
    }
    if (text && *text) {
        uint64_t key = 0U;
        if (dsd_parse_uint64_strict(text, 16, UINT64_MAX, &key) == 0) {
            (void)dsd_app_command_set_u64(DSD_APP_CMD_KEY_RC4DES_SET, key);
        }
    }
}

// ---- Multi-step callbacks ----

static int
parse_required_hex(const char* text, uint64_t* out) {
    if (!text || !*text || !out) {
        return 0;
    }
    return dsd_parse_uint64_strict(text, 16, UINT64_MAX, out) == 0;
}

static const char*
hytera_step_title(int step) {
    switch (step) {
        case 0: return "Hytera Privacy Key 1 (HEX)";
        case 1: return "Hytera Privacy Key 2 (HEX) or 0";
        case 2: return "Hytera Privacy Key 3 (HEX) or 0";
        case 3: return "Hytera Privacy Key 4 (HEX) or 0";
        default: return "Hytera Privacy Key (HEX)";
    }
}

static const char*
aes_step_title(int step) {
    switch (step) {
        case 0: return "AES Segment 1 (HEX) or 0";
        case 1: return "AES Segment 2 (HEX) or 0";
        case 2: return "AES Segment 3 (HEX) or 0";
        case 3: return "AES Segment 4 (HEX) or 0";
        default: return "AES Segment (HEX)";
    }
}

static const char*
p2_step_title(int step) {
    switch (step) {
        case 0: return "Enter Phase 2 WACN (HEX)";
        case 1: return "Enter Phase 2 SYSID (HEX)";
        case 2: return "Enter Phase 2 NAC/CC (HEX)";
        default: return "Enter Phase 2 value (HEX)";
    }
}

void
cb_hytera_step(void* u, const char* text) {
    HyCtx* hc = (HyCtx*)u;
    if (!hc) {
        return;
    }
    uint64_t t = 0U;
    if (!text || !*text) {
        ui_statusf("Hytera key entry canceled");
        free(hc);
        return;
    }
    if (!parse_required_hex(text, &t)) {
        ui_statusf("Invalid HEX; expected %s", hytera_step_title(hc->step));
        ui_prompt_open_string_async(hytera_step_title(hc->step), text, 128, cb_hytera_step, hc);
        return;
    }

    if (hc->step == 0) {
        hc->H = t;
        hc->K1 = t;
    } else if (hc->step == 1) {
        hc->K2 = t;
    } else if (hc->step == 2) {
        hc->K3 = t;
    } else if (hc->step == 3) {
        hc->K4 = t;
    }
    hc->step++;
    if (hc->step <= 3) {
        ui_prompt_open_string_async(hytera_step_title(hc->step), NULL, 128, cb_hytera_step, hc);
        return;
    }

    const dsd_app_hytera_key_payload p = {hc->H, hc->K1, hc->K2, hc->K3, hc->K4};

    (void)dsd_app_command_set_hytera_key(&p);
    ui_statusf("Hytera key set");
    free(hc);
}

void
cb_aes_step(void* u, const char* text) {
    AesCtx* ac = (AesCtx*)u;
    if (!ac) {
        return;
    }
    uint64_t t = 0U;
    if (!text || !*text) {
        ui_statusf("AES key entry canceled");
        free(ac);
        return;
    }
    if (!parse_required_hex(text, &t)) {
        ui_statusf("Invalid HEX; expected %s", aes_step_title(ac->step));
        ui_prompt_open_string_async(aes_step_title(ac->step), text, 128, cb_aes_step, ac);
        return;
    }

    if (ac->step == 0) {
        ac->K1 = t;
    } else if (ac->step == 1) {
        ac->K2 = t;
    } else if (ac->step == 2) {
        ac->K3 = t;
    } else if (ac->step == 3) {
        ac->K4 = t;
    }
    ac->step++;
    if (ac->step <= 3) {
        ui_prompt_open_string_async(aes_step_title(ac->step), NULL, 128, cb_aes_step, ac);
        return;
    }

    const dsd_app_aes_key_payload p = {ac->K1, ac->K2, ac->K3, ac->K4};

    (void)dsd_app_command_set_aes_key(&p);
    free(ac);
}

void
cb_p2_step(void* u, const char* text) {
    P2Ctx* pc = (P2Ctx*)u;
    if (!pc) {
        return;
    }
    uint64_t t = 0U;
    if (!text || !*text) {
        ui_statusf("Phase 2 parameter entry canceled");
        free(pc);
        return;
    }
    if (!parse_required_hex(text, &t)) {
        ui_statusf("Invalid HEX; expected %s", p2_step_title(pc->step));
        ui_prompt_open_string_async(p2_step_title(pc->step), text, 64, cb_p2_step, pc);
        return;
    }
    if (pc->step == 0) {
        pc->w = t;
    } else if (pc->step == 1) {
        pc->s = t;
    } else if (pc->step == 2) {
        pc->n = t;
    }
    pc->step++;
    char pre[64];
    if (pc->step == 1) {
        DSD_SNPRINTF(pre, sizeof pre, "%llX",
                     (unsigned long long)((pc->c && pc->c->state) ? pc->c->state->p2_sysid : 0ULL));
        ui_prompt_open_string_async(p2_step_title(pc->step), pre, sizeof pre, cb_p2_step, pc);
        return;
    }
    if (pc->step == 2) {
        DSD_SNPRINTF(pre, sizeof pre, "%llX",
                     (unsigned long long)((pc->c && pc->c->state) ? pc->c->state->p2_cc : 0ULL));
        ui_prompt_open_string_async(p2_step_title(pc->step), pre, sizeof pre, cb_p2_step, pc);
        return;
    }

    const dsd_app_p25_p2_params_payload p = {pc->w, pc->s, pc->n};

    (void)dsd_app_command_set_p25_p2_params(&p);
    free(pc);
}

// ---- IO callbacks ----

void
cb_io_save_symbol_capture(void* v, const char* path) {
    const UiCtx* c = mutable_ui_ctx_from_callback(v);
    if (!c) {
        return;
    }
    if (path && *path) {
        (void)dsd_app_command_set_string(DSD_APP_CMD_SYMCAP_OPEN, path);
        ui_statusf("Symbol capture open requested");
    }
}

void
cb_udp_out_port(void* u, int ok, int port) {
    UdpOutCtx* ctx = (UdpOutCtx*)u;
    if (!ctx) {
        return;
    }
    if (!ok) {
        free(ctx);
        return;
    }
    ctx->port = port;

    struct {
        char host[256];
        int32_t port;
    } payload = {0};

    DSD_SNPRINTF(payload.host, sizeof payload.host, "%s", ctx->host);
    payload.port = port;
    (void)dsd_app_command_set_endpoint(DSD_APP_CMD_UDP_OUT_CFG, payload.host, payload.port);
    ui_statusf("UDP out requested: %s:%d", ctx->host, ctx->port);
    free(ctx);
}

void
cb_udp_out_host(void* u, const char* host) {
    UdpOutCtx* ctx = (UdpOutCtx*)u;
    if (!ctx) {
        return;
    }
    if (!host || !*host) {
        free(ctx);
        return;
    }
    DSD_SNPRINTF(ctx->host, sizeof ctx->host, "%s", host);
    int port_default = ctx->c->opts->udp_portno > 0 ? ctx->c->opts->udp_portno : 23456;
    ui_prompt_open_int_async("UDP blaster port", port_default, cb_udp_out_port, ctx);
}

void
cb_tcp_port(void* u, int ok, int port) {
    TcpLinkCtx* ctx = (TcpLinkCtx*)u;
    if (!ctx) {
        return;
    }
    if (!ok) {
        free(ctx);
        return;
    }
    ctx->port = port;

    struct {
        char host[256];
        int32_t port;
    } payload = {0};

    DSD_SNPRINTF(payload.host, sizeof payload.host, "%s", ctx->host);
    payload.port = ctx->port;
    (void)dsd_app_command_set_endpoint(DSD_APP_CMD_TCP_CONNECT_AUDIO_CFG, payload.host, payload.port);
    ui_statusf("TCP connect requested: %s:%d", ctx->host, ctx->port);
    free(ctx);
}

void
cb_tcp_host(void* u, const char* host) {
    TcpLinkCtx* ctx = (TcpLinkCtx*)u;
    if (!ctx) {
        return;
    }
    if (!host || !*host) {
        free(ctx);
        return;
    }
    DSD_SNPRINTF(ctx->host, sizeof ctx->host, "%s", host);
    int defp = ctx->c->opts->tcp_portno > 0 ? ctx->c->opts->tcp_portno : 7355;
    ui_prompt_open_int_async("Enter TCP Direct Link Port Number", defp, cb_tcp_port, ctx);
}

void
cb_udp_in_port(void* u, int ok, int port) {
    UdpInCtx* ctx = (UdpInCtx*)u;
    if (!ctx) {
        return;
    }
    if (!ok) {
        free(ctx);
        return;
    }
    ctx->port = port;

    struct {
        char bind[256];
        int32_t port;
    } payload = {0};

    DSD_SNPRINTF(payload.bind, sizeof payload.bind, "%s", ctx->addr);
    payload.port = ctx->port;
    (void)dsd_app_command_set_endpoint(DSD_APP_CMD_UDP_INPUT_CFG, payload.bind, payload.port);
    ui_statusf("UDP input set requested: %s:%d", ctx->addr, ctx->port);
    free(ctx);
}

void
cb_udp_in_addr(void* u, const char* addr) {
    UdpInCtx* ctx = (UdpInCtx*)u;
    if (!ctx) {
        return;
    }
    if (!addr || !*addr) {
        free(ctx);
        return;
    }
    DSD_SNPRINTF(ctx->addr, sizeof ctx->addr, "%s", addr);
    int defp = ctx->c->opts->udp_in_portno > 0 ? ctx->c->opts->udp_in_portno : 7355;
    ui_prompt_open_int_async("Enter UDP bind port", defp, cb_udp_in_port, ctx);
}

void
cb_rig_port(void* u, int ok, int port) {
    RigCtx* ctx = (RigCtx*)u;
    if (!ctx) {
        return;
    }
    if (!ok) {
        free(ctx);
        return;
    }
    ctx->port = port;

    struct {
        char host[256];
        int32_t port;
    } payload = {0};

    DSD_SNPRINTF(payload.host, sizeof payload.host, "%s", ctx->host);
    payload.port = ctx->port;
    (void)dsd_app_command_set_endpoint(DSD_APP_CMD_RIGCTL_CONNECT_CFG, payload.host, payload.port);
    ui_statusf("Rigctl connect requested: %s:%d", ctx->host, ctx->port);
    free(ctx);
}

void
cb_rig_host(void* u, const char* host) {
    RigCtx* ctx = (RigCtx*)u;
    if (!ctx) {
        return;
    }
    if (!host || !*host) {
        free(ctx);
        return;
    }
    DSD_SNPRINTF(ctx->host, sizeof ctx->host, "%s", host);
    int defp = ctx->c->opts->rigctlportno > 0 ? ctx->c->opts->rigctlportno : 4532;
    ui_prompt_open_int_async("Enter RIGCTL Port Number", defp, cb_rig_port, ctx);
}

void
cb_switch_to_wav(void* v, const char* path) {
    const UiCtx* c = mutable_ui_ctx_from_callback(v);
    if (!c) {
        return;
    }
    if (path && *path) {
        (void)dsd_app_command_set_string(DSD_APP_CMD_INPUT_WAV_SET, path);
        ui_statusf("WAV input requested: %s", path);
    }
}

void
cb_switch_to_symbol(void* v, const char* path) {
    const UiCtx* c = mutable_ui_ctx_from_callback(v);
    if (!c) {
        return;
    }
    if (path && *path) {
        /* The stream types are the named exceptions; everything else is a dibit
           capture. Testing for ".bin" instead sent any capture the operator had
           named without that suffix -- nothing appends it, including the "Record
           symbols..." prompt -- to the symbol-stream reader, which parses it as a
           different format and decodes nothing, with no error. */
        const size_t len = strlen(path);
        const int is_stream = (len >= 4 && dsd_strcasecmp(path + len - 4, ".raw") == 0)
                              || (len >= 4 && dsd_strcasecmp(path + len - 4, ".sym") == 0);
        if (is_stream) {
            (void)dsd_app_command_set_string(DSD_APP_CMD_INPUT_SYM_STREAM_SET, path);
            ui_statusf("Symbol stream input requested");
        } else {
            (void)dsd_app_command_set_string(DSD_APP_CMD_SYMBOL_IN_OPEN, path);
            ui_statusf("Symbol input open requested");
        }
    }
}

// ---- Gain callbacks ----

/* The gain prompts send the value as typed, fractions kept, under the gain's rule (<dsd-neo/core/gain_setting.h>): a
   value it refuses is reported with the range and sends nothing, never clamped; an analog value under 1 is auto. */
void
cb_gain_dig(void* u, int ok, double g) {
    const UiCtx* c = mutable_ui_ctx_from_callback(u);
    if (!c || !ok) {
        return;
    }
    if (!dsd_digital_gain_setting(g, &g)) {
        ui_statusf("Digital gain must be 0 (auto) or %g..%g", DSD_DIGITAL_GAIN_MIN, DSD_DIGITAL_GAIN_MAX);
        return;
    }
    (void)dsd_app_command_set_double(DSD_APP_CMD_GAIN_SET, g);
    if (g > 0.0) {
        ui_statusf("Applying digital gain: %.4g", g);
    } else {
        ui_statusf("Applying digital gain: auto");
    }
}

void
cb_gain_ana(void* u, int ok, double g) {
    const UiCtx* c = mutable_ui_ctx_from_callback(u);
    if (!c || !ok) {
        return;
    }
    if (!dsd_analog_gain_setting(g, &g)) {
        ui_statusf("Analog gain must be 0 (auto) or %g..%g", DSD_ANALOG_GAIN_MIN, DSD_ANALOG_GAIN_MAX);
        return;
    }
    (void)dsd_app_command_set_double(DSD_APP_CMD_AGAIN_SET, g);
    if (g > 0.0) {
        ui_statusf("Applying analog gain: %.4g", g);
    } else {
        ui_statusf("Applying analog gain: auto");
    }
}

void
cb_input_vol(void* u, int ok, int m) {
    const UiCtx* c = mutable_ui_ctx_from_callback(u);
    if (!c) {
        return;
    }
    if (ok) {
        int adjusted = 0;
        m = clamp_int_with_notice("Input volume", m, 1, 16, &adjusted);
        int32_t v = m;
        (void)dsd_app_command_set_i32(DSD_APP_CMD_INPUT_VOL_SET, v);
        if (!adjusted) {
            ui_statusf("Applying input volume: %dX", m);
        }
    }
}

// ---- RTL callbacks ----

void
cb_rtl_dev_text(void* u, const char* text) {
    UiCtx* c = mutable_ui_ctx_from_callback(u);
    if (!c || !text) {
        return;
    }
    int index = 0;
    char serial[DSD_RTL_SERIAL_MAX + 1];
    switch (dsd_rtl_device_field_parse(text, &index, serial, sizeof serial)) {
        case DSD_RTL_DEV_EMPTY: return;
        case DSD_RTL_DEV_INDEX: (void)dsd_app_command_set_i32(DSD_APP_CMD_RTL_SET_DEV, index); return;
        case DSD_RTL_DEV_SERIAL: (void)dsd_app_command_set_string(DSD_APP_CMD_RTL_SET_DEV_SERIAL, serial); return;
        case DSD_RTL_DEV_INVALID:
        default:
            /* The prompt shows the status in its own rows, next to the text it refers to (as the frequency's). */
            ui_statusf("Enter an index like 0 or a serial like 00000001");
            ui_open_rtl_device_prompt(c, text);
            return;
    }
}

void
cb_rtl_freq_text(void* u, const char* text) {
    UiCtx* c = mutable_ui_ctx_from_callback(u);
    if (!c) {
        return;
    }
    uint32_t hz = 0U;
    const int result = dsd_parse_freq_entry_hz(text, &hz);
    if (result == DSD_FREQ_ENTRY_EMPTY) {
        return;
    }
    if (result != DSD_FREQ_ENTRY_OK) {
        /* The prompt shows the status in its own rows, so the reason sits next to the text it refers to (issue #670). */
        ui_statusf("%s", dsd_freq_entry_result_text(result));
        ui_open_freq_prompt(c, text);
        return;
    }
    (void)dsd_app_command_set_u32(DSD_APP_CMD_RTL_SET_FREQ, hz);
}

void
cb_rtl_gain(void* u, int ok, int g) {
    const UiCtx* c = mutable_ui_ctx_from_callback(u);
    if (!c) {
        return;
    }
    if (ok) {
        int adjusted = 0;
        g = clamp_int_with_notice("RTL gain", g, 0, 49, &adjusted);
        int32_t v = g;
        (void)dsd_app_command_set_i32(DSD_APP_CMD_RTL_SET_GAIN, v);
        if (!adjusted) {
            ui_statusf("Applying RTL gain: %d", g);
        }
    }
}

void
cb_rtl_ppm(void* u, int ok, int p) {
    const UiCtx* c = mutable_ui_ctx_from_callback(u);
    if (!c) {
        return;
    }
    if (ok) {
        int adjusted = 0;
        p = clamp_int_with_notice("RTL PPM", p, -200, 200, &adjusted);
        int32_t v = p;
        (void)dsd_app_command_set_i32(DSD_APP_CMD_RTL_SET_PPM, v);
        if (!adjusted) {
            ui_statusf("Applying RTL PPM: %d", p);
        }
    }
}

void
cb_rtl_bw(void* u, int ok, int bw) {
    const UiCtx* c = mutable_ui_ctx_from_callback(u);
    if (!c) {
        return;
    }
    if (ok) {
        int adjusted = 0;
        /* Snapped to the nearest selectable bandwidth, the narrower of two as near. */
        const int best = dsd_analog_rtl_dsp_bw_nearest(bw, DSD_ANALOG_RTL_DSP_BW_MAX_KHZ);
        if (best != bw) {
            char allowed[64];
            (void)dsd_analog_rtl_dsp_bw_list(DSD_ANALOG_RTL_DSP_BW_MAX_KHZ, allowed, sizeof allowed);
            adjusted = 1;
            ui_statusf("RTL BW adjusted to %d kHz (allowed: %s)", best, allowed);
        }
        bw = best;
        int32_t v = bw;
        (void)dsd_app_command_set_i32(DSD_APP_CMD_RTL_SET_BW, v);
        if (!adjusted) {
            ui_statusf("Applying RTL BW: %d kHz", bw);
        }
    }
}

void
cb_rtl_sql(void* u, int ok, double dB) {
    const UiCtx* c = mutable_ui_ctx_from_callback(u);
    if (!c) {
        return;
    }
    if (ok) {
        double v = dB;
        (void)dsd_app_command_set_double(DSD_APP_CMD_RTL_SET_SQL_DB, v);
    }
}

void
cb_rtl_sql_text(void* u, const char* text) {
    const UiCtx* c = mutable_ui_ctx_from_callback(u);
    if (!c || !text) {
        return;
    }
    dsd_squelch_setting setting;
    char why[96];
    if (dsd_squelch_setting_parse(text, &setting, why, sizeof why) != 0) {
        ui_statusf("Squelch: %s", why);
        return;
    }
    dsd_app_squelch_setting_payload payload;
    DSD_MEMSET(&payload, 0, sizeof payload);
    payload.mode = setting.mode;
    payload.margin_db = setting.margin_db;
    payload.level = setting.level;
    (void)dsd_app_command_submit(DSD_APP_CMD_RTL_SET_SQL_SETTING, &payload, sizeof payload);
}

void
cb_rtl_vol(void* u, int ok, int m) {
    const UiCtx* c = mutable_ui_ctx_from_callback(u);
    if (!c) {
        return;
    }
    if (ok) {
        int adjusted = 0;
        m = clamp_int_with_notice("RTL monitor gain", m, 0, 3, &adjusted);
        int32_t v = m;
        (void)dsd_app_command_set_i32(DSD_APP_CMD_RTL_SET_VOL_MULT, v);
        if (!adjusted) {
            ui_statusf("Applying RTL monitor gain: %dX", m);
        }
    }
}

// ---- DSP/Env callbacks ----

void
cb_input_warn(void* v, int ok, double thr) {
    const UiCtx* c = mutable_ui_ctx_from_callback(v);
    if (!c) {
        return;
    }
    if (!ok) {
        return;
    }
    int adjusted = 0;
    thr = clamp_double_with_notice("Input warning threshold", thr, -200.0, 0.0, &adjusted);
    (void)dsd_app_command_set_double(DSD_APP_CMD_INPUT_WARN_DB_SET, thr);
    env_set_double("DSD_NEO_INPUT_WARN_DB", thr);
    if (!adjusted) {
        ui_statusf("Applying input warning threshold: %.1f dBFS", thr);
    }
}

/* A numeric row's edit (issue #1037): checked against the variable's range before anything is written, published at
   once; a refusal, a write the store refuses or a publication that fails is said on the status line. */
static void
apply_env_edit_double(const char* name, double v) {
    char why[160];
    if (!env_edit_took(env_edit_double(name, v, why, sizeof why))) {
        ui_statusf("%s", why);
    }
}

void
cb_set_p25_num(void* u, int ok, double val) {
    P25NumCtx* pc = (P25NumCtx*)u;
    if (!pc) {
        return;
    }
    if (ok) {
        apply_env_edit_double(pc->name, val);
    }
    free(pc);
}

void
cb_audio_lpf(void* v, int ok, int hz) {
    const UiCtx* c = mutable_ui_ctx_from_callback(v);
    if (!c || !ok) {
        return;
    }
    if (hz <= 0) {
        ui_env_override("DSD_NEO_AUDIO_LPF", "off");
    } else {
        env_set_int("DSD_NEO_AUDIO_LPF", hz);
    }
    (void)reparse_or_report();
}

void
cb_auto_ppm_snr(void* v, int ok, double d) {
    (void)v;
    if (ok) {
        apply_env_edit_double("DSD_NEO_AUTO_PPM_SNR_DB", d);
    }
}

void
cb_auto_ppm_pwr(void* v, int ok, double d) {
    (void)v;
    if (ok) {
        apply_env_edit_double("DSD_NEO_AUTO_PPM_PWR_DB", d);
    }
}

/* An rtl_tcp row's edit (issue #1037): checked and published as the numeric rows are, then a running rtl_tcp stream is
   restarted so its socket and prebuffer take the setting; a refused edit, or the unchanged default, restarts nothing. */
static void
apply_tcp_edit(const UiCtx* c, const char* name, int v) {
    char why[160];
    const env_edit_result r = env_edit_int(name, v, why, sizeof why);
    if (!env_edit_took(r)) {
        ui_statusf("%s", why);
    }
    if (r != ENV_EDIT_APPLIED) {
        return;
    }
    if (c && c->opts && c->opts->audio_in_type == AUDIO_IN_RTL) {
        (void)dsd_app_command_action(DSD_APP_CMD_RTL_RESTART);
    }
}

void
cb_tcp_prebuf(void* v, int ok, int ms) {
    if (ok) {
        apply_tcp_edit(mutable_ui_ctx_from_callback(v), "DSD_NEO_TCP_PREBUF_MS", ms);
    }
}

void
cb_tcp_rcvbuf(void* v, int ok, int sz) {
    if (ok) {
        apply_tcp_edit(mutable_ui_ctx_from_callback(v), "DSD_NEO_TCP_RCVBUF", sz);
    }
}

void
cb_tcp_rcvtimeo(void* v, int ok, int ms) {
    if (ok) {
        apply_tcp_edit(mutable_ui_ctx_from_callback(v), "DSD_NEO_TCP_RCVTIMEO", ms);
    }
}

// ---- LRRP callback ----

void
cb_lr_custom(void* v, const char* path) {
    const UiCtx* c = mutable_ui_ctx_from_callback(v);
    if (!c) {
        return;
    }
    if (path && *path) {
        (void)dsd_app_command_set_string(DSD_APP_CMD_LRRP_SET_CUSTOM, path);
        ui_statusf("LRRP custom output requested");
    }
}

// ---- Env editor callbacks ----

void
env_edit_ctx_dispose(void* u) {
    free(u);
}

void
cb_env_edit_value(void* u, const char* val) {
    const EnvEditCtx* ec = (const EnvEditCtx*)owned_context(u);
    if (!ec || !val) {
        return;
    }
    /* A session override (#782): the process environment is never written while the decoder reads it. */
    if (dsd_env_set(DSD_ENV_LAYER_SESSION, ec->name, *val ? val : NULL) != 0) {
        /* EINVAL: a name the store refuses; ENOMEM: a full table or no memory. */
        ui_statusf("Could not set %s: %s", ec->name,
                   errno == EINVAL ? "invalid variable name" : "too many variables changed");
    } else if (*val) {
        ui_statusf("Set %s", ec->name);
    } else {
        ui_statusf("Cleared %s", ec->name);
    }
    // Apply to runtime config as appropriate
    (void)reparse_or_report();
}

void
cb_env_edit_name(void* u, const char* name) {
    (void)u; /* the context is taken below, once the name is good */
    if (!name || !*name) {
        return; /* the name prompt disposes the context */
    }
    // Require DSD_NEO_ prefix for safety
    if (dsd_strncasecmp(name, "DSD_NEO_", 8) != 0) {
        ui_statusf("Variable name must start with DSD_NEO_");
        return;
    }
    if (strchr(name, '=') != NULL) {
        ui_statusf("Variable name cannot contain =");
        return;
    }
    /* Read at the start only: an edit would reach nothing (issue #1072). */
    const char* setting = dsd_start_environment_setting(name);
    if (setting != NULL) {
        ui_statusf("%s not changed: the menu row \"%s\" sets it", name, setting);
        return;
    }
    /* Taken from the name prompt and handed to the value prompt, which disposes it when it completes. */
    EnvEditCtx* ec = (EnvEditCtx*)ui_prompt_take_context();
    if (!ec) {
        return;
    }
    DSD_SNPRINTF(ec->name, sizeof ec->name, "%s", name);
    /* The prompt copies the prefill; the copy here is zeroed, since a value may be a key or token. */
    char cur[256];
    (void)dsd_env_copy(ec->name, cur, sizeof cur);
    ui_prompt_open_string_owned("Enter value (empty to clear)", cur, sizeof cur, cb_env_edit_value, ec,
                                env_edit_ctx_dispose);
    DSD_SECURE_ZERO(cur, sizeof cur);
}

// ---- M17 callback ----

void
cb_m17_user_data(void* u, const char* text) {
    M17Ctx* mc = (M17Ctx*)u;
    if (mc && mc->c && text && *text) {
        (void)dsd_app_command_set_string(DSD_APP_CMD_M17_USER_DATA_SET, text);
        ui_statusf("M17 user data set requested");
    }
    free(mc);
}

// ---- Chooser completion handlers ----

static void
chooser_free_lists(const char** names, char** bufs, int n, const char** labels) {
    if (names) {
        for (int i = 0; i < n; i++) {
            free((void*)names[i]);
        }
    }
    if (bufs) {
        for (int i = 0; i < n; i++) {
            free(bufs[i]);
        }
    }
    free((void*)labels);
    free((void*)names);
    free((void*)bufs);
}

void
pulse_sel_ctx_dispose(void* u) {
    PulseSelCtx* pc = (PulseSelCtx*)u;
    if (pc) {
        chooser_free_lists(pc->names, pc->bufs, pc->n, pc->labels);
        free(pc->too_long);
        free(pc);
    }
}

/* The name of the device picked at @p sel, or NULL, having said why, when it cannot be opened: its own name is too long
   to open it by, or the chooser's copy of the name failed. */
static const char*
pulse_sel_name(const PulseSelCtx* pc, int sel) {
    if (pc->too_long != NULL && pc->too_long[sel]) {
        ui_statusf("Can't open that device: its name is longer than %d bytes", DSD_AUDIO_DEVICE_NAME_MAX);
        return NULL;
    }
    if (pc->names[sel] == NULL) {
        ui_statusf("Can't open that device: out of memory");
    }
    return pc->names[sel];
}

void
chooser_done_pulse_out(void* u, int sel) {
    const PulseSelCtx* pc = (const PulseSelCtx*)owned_context(u);
    if (pc && sel >= 0 && sel < pc->n) {
        const char* name = pulse_sel_name(pc, sel);
        if (name == NULL) {
            return;
        }
        (void)dsd_app_command_set_string(DSD_APP_CMD_PULSE_OUT_SET, name);
        ui_statusf("Pulse out requested: %s", name);
    }
}

void
chooser_done_pulse_in(void* u, int sel) {
    const PulseSelCtx* pc = (const PulseSelCtx*)owned_context(u);
    if (pc && sel >= 0 && sel < pc->n) {
        const char* name = pulse_sel_name(pc, sel);
        if (name == NULL) {
            return;
        }
        (void)dsd_app_command_set_string(DSD_APP_CMD_PULSE_IN_SET, name);
        ui_statusf("Pulse in requested: %s", name);
    }
}
