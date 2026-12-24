// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2025 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Action handlers for menu items.
 */

#include "menu_actions.h"
#include <dsd-neo/app_control/analog_width_view.h>
#include <dsd-neo/app_control/commands.h>
#include <dsd-neo/app_control/config_files.h>
#include <dsd-neo/app_control/frontend.h>
#include <dsd-neo/app_control/input_view.h>
#include <dsd-neo/app_control/rtl_device_view.h>
#include <dsd-neo/app_control/rtl_gain_view.h>
#include <dsd-neo/app_control/rx_tone_view.h>
#include <dsd-neo/app_control/scan_avoid_view.h>
#include <dsd-neo/app_control/scan_row_view.h>
#include <dsd-neo/app_control/squelch_view.h>
#include <dsd-neo/core/analog_tone.h>
#include <dsd-neo/core/constants.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/parse.h>
#include <dsd-neo/core/power.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/talkgroup_policy.h>
#include <dsd-neo/platform/audio.h>
#include <dsd-neo/platform/env.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/runtime/analog_channel.h>
#include <dsd-neo/runtime/analog_tones.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/decode_mode.h>
#include <dsd-neo/runtime/freq_parse.h>
#include <dsd-neo/runtime/scan_mode.h>
#include <dsd-neo/runtime/scan_row_edit.h>
#include <dsd-neo/runtime/squelch.h>
#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "csv_picker.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "dsd-neo/runtime/call_alert.h"
#include "dsd-neo/runtime/scan_options.h"
#include "dsd-neo/ui/menu_core.h"
#include "menu_callbacks.h"
#include "menu_env.h"
#include "menu_internal.h"
#include "menu_labels.h"
#include "menu_prompts.h"
#include "rr_panel.h"
#include "scan_list_modal.h"

// ---- Main menu actions ----

/* The menu's context an action or a prompt or chooser callback is handed (void*, as NcMenuItem.on_select and the
   callbacks take it): the frame's published pair, read-only (issue #672, B9). */
static UiCtx*
ui_ctx_from_action(void* v) {
    return (UiCtx*)v;
}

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
act_toggle_invert(void* v) {
    UNUSED(v);
    (void)dsd_app_command_action(DSD_APP_CMD_INVERT_TOGGLE);
}

void
act_toggle_payload(void* v) {
    UNUSED(v);
    (void)dsd_app_command_action(DSD_APP_CMD_PAYLOAD_TOGGLE);
}

void
act_reset_eh(void* v) {
    UNUSED(v);
    (void)dsd_app_command_action(DSD_APP_CMD_EH_RESET);
}

void
act_exit(void* v) {
    UNUSED(v);
    (void)dsd_app_command_action(DSD_APP_CMD_QUIT);
}

// ---- Event/WAV/DSP actions ----

void
act_event_log_set(void* v) {
    UiCtx* c = (UiCtx*)v;
    ui_prompt_open_string_async("Event log filename", c->opts->event_out_file, 1024, cb_event_log_set, c);
}

void
act_event_log_disable(void* v) {
    UNUSED(v);
    (void)dsd_app_command_action(DSD_APP_CMD_EVENT_LOG_DISABLE);
}

void
act_static_wav(void* v) {
    UiCtx* c = (UiCtx*)v;
    ui_prompt_open_string_async("Static WAV filename", c->opts->wav_out_file, 1024, cb_static_wav, c);
}

/* The analog pause hold (issues #756 and #667), opened on the value in force as stored: 0 turns it off. */
void
act_analog_record_max_gap(void* v) {
    UiCtx* c = (UiCtx*)v;
    ui_prompt_open_int_async("Analog pause hold (ms, 0 = off)", c->opts->analog_record_max_gap_ms,
                             cb_analog_record_max_gap, c);
}

/* The NFM pre-roll (issue #668), opened on the value in force: 0 turns it off. */
void
act_analog_record_preroll(void* v) {
    UiCtx* c = (UiCtx*)v;
    ui_prompt_open_int_async("NFM pre-roll (ms, 0 = off)", c->opts->analog_record_preroll_ms, cb_analog_record_preroll,
                             c);
}

void
act_raw_wav(void* v) {
    UiCtx* c = (UiCtx*)v;
    ui_prompt_open_string_async("Raw WAV filename", c->opts->wav_out_file_raw, 1024, cb_raw_wav, c);
}

void
act_dsp_out(void* v) {
    UiCtx* c = (UiCtx*)v;
    ui_prompt_open_string_async("DSP output base filename", c->opts->dsp_out_file, 256, cb_dsp_out, c);
}

// ---- Config actions ----

void
act_config_load(void* v) {
    UiCtx* c = (UiCtx*)v;
    const char* def = NULL;
    if (c && c->state && c->state->config_autosave_path[0] != '\0') {
        def = c->state->config_autosave_path;
    } else {
        def = dsd_user_config_default_path();
    }
    ui_prompt_open_string_async("Load config from path", (def && *def) ? def : "", UI_CONFIG_PATH_PROMPT_CAP,
                                cb_config_load, v);
}

static int
config_profile_copy_source_path(const UiCtx* c, char* path, size_t path_size) {
    if (!path || path_size == 0) {
        return 0;
    }
    path[0] = '\0';

    const char* src = NULL;
    if (c && c->state && c->state->config_autosave_path[0] != '\0') {
        src = c->state->config_autosave_path;
    } else {
        src = dsd_user_config_default_path();
    }
    if (!src || !*src) {
        ui_statusf("No config path for profiles");
        return 0;
    }

    int n = DSD_SNPRINTF(path, path_size, "%s", src);
    if (n < 0 || n >= (int)path_size) {
        path[path_size - 1] = '\0';
        ui_statusf("Config path too long for profiles");
        return 0;
    }
    return 1;
}

static ProfileSelCtx*
config_profile_create_context(const char* path, const char** names, int count) {
    if (!path || !*path || !names || count <= 0) {
        return NULL;
    }

    ProfileSelCtx* pctx = (ProfileSelCtx*)calloc(1, sizeof(ProfileSelCtx));
    if (!pctx) {
        return NULL;
    }
    pctx->n = count;
    int n = DSD_SNPRINTF(pctx->path, sizeof pctx->path, "%s", path);
    if (n < 0 || n >= (int)sizeof pctx->path) {
        config_profile_ctx_dispose(pctx);
        return NULL;
    }

    pctx->labels = (const char**)calloc((size_t)count, sizeof(char*));
    pctx->names = (const char**)calloc((size_t)count, sizeof(char*));
    if (!pctx->labels || !pctx->names) {
        config_profile_ctx_dispose(pctx);
        return NULL;
    }

    for (int i = 0; i < count; i++) {
        pctx->names[i] = dsd_strdup(names[i] ? names[i] : "");
        if (!pctx->names[i]) {
            config_profile_ctx_dispose(pctx);
            return NULL;
        }
        pctx->labels[i] = pctx->names[i];
    }

    return pctx;
}

void
act_config_load_profile(void* v) {
    const UiCtx* c = ui_ctx_from_action(v);
    if (!c || !c->state) {
        return;
    }

    char path[1024];
    if (!config_profile_copy_source_path(c, path, sizeof path)) {
        return;
    }

    const char* names[32];
    char names_buf[32 * 56]; /* room for 32 names of the most a profile name holds (55 bytes) */
    int omitted = 0;
    int count = dsd_app_config_list_profiles(path, names, names_buf, sizeof names_buf,
                                             (int)(sizeof names / sizeof names[0]), &omitted);
    if (count < 0) {
        ui_statusf("Failed to read profiles (exit autosave held, see log): %.*s", UI_CONFIG_STATUS_PATH_MAX, path);
        return;
    }
    if (count == 0) {
        ui_statusf("No profiles found in %s", path);
        return;
    }

    ProfileSelCtx* pctx = config_profile_create_context(path, names, count);
    if (!pctx) {
        ui_statusf("Out of memory");
        return;
    }

    ui_chooser_start_owned("Load Profile", pctx->labels, pctx->n, 0, chooser_done_config_profile, pctx,
                           config_profile_ctx_dispose);
    if (omitted > 0 && ui_chooser_active()) {
        /* The chooser holds 32 (issue #1043); docs/ui-terminal.md says how to load the rest. Short for the chooser's one
           status row on a narrow terminal. */
        ui_statusf("%d more not shown", omitted);
    }
}

void
act_config_save_current(void* v) {
    UiCtx* c = (UiCtx*)v;
    if (!c || !c->state) {
        return;
    }

    const char* path = NULL;
    if (c->state->config_autosave_path[0] != '\0') {
        path = c->state->config_autosave_path;
    } else {
        path = dsd_user_config_default_path();
    }

    if (!path || !*path) {
        ui_statusf("No config path; nothing saved");
        return;
    }

    if (!c->opts) {
        ui_statusf("Decoder settings are not available yet");
        return;
    }
    if (dsd_app_config_save(path, c->opts, c->state, 0) == 0) {
        ui_statusf("Config saved to %s", path);
    } else {
        ui_statusf("Failed to save config to %s", path);
    }
}

// cppcheck-suppress-begin constParameterPointer
void
act_config_save_default(void* v) {
    const UiCtx* c = (const UiCtx*)v;
    if (!c || !c->state) {
        return;
    }
    const char* path = dsd_user_config_default_path();
    if (!path || !*path) {
        ui_statusf("No default config path; nothing saved");
        return;
    }
    if (!c->opts) {
        ui_statusf("Decoder settings are not available yet");
        return;
    }
    const int saved = dsd_app_config_save(path, c->opts, c->state, 1);
    if (saved == 0) {
        ui_statusf("Config saved to %.*s", UI_CONFIG_STATUS_PATH_MAX, path);
    } else if (saved > 0) {
        /* Written, but the session's autosave does not name it: a held exit autosave stays held (issue #1024). */
        ui_statusf("Config saved; autosave target not changed: %.*s", UI_CONFIG_STATUS_PATH_MAX, path);
    } else {
        ui_statusf("Failed to save config to %.*s", UI_CONFIG_STATUS_PATH_MAX, path);
    }
}

// cppcheck-suppress-end constParameterPointer

void
act_config_save_as(void* v) {
    const char* def = dsd_user_config_default_path();
    ui_prompt_open_string_async("Save config to path", (def && *def) ? def : "", UI_CONFIG_PATH_PROMPT_CAP,
                                cb_config_save_as, v);
}

// ---- Trunking/scanner actions ----

void
act_crc_relax(void* v) {
    UNUSED(v);
    (void)dsd_app_command_action(DSD_APP_CMD_AGGR_SYNC_TOGGLE);
}

void
act_trunk_toggle(void* v) {
    UNUSED(v);
    (void)dsd_app_command_action(DSD_APP_CMD_TRUNK_TOGGLE);
    ui_statusf("Trunking toggle requested...");
}

void
act_scan_toggle(void* v) {
    UNUSED(v);
    (void)dsd_app_command_action(DSD_APP_CMD_SCANNER_TOGGLE);
    ui_statusf("Scanner toggle requested...");
}

void
act_lcw_toggle(void* v) {
    UNUSED(v);
    (void)dsd_app_command_action(DSD_APP_CMD_LCW_RETUNE_TOGGLE);
}

void
act_p25_enc_lockout(void* v) {
    UNUSED(v);
    (void)dsd_app_command_action(DSD_APP_CMD_TRUNK_ENC_TOGGLE);
}

void
act_enc_lockout_clear(void* v) {
    UNUSED(v);
    (void)dsd_app_command_action(DSD_APP_CMD_ENC_LOCKOUT_CLEAR);
}

void
act_setmod_bw(void* v) {
    UiCtx* c = (UiCtx*)v;
    ui_prompt_open_int_async("Setmod BW (Hz)", c->opts->setmod_bw, cb_setmod_bw, c);
}

void
act_import_chan(void* v) {
    UiCtx* c = (UiCtx*)v;
    ui_csv_import_picker_open("chan", "Channel map CSV", NULL, 1024, cb_import_chan, c);
}

void
act_import_p25_bandplan(void* v) {
    UiCtx* c = (UiCtx*)v;
    // No sidecar kind carries a band plan yet, so the picker falls straight to the path prompt.
    ui_csv_import_picker_open("iden", "P25 band plan CSV", NULL, 1024, cb_import_p25_bandplan, c);
}

void
act_export_p25_bandplan(void* v) {
    UiCtx* c = (UiCtx*)v;
    // Name the file after the system it was learned on when there is exactly
    // one: under trunk scan the export merges every target's tables, so the
    // identity of the one on air would mislabel it.
    char name[64];
    const dsd_state* st = c ? c->state : NULL;
    const int single_system = (c && c->opts && c->opts->trunk_scan_enabled != 1);
    if (single_system && st && st->p2_wacn != 0ULL && st->p2_sysid != 0ULL) {
        DSD_SNPRINTF(name, sizeof name, "p25_bandplan_%05llX_%03llX.csv", (unsigned long long)st->p2_wacn,
                     (unsigned long long)st->p2_sysid);
    } else {
        DSD_SNPRINTF(name, sizeof name, "%s", "p25_bandplan.csv");
    }
    char def[1024];
    const char* dir = dsd_user_imports_dir();
    if (dir && *dir) {
        DSD_SNPRINTF(def, sizeof def, "%s/%s", dir, name);
    } else {
        DSD_SNPRINTF(def, sizeof def, "%s", name);
    }
    ui_prompt_open_string_async("Export P25 band plan to path", def, sizeof def, cb_export_p25_bandplan, c);
}

/* The path prompt starts at the configured group list file, the one Reload group list reads: importing it again, or a
   file beside it, is then an edit of its path instead of a retype. */
void
act_import_group(void* v) {
    UiCtx* c = (UiCtx*)v;
    ui_csv_import_picker_open("group", "Group list CSV", menu_configured_group_file(c), 1024, cb_import_group, c);
}

/* Reload group list (discussion #748): the decoder resolves the file after the scan scope is set aside, so the
   command carries no path. A successful reload clears temporary TG avoids and call skips, so the row has no hotkey. */
void
act_group_list_reload(void* v) {
    UNUSED(v);
    (void)dsd_app_command_action(DSD_APP_CMD_IMPORT_GROUP_LIST_RELOAD);
    ui_statusf("Reloading group list...");
}

void
act_import_src(void* v) {
    UiCtx* c = (UiCtx*)v;
    ui_csv_import_picker_open("src", "Source ID list CSV", NULL, 1024, cb_import_src, c);
}

void
act_allow_toggle(void* v) {
    UNUSED(v);
    (void)dsd_app_command_action(DSD_APP_CMD_TRUNK_WLIST_TOGGLE);
}

void
act_tune_group(void* v) {
    UNUSED(v);
    (void)dsd_app_command_action(DSD_APP_CMD_TRUNK_GROUP_TOGGLE);
}

void
act_tune_priv(void* v) {
    UNUSED(v);
    (void)dsd_app_command_action(DSD_APP_CMD_TRUNK_PRIV_TOGGLE);
}

void
act_tune_data(void* v) {
    UNUSED(v);
    (void)dsd_app_command_action(DSD_APP_CMD_TRUNK_DATA_TOGGLE);
}

void
act_tg_hold(void* v) {
    UiCtx* c = (UiCtx*)v;
    ui_prompt_open_int_async("TG Hold", (int)c->state->tg_hold, cb_tg_hold, c);
}

void
act_hangtime(void* v) {
    UiCtx* c = (UiCtx*)v;
    ui_prompt_open_double_async("Hangtime seconds", c->opts->trunk_hangtime, cb_hangtime, c);
}

void
act_scan_voice_only(void* v) {
    UiCtx* c = (UiCtx*)v;
    const dsd_scan_settings* configured = dsd_scan_mode_configured_view(c ? c->state : NULL);
    const int active = configured ? configured->scan_voice_only : (c && c->opts && c->opts->scan_voice_only);
    int32_t on = active ? 0 : 1;
    (void)dsd_app_command_set_i32(DSD_APP_CMD_SCAN_VOICE_ONLY_SET, on);
}

void
act_scan_voice_qualify(void* v) {
    UiCtx* c = (UiCtx*)v;
    const dsd_scan_settings* configured = dsd_scan_mode_configured_view(c->state);
    const int ms = configured ? configured->scan_voice_qualify_ms : c->opts->scan_voice_qualify_ms;
    ui_prompt_open_int_async("Voice qualify (ms)", ms, cb_scan_voice_qualify, c);
}

void
act_scan_voice_hold(void* v) {
    UiCtx* c = (UiCtx*)v;
    const dsd_scan_settings* configured = dsd_scan_mode_configured_view(c->state);
    const int ms = configured ? configured->scan_voice_hold_ms : c->opts->scan_voice_hold_ms;
    ui_prompt_open_int_async("Voice hold (ms)", ms, cb_scan_voice_hold, c);
}

/* Session-wide (#834): toggles the live setting through app-control; scan rows never carry it. */
void
act_scan_skip_silent(void* v) {
    const UiCtx* c = ui_ctx_from_action(v);
    const int32_t on = (c && c->opts && c->opts->scan_skip_silent) ? 0 : 1;
    (void)dsd_app_command_set_i32(DSD_APP_CMD_SCAN_SKIP_SILENT_SET, on);
}

void
act_rr_import(void* v) {
    const UiCtx* c = ui_ctx_from_action(v);
    if (!c || !c->opts) {
        return;
    }
    rr_panel_open_import(c->opts, c->state);
}

void
act_rr_library(void* v) {
    const UiCtx* c = ui_ctx_from_action(v);
    if (!c || !c->opts) {
        return;
    }
    rr_panel_open_library(c->opts, c->state);
}

void
act_rr_account_user(void* v) {
    UiCtx* c = (UiCtx*)v;
    if (!c || !c->opts) {
        return;
    }
    ui_prompt_open_string_async("RadioReference username", c->opts->rr_username, sizeof c->opts->rr_username,
                                cb_rr_account_user, c);
}

void
act_rr_account_key(void* v) {
    UiCtx* c = (UiCtx*)v;
    if (!c || !c->opts) {
        return;
    }
    ui_prompt_open_string_async("RadioReference application key", c->opts->rr_app_key, sizeof c->opts->rr_app_key,
                                cb_rr_account_key, c);
}

// ---- DMR/TDMA actions ----

void
act_rev_mute(void* v) {
    UNUSED(v);
    (void)dsd_app_command_action(DSD_APP_CMD_REVERSE_MUTE_TOGGLE);
}

void
act_dmr_le(void* v) {
    UNUSED(v);
    (void)dsd_app_command_action(DSD_APP_CMD_DMR_LE_TOGGLE);
}

void
act_slot_pref(void* v) {
    UiCtx* c = (UiCtx*)v;
    ui_prompt_open_int_async("Slot 1 or 2", c->opts->slot_preference + 1, cb_slot_pref, c);
}

// ---- Key import actions ----

void
act_keys_dec(void* v) {
    UiCtx* c = (UiCtx*)v;
    ui_prompt_open_string_async("Keys CSV (DEC)", NULL, 1024, cb_keys_dec, c);
}

void
act_keys_hex(void* v) {
    UiCtx* c = (UiCtx*)v;
    ui_prompt_open_string_async("Keys CSV (HEX)", NULL, 1024, cb_keys_hex, c);
}

/* The six stream keys: masked, and sent whole or not at all (issue #1037). */
void
act_tyt_ap(void* v) {
    UiCtx* c = (UiCtx*)v;
    ui_prompt_open_secret_whole_async("TYT AP string", UI_STREAM_KEY_MAX + 1, cb_tyt_ap, c);
}

void
act_retevis_rc2(void* v) {
    UiCtx* c = (UiCtx*)v;
    ui_prompt_open_secret_whole_async("Retevis AP string", UI_STREAM_KEY_MAX + 1, cb_retevis_rc2, c);
}

void
act_tyt_ep(void* v) {
    UiCtx* c = (UiCtx*)v;
    ui_prompt_open_secret_whole_async("TYT EP string", UI_STREAM_KEY_MAX + 1, cb_tyt_ep, c);
}

void
act_ken_scr(void* v) {
    UiCtx* c = (UiCtx*)v;
    ui_prompt_open_secret_whole_async("Kenwood scrambler", UI_STREAM_KEY_SHORT_MAX + 1, cb_ken_scr, c);
}

void
act_anytone_bp(void* v) {
    UiCtx* c = (UiCtx*)v;
    ui_prompt_open_secret_whole_async("Anytone BP", UI_STREAM_KEY_SHORT_MAX + 1, cb_anytone_bp, c);
}

void
act_xor_ks(void* v) {
    UiCtx* c = (UiCtx*)v;
    ui_prompt_open_secret_whole_async("XOR keystream", UI_STREAM_KEY_MAX + 1, cb_xor_ks, c);
}

// ---- P25 Phase 2 actions ----

void
act_p2_params(void* v) {
    UiCtx* c = (UiCtx*)v;
    P2Ctx* pc = (P2Ctx*)calloc(1, sizeof(P2Ctx));
    if (!pc) {
        return;
    }
    pc->c = c;
    pc->step = 0;
    pc->w = pc->s = pc->n = 0ULL;
    char pre[64];
    DSD_SNPRINTF(pre, sizeof pre, "%llX", (unsigned long long)c->state->p2_wacn);
    ui_prompt_open_string_async("Enter Phase 2 WACN (HEX)", pre, sizeof pre, cb_p2_step, pc);
}

// ---- Env/Advanced actions ----

void
act_set_input_warn(void* v) {
    UiCtx* c = (UiCtx*)v;
    double thr = c ? c->opts->input_warn_db : env_get_double("DSD_NEO_INPUT_WARN_DB", -40.0);
    ui_prompt_open_double_async("Low input warning threshold (dBFS)", thr, cb_input_warn, c);
}

void
act_deemph_cycle(void* v) {
    UNUSED(v);
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    int mode = cfg ? cfg->deemph_mode : DSD_NEO_DEEMPH_UNSET;
    mode = (mode + 1) % 5; // cycle through UNSET->OFF->50->75->NFM->UNSET
    switch (mode) {
        case DSD_NEO_DEEMPH_UNSET: ui_env_override("DSD_NEO_DEEMPH", ""); break;
        case DSD_NEO_DEEMPH_OFF: ui_env_override("DSD_NEO_DEEMPH", "off"); break;
        case DSD_NEO_DEEMPH_50: ui_env_override("DSD_NEO_DEEMPH", "50"); break;
        case DSD_NEO_DEEMPH_75: ui_env_override("DSD_NEO_DEEMPH", "75"); break;
        case DSD_NEO_DEEMPH_NFM: ui_env_override("DSD_NEO_DEEMPH", "nfm"); break;
        default: break;
    }
    (void)reparse_or_report();
}

void
act_set_audio_lpf(void* v) {
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    int def = (cfg && cfg->audio_lpf_is_set && !cfg->audio_lpf_disable) ? cfg->audio_lpf_cutoff_hz : 0;
    ui_prompt_open_int_async("Audio LPF cutoff Hz (0=off)", def, cb_audio_lpf, v);
}

// ---- "This channel" session edits (issue #518) ----

/* While a scan row is on air and takes a session edit of a row's setting, the squelch, width, gain and tone rows open
   this chooser first: the configured default (the row's own prompt, as with no scan), this channel's own value for the
   rest of the session, this channel following the default (offered when its list sets one), or back to the list value
   (offered when it runs an edit). The edit goes to the row named when the chooser opened, whatever the scan has moved
   on to since; the command refuses it when that scan has ended. One chooser at a time, so one static context. */
enum { SCOPE_CHOICE_DEFAULT, SCOPE_CHOICE_SET, SCOPE_CHOICE_INHERIT, SCOPE_CHOICE_RESET, SCOPE_CHOICE_MAX };

typedef struct {
    uint32_t field;
    void (*open_default)(void*);
    dsd_app_scan_row_view view;
    int count;
    int actions[SCOPE_CHOICE_MAX];
    char text[SCOPE_CHOICE_MAX][96];
    const char* items[SCOPE_CHOICE_MAX];
    /* The tone policy the this-channel list prompt is open for. */
    int tone_mode;
    /* What the row ran when the chooser opened, which its prompts open on whatever the scan has moved on to since: its
       own options (has_row 0 for none) and the settings in force then. */
    int has_row;
    dsd_scan_option_values row;
    double squelch_level;
    int squelch_mode;
    int squelch_margin_db;
    int width_hz;
    /* On audio input with a rigctl peer (issue #621), the width is the passband the peer is asked for: peer_passband,
       and peer_width_hz what the row ran of it (-B standing in for an unset NFM width; 0 off a peer session). */
    int peer_passband;
    int peer_width_hz;
    int gain_db;
    int tone_filter;
    dsd_tone_set tone_set;
} scope_chooser_ctx;

static scope_chooser_ctx g_scope;

static const char* const k_scope_tone_choices[] = {"Off", "Allow list...", "Block list..."};

/* The row options the captured row ran when the chooser opened (its own values, its session edit included). */
static const dsd_scan_option_values*
scope_row_options(void) {
    return g_scope.has_row ? &g_scope.row : NULL;
}

static void
scope_submit(int action, const dsd_app_scan_row_edit_payload* values) {
    dsd_app_scan_row_edit_payload p;
    if (dsd_app_scan_row_view_payload(&g_scope.view, g_scope.field, action, &p) != 0) {
        return;
    }
    if (values) {
        p.squelch_db = values->squelch_db;
        p.squelch_mode = values->squelch_mode;
        p.squelch_margin_db = values->squelch_margin_db;
        p.width_hz = values->width_hz;
        p.tone_mode = values->tone_mode;
        p.gain_db = values->gain_db;
        DSD_SNPRINTF(p.tone_list, sizeof p.tone_list, "%s", values->tone_list);
    }
    (void)dsd_app_command_scan_row_edit(&p);
}

/* This channel's squelch as typed: whole dB from -120 to 0 (0 or off = off), auto[+N], which the engine holds to an nfm
   or am row, or noise[+N], which it holds to an nfm row. Audio input takes no auto (issue #628). A refusal says why,
   never what was typed. */
static void
cb_scope_squelch(void* u, const char* text) {
    const UiCtx* c = ui_ctx_from_action(u);
    if (!text) {
        return;
    }
    /* The frame this answer arrives in (the menu's context), not the one the prompt opened in. */
    const int audio = dsd_squelch_input_kind(c ? c->opts : NULL) == DSD_SQUELCH_INPUT_AUDIO;
    dsd_app_scan_row_edit_payload values = {0};
    dsd_squelch_setting setting;
    char why[96];
    int db = 0;
    if (dsd_parse_int_strict(text, 10, DSD_SCAN_ROW_SQUELCH_DB_MIN, 0, &db) == 0) {
        values.squelch_db = db;
    } else if (dsd_squelch_setting_parse(text, &setting, why, sizeof why) == 0
               && (dsd_squelch_setting_is_dynamic(&setting) || dsd_squelch_setting_is_off(&setting))
               && !(audio && setting.mode == DSD_SQUELCH_MODE_AUTO)) {
        values.squelch_mode = setting.mode;
        values.squelch_margin_db = dsd_squelch_setting_is_dynamic(&setting) ? setting.margin_db : 0;
    } else {
        ui_statusf("%s", audio ? "Squelch on this channel: whole dB from -120 to 0, off or noise[+N]"
                               : "Squelch on this channel: whole dB from -120 to 0, off, auto[+N] or noise[+N]");
        return;
    }
    scope_submit(DSD_SCAN_ROW_EDIT_SET, &values);
}

static void
cb_scope_width(void* u, int ok, int hz) {
    UNUSED(u);
    if (ok) {
        dsd_app_scan_row_edit_payload values = {0};
        values.width_hz = hz;
        scope_submit(DSD_SCAN_ROW_EDIT_SET, &values);
    }
}

static void
cb_scope_gain(void* u, int ok, int db) {
    UNUSED(u);
    if (ok) {
        dsd_app_scan_row_edit_payload values = {0};
        values.gain_db = db;
        scope_submit(DSD_SCAN_ROW_EDIT_SET, &values);
    }
}

static void
cb_scope_tone_list(void* u, const char* text) {
    UNUSED(u);
    if (text) {
        dsd_app_scan_row_edit_payload values = {0};
        values.tone_mode = g_scope.tone_mode;
        DSD_SNPRINTF(values.tone_list, sizeof values.tone_list, "%s", text);
        scope_submit(DSD_SCAN_ROW_EDIT_SET, &values);
    }
}

static void
chooser_done_scope_tone(void* u, int sel) {
    if (sel == DSD_TONE_FILTER_OFF) {
        /* Off keeps the list the row ran, as the configured policy's off does: allow or block takes it up again. */
        dsd_app_scan_row_edit_payload values = {0};
        values.tone_mode = DSD_TONE_FILTER_OFF;
        (void)dsd_tone_set_format(&g_scope.tone_set, values.tone_list, sizeof values.tone_list);
        scope_submit(DSD_SCAN_ROW_EDIT_SET, &values);
        return;
    }
    if (sel != DSD_TONE_FILTER_ALLOW && sel != DSD_TONE_FILTER_BLOCK) {
        return;
    }
    g_scope.tone_mode = sel;
    /* The list the row ran when the chooser opened, its own or the configured one it followed. */
    char list[DSD_APP_TONE_FILTER_LIST_SIZE] = {0};
    (void)dsd_tone_set_format(&g_scope.tone_set, list, sizeof list);
    ui_prompt_open_string_async(sel == DSD_TONE_FILTER_ALLOW ? "Allow on this channel (/ between, e.g. 67.0/D023N)"
                                                             : "Block on this channel (/ between, e.g. 67.0/D023N)",
                                list, sizeof list, cb_scope_tone_list, u);
}

static void
scope_open_squelch(void* u, const dsd_scan_option_values* row) {
    /* What the row runs: its own squelch, or the default it follows. */
    char text[DSD_SQUELCH_TEXT_SIZE];
    if (row && (row->present & DSD_SCAN_OPT_SQUELCH)) {
        if (dsd_squelch_mode_is_dynamic(row->squelch_mode)) {
            DSD_SNPRINTF(text, sizeof text, "%s+%d", row->squelch_mode == DSD_SQUELCH_MODE_NOISE ? "noise" : "auto",
                         row->squelch_margin_db);
        } else {
            DSD_SNPRINTF(text, sizeof text, "%d", row->squelch_db);
        }
    } else if (dsd_squelch_mode_is_dynamic(g_scope.squelch_mode)) {
        /* An am row runs an inherited noise default as auto, and refuses noise of its own: offer what it runs. */
        const int am = dsd_scan_mode_analog_kind((dsd_scan_mode)g_scope.view.mode) == DSD_ANALOG_DEMOD_AM;
        const int noise = g_scope.squelch_mode == DSD_SQUELCH_MODE_NOISE && !am;
        DSD_SNPRINTF(text, sizeof text, "%s+%d", noise ? "noise" : "auto",
                     dsd_squelch_setting_auto(g_scope.squelch_margin_db).margin_db);
    } else if (dsd_squelch_is_off(g_scope.squelch_level)) {
        DSD_SNPRINTF(text, sizeof text, "%s", "off");
    } else {
        /* The nearest whole dB from -120 to -1, which the prompt takes back: never a truncation, which can read 0 (off)
           or fall below -120 for a level from the CLI. */
        int db = 0;
        (void)dsd_squelch_level_whole_db(g_scope.squelch_level, &db);
        DSD_SNPRINTF(text, sizeof text, "%d", db);
    }
    /* Audio input takes a level or noise (issue #628): an auto setting, or noise on an am row, does not run there, so
       the prompt offers what does run: off. */
    const UiCtx* c = ui_ctx_from_action(u);
    if (dsd_squelch_input_kind(c ? c->opts : NULL) == DSD_SQUELCH_INPUT_AUDIO) {
        if (strncmp(text, "auto", 4) == 0) {
            DSD_SNPRINTF(text, sizeof text, "%s", "off");
        }
        ui_prompt_open_string_async("Squelch on this channel (dB -120..0, off, noise[+N])", text, sizeof text,
                                    cb_scope_squelch, u);
        return;
    }
    ui_prompt_open_string_async("Squelch on this channel (dB -120..0, off, auto[+N], noise[+N])", text, sizeof text,
                                cb_scope_squelch, u);
}

/* The width rows' words (issues #524, #525, #621), by demodulator and session: the channel filter's bandwidth on a
   radio input, the passband a rigctl peer (-U) that demodulates audio input is asked for. The scope chooser and the
   prompts take their titles from here alone, so their wording cannot drift apart. Literals: the chooser and the prompts
   keep the pointer. The configured NFM passband's prompt names what an unset width asks for (-B, or the peer's own
   passband), so its title is WIDTH_NFM_PASSBAND_PROMPT_FMT filled in. */
typedef struct {
    const char* chooser;      /* the scope chooser */
    const char* this_channel; /* this channel's own width */
    const char* configured;   /* the configured width, the default every channel follows; NULL: the format below */
} width_titles;

#define WIDTH_NFM_PASSBAND_PROMPT_FMT "NFM passband Hz (8000..25000; 0 = %s)"

static const width_titles k_width_titles[2][2] = {
    /* NFM: on a radio input, on a rigctl peer */
    {{"NFM bandwidth", "NFM bandwidth Hz on this channel (8000..25000)",
      "NFM bandwidth Hz (8000..25000; 0 = default 16000)"},
     {"NFM passband", "NFM passband Hz on this channel (8000..25000)", NULL}},
    /* AM: on a radio input, on a rigctl peer */
    {{"AM bandwidth", "AM bandwidth Hz on this channel (5000..20000)",
      "AM bandwidth Hz (5000..20000; 0 = default 6000)"},
     {"AM passband", "AM passband Hz on this channel (5000..20000)", "AM passband Hz (5000..20000; 0 = default 6000)"}},
};

/* The words for analog @p kind (dsd_analog_demod) on a rigctl peer session (@p peer) or not. */
static const width_titles*
width_titles_of(int kind, int peer) {
    return &k_width_titles[kind == DSD_ANALOG_DEMOD_AM ? 1 : 0][peer ? 1 : 0];
}

static void
scope_open_width(void* u, const dsd_scan_option_values* row) {
    const int kind = dsd_scan_mode_analog_kind((dsd_scan_mode)g_scope.view.mode);
    /* What the row runs: its own width, the configured width it follows, on a rigctl peer the passband that stands in
       for an unset one (-B, issue #621), else the kind's default. */
    int hz = (row && (row->present & DSD_SCAN_OPT_BANDWIDTH)) ? row->channel_bw_hz : g_scope.width_hz;
    if (hz <= 0) {
        hz = g_scope.peer_width_hz;
    }
    if (hz <= 0) {
        hz = dsd_analog_width_default_hz(kind);
    }
    ui_prompt_open_int_async(width_titles_of(kind, g_scope.peer_passband)->this_channel, hz, cb_scope_width, u);
}

static void
scope_open_tone(void* u) {
    const int at = (g_scope.tone_filter >= DSD_TONE_FILTER_OFF && g_scope.tone_filter <= DSD_TONE_FILTER_BLOCK)
                       ? g_scope.tone_filter
                       : DSD_TONE_FILTER_OFF;
    ui_chooser_start_at("Tone filter on this channel", k_scope_tone_choices, 3, at, chooser_done_scope_tone, u);
}

/* This channel's own value: a prompt opened on what it runs now. */
static void
scope_open_set(void* u) {
    const dsd_scan_option_values* row = scope_row_options();
    switch (g_scope.field) {
        case DSD_SCAN_ROW_FIELD_SQUELCH: scope_open_squelch(u, row); return;
        case DSD_SCAN_ROW_FIELD_WIDTH: scope_open_width(u, row); return;
        case DSD_SCAN_ROW_FIELD_GAIN:
            ui_prompt_open_int_async("Gain on this channel (0=AGC, 0..49)", g_scope.gain_db, cb_scope_gain, u);
            return;
        case DSD_SCAN_ROW_FIELD_TONE: scope_open_tone(u); return;
        default: return;
    }
}

static void
chooser_done_scope(void* u, int sel) {
    if (sel < 0 || sel >= g_scope.count) {
        return;
    }
    switch (g_scope.actions[sel]) {
        case SCOPE_CHOICE_DEFAULT: g_scope.open_default(u); return;
        case SCOPE_CHOICE_SET: scope_open_set(u); return;
        case SCOPE_CHOICE_INHERIT: scope_submit(DSD_SCAN_ROW_EDIT_INHERIT, NULL); return;
        default: scope_submit(DSD_SCAN_ROW_EDIT_RESET, NULL); return;
    }
}

static char*
scope_add(int action) {
    const int i = g_scope.count++;
    g_scope.actions[i] = action;
    g_scope.items[i] = g_scope.text[i];
    return g_scope.text[i];
}

/* Open the scope chooser for @p field under the title @p title when the scan row on air takes a session edit of it
   (and, for a width, runs the demodulator @p kind is the width of; -1 for any field but the width); otherwise open
   @p open_default, the row's own prompt, at once. */
/* What the row on air runs now, captured with it (one snapshot pair, so they agree). */
static void
scope_capture(const dsd_opts* opts, const dsd_state* state) {
    const dsd_scan_option_values* row = dsd_scan_mode_row_options(state);
    g_scope.has_row = row != NULL;
    if (row) {
        g_scope.row = *row;
    }
    if (opts) {
        g_scope.squelch_level = opts->rtl_squelch_level;
        g_scope.squelch_mode = opts->rtl_squelch_mode;
        g_scope.squelch_margin_db = opts->rtl_squelch_margin_db;
        g_scope.width_hz = dsd_opts_analog_width_hz(opts);
        g_scope.gain_db = opts->rtl_gain_value;
        g_scope.tone_filter = opts->analog_tone_filter;
        g_scope.tone_set = opts->analog_tone_set;
    }
    /* On audio input with a rigctl peer (issue #621): the passband the row ran, of the width kind it runs. A pair whose
       options run the other demodulator gives none, so an AM passband never opens an NFM width prompt. */
    dsd_app_analog_width_view width;
    (void)dsd_app_analog_width_view_get(opts, state, NULL, &width);
    g_scope.peer_passband = width.peer_passband;
    g_scope.peer_width_hz =
        (width.peer_passband && width.kind == dsd_scan_mode_analog_kind((dsd_scan_mode)g_scope.view.mode))
            ? width.width_hz
            : 0;
}

static void
scope_or_default(void* v, uint32_t field, int kind, const char* title, void (*open_default)(void*)) {
    const UiCtx* c = ui_ctx_from_action(v);
    if (!c) {
        return;
    }
    const dsd_opts* opts = c->opts;
    const dsd_state* state = c->state;
    dsd_app_scan_row_view view;
    (void)dsd_app_scan_row_view_get(opts, state, &view);
    if (!dsd_app_scan_row_view_offers(&view, field)
        || (kind >= 0 && dsd_scan_mode_analog_kind((dsd_scan_mode)view.mode) != kind)) {
        open_default(v);
        return;
    }
    DSD_MEMSET(&g_scope, 0, sizeof g_scope);
    g_scope.field = field;
    g_scope.open_default = open_default;
    g_scope.view = view;
    scope_capture(opts, state);
    DSD_SNPRINTF(scope_add(SCOPE_CHOICE_DEFAULT), sizeof g_scope.text[0], "%s", "All channels (default)...");
    DSD_SNPRINTF(scope_add(SCOPE_CHOICE_SET), sizeof g_scope.text[0], "This channel (%s)...", view.label);
    if (view.listed & field) {
        DSD_SNPRINTF(scope_add(SCOPE_CHOICE_INHERIT), sizeof g_scope.text[0], "%s", "This channel: use the default");
    }
    if (view.edited & field) {
        DSD_SNPRINTF(scope_add(SCOPE_CHOICE_RESET), sizeof g_scope.text[0], "%s",
                     "This channel: back to the list value");
    }
    ui_chooser_start_at(title, g_scope.items, g_scope.count, 0, chooser_done_scope, v);
}

// ---- Squelch: the configured default, or this channel's (issue #628: radio and audio input) ----

static void
act_set_squelch_default(void* v) {
    UiCtx* c = (UiCtx*)v;
    /* The configured default, as the squelch grammar reads it back: "off" for a squelch that is off rather than
     * pwr_to_dB()'s -120 floor, so accepting what is shown never turns a disabled squelch into a real threshold, and
     * "auto+10" or "noise+10" for a dynamic squelch (issue #518 follow-up). The command edits the configured default: a
     * scan row overriding the squelch (issue #521) keeps its own, so offer the default rather than the row's value. */
    dsd_app_squelch_view view;
    char text[DSD_SQUELCH_TEXT_SIZE];
    (void)dsd_app_squelch_view_get(c->opts, c->state, &view);
    (void)dsd_app_squelch_view_configured_text(&view, text, sizeof text);
    /* Audio input has no channel power for the auto squelch to learn a floor from, so it takes a level or noise. */
    const char* title = dsd_squelch_input_kind(c->opts) == DSD_SQUELCH_INPUT_AUDIO
                            ? "Squelch (dB, off or noise[+N])"
                            : "Squelch (dB, off, auto[+N] or noise[+N])";
    ui_prompt_open_string_async(title, text, sizeof text, cb_rtl_sql_text, c);
}

void
act_set_squelch(void* v) {
    scope_or_default(v, DSD_SCAN_ROW_FIELD_SQUELCH, -1, "Squelch", act_set_squelch_default);
}

// ---- Channel widths (issues #524, #525): a radio input's channel filter, or the passband a rigctl peer that
// demodulates audio input is asked for (issue #621) ----

/* A channel width row of analog @p kind: on a radio input, where the width is the channel filter, and on audio input
   with a rigctl peer (-U) that demodulates it, where it is the passband the peer is asked for (issue #621). There:
   while the configured analog preset runs that kind, and under any other preset -- a digital one, or the other analog
   kind -- while an explicit width of the kind is configured, or, on a radio input, AM's default is one the DSP rate
   cannot filter (dsd_app_analog_width_offered(), from the running stream's rate; no rate bounds a peer's passband).
   The configured preset, as the status line's width field reads it (app_control's analog width view): a typed digital
   scan row on an analog session does not end it, and the width set under the row is the one its leave returns to.
   Outside the preset a switch to it is held to the width, and where a SoapySDR or Airspy device or an I/Q replay
   forces a DSP rate that cannot filter it, the refusal says to narrow the width: this row is where that happens, a
   switch between NFM and AM included. Neither row while files play (-r): no input is filtered. */
static bool
is_analog_width_editable(const void* v, int kind) {
    const UiCtx* c = (const UiCtx*)v;
    if (!c || !c->opts || dsd_app_input_plays_files(c->opts)) {
        return false;
    }
    dsd_frontend_metrics metrics;
    const dsd_frontend_metrics* running =
        dsd_app_frontend_get_metrics_for_snapshot(c->opts, c->state, &metrics, 0U) == 0 ? &metrics : NULL;
    dsd_app_analog_width_view view;
    if (dsd_app_analog_width_view_get(c->opts, c->state, running, &view) != 0) {
        return false;
    }
    return dsd_app_analog_width_offered(c->opts, c->state, &view, kind) != 0;
}

/* The NFM width row (issue #525). */
bool
is_nfm_width_editable(const void* v) {
    return is_analog_width_editable(v, DSD_ANALOG_DEMOD_FM);
}

/* The AM width row (issue #524). */
bool
is_am_width_editable(const void* v) {
    return is_analog_width_editable(v, DSD_ANALOG_DEMOD_AM);
}

/* Any value goes to the command as typed: it refuses what it cannot apply, with the reason, rather than the prompt
   rounding it to something the operator did not ask for. */
static void
cb_nfm_bw(void* u, int ok, int hz) {
    UNUSED(u);
    if (ok) {
        (void)dsd_app_command_set_i32(DSD_APP_CMD_NFM_BANDWIDTH_SET, (int32_t)hz);
    }
}

/* Any value goes to the command as typed, as for the NFM width. */
static void
cb_am_bw(void* u, int ok, int hz) {
    UNUSED(u);
    if (ok) {
        (void)dsd_app_command_set_i32(DSD_APP_CMD_AM_BANDWIDTH_SET, (int32_t)hz);
    }
}

/* The scope chooser's title for the width of @p kind: its passband on audio input with a rigctl peer (issue #621), from
   the frame's snapshot pair (@p v, the menu's context) the chooser captures, as its this-channel prompt reads it. */
static const char*
width_scope_title(void* v, int kind) {
    const UiCtx* c = ui_ctx_from_action(v);
    dsd_app_analog_width_view view;
    (void)dsd_app_analog_width_view_get(c ? c->opts : NULL, c ? c->state : NULL, NULL, &view);
    return width_titles_of(kind, view.peer_passband)->chooser;
}

static void
act_set_nfm_bw_default(void* v) {
    UiCtx* c = (UiCtx*)v;
    /* The command edits the configured width: an nfm scan row that sets its own (issue #526) keeps it, so offer the
       configured width rather than the row's. */
    const int configured_hz = dsd_scan_mode_configured_analog_width(c->opts, c->state, DSD_ANALOG_DEMOD_FM);
    dsd_app_analog_width_view view;
    (void)dsd_app_analog_width_view_get(c->opts, c->state, NULL, &view);
    const char* title = width_titles_of(DSD_ANALOG_DEMOD_FM, view.peer_passband)->configured;
    if (!title) {
        /* On a rigctl peer an unset width asks for -B, or leaves the peer its own passband (issue #621): the prompt
           names which. Static: the prompt keeps the title pointer, and one prompt is open at a time. */
        static char peer_title[sizeof WIDTH_NFM_PASSBAND_PROMPT_FMT + DSD_APP_ANALOG_WIDTH_TEXT_MAX];
        char unset[DSD_APP_ANALOG_WIDTH_TEXT_MAX];
        (void)dsd_app_analog_width_setting_text(&view, DSD_ANALOG_DEMOD_FM, 0, unset, sizeof unset);
        DSD_SNPRINTF(peer_title, sizeof peer_title, WIDTH_NFM_PASSBAND_PROMPT_FMT, unset);
        title = peer_title;
    }
    ui_prompt_open_int_async(title, configured_hz, cb_nfm_bw, c);
}

void
act_set_nfm_bw(void* v) {
    scope_or_default(v, DSD_SCAN_ROW_FIELD_WIDTH, DSD_ANALOG_DEMOD_FM, width_scope_title(v, DSD_ANALOG_DEMOD_FM),
                     act_set_nfm_bw_default);
}

static void
act_set_am_bw_default(void* v) {
    UiCtx* c = (UiCtx*)v;
    /* The command edits the configured width, as the NFM row's does. */
    const int configured_hz = dsd_scan_mode_configured_analog_width(c->opts, c->state, DSD_ANALOG_DEMOD_AM);
    dsd_app_analog_width_view view;
    (void)dsd_app_analog_width_view_get(c->opts, c->state, NULL, &view);
    ui_prompt_open_int_async(width_titles_of(DSD_ANALOG_DEMOD_AM, view.peer_passband)->configured, configured_hz,
                             cb_am_bw, c);
}

void
act_set_am_bw(void* v) {
    scope_or_default(v, DSD_SCAN_ROW_FIELD_WIDTH, DSD_ANALOG_DEMOD_AM, width_scope_title(v, DSD_ANALOG_DEMOD_AM),
                     act_set_am_bw_default);
}

// ---- Tone filter (issue #527): the live editor of the configured CTCSS/DCS receive policy ----

/* Picker rows: the three modes in dsd_tone_filter_mode order, so a mode's row index is the mode it sets, then off with
   the configured list removed, the one row that clears it (Off keeps it). */
static const char* const k_tone_filter_choices[] = {"Off", "Allow list...", "Block list...", "Off and clear list"};
#define TONE_FILTER_CHOICE_COUNT (sizeof k_tone_filter_choices / sizeof k_tone_filter_choices[0])

enum { TONE_FILTER_CHOICE_CLEAR = DSD_TONE_FILTER_BLOCK + 1 };

_Static_assert(TONE_FILTER_CHOICE_COUNT == (size_t)TONE_FILTER_CHOICE_CLEAR + 1U,
               "a mode's picker row index is the mode it sets, and the clearing row follows them");
/* The list policy the prompt is open for, from the picker row chosen just before it. */
static int g_tone_filter_prompt_mode = DSD_TONE_FILTER_ALLOW;

/* The configured policy the editor opens on (dsd_app_tone_filter_setting_get()): from the frame's snapshot pair, the
   pair its row's label (lbl_tone_filter()) reads, so a scan row's own policy, which runs over dsd_opts while the row is
   on air, is never offered as the one to edit. */
static void
tone_filter_configured(const UiCtx* c, dsd_app_tone_filter_setting* out) {
    (void)dsd_app_tone_filter_setting_get(c ? c->opts : NULL, c ? c->state : NULL, out);
}

/* The list as typed goes to the command, which checks it and refuses what it cannot apply with the reason. */
static void
cb_tone_filter_list(void* u, const char* text) {
    UNUSED(u);
    if (text) {
        (void)dsd_app_command_set_tone_filter(g_tone_filter_prompt_mode, text);
    }
}

static void
chooser_done_tone_filter(void* u, int sel) {
    if (sel < 0 || sel >= (int)TONE_FILTER_CHOICE_COUNT) {
        return;
    }
    if (sel == DSD_TONE_FILTER_OFF) {
        /* Off keeps the configured list, as --no-tone-filter and tone_filter = off keep theirs: the list the decoder
           holds when the edit runs, after anything queued before it, not this menu's snapshot of it. */
        (void)dsd_app_command_set_tone_filter_mode(DSD_TONE_FILTER_OFF);
        return;
    }
    if (sel == TONE_FILTER_CHOICE_CLEAR) {
        (void)dsd_app_command_set_tone_filter(DSD_TONE_FILTER_OFF, "");
        return;
    }
    dsd_app_tone_filter_setting setting;
    tone_filter_configured((const UiCtx*)u, &setting);
    g_tone_filter_prompt_mode = sel;
    ui_prompt_open_string_async(sel == DSD_TONE_FILTER_ALLOW ? "Allow tones/codes (/ between, e.g. 67.0/D023N)"
                                                             : "Block tones/codes (/ between, e.g. 67.0/D023N)",
                                setting.list, sizeof setting.list, cb_tone_filter_list, u);
}

static void
act_tone_filter_default(void* v) {
    dsd_app_tone_filter_setting setting;
    tone_filter_configured((const UiCtx*)v, &setting);
    const int at = (setting.mode >= 0 && setting.mode < TONE_FILTER_CHOICE_CLEAR) ? setting.mode : 0;
    ui_chooser_start_at("Tone filter", k_tone_filter_choices, (int)TONE_FILTER_CHOICE_COUNT, at,
                        chooser_done_tone_filter, v);
}

void
act_tone_filter(void* v) {
    scope_or_default(v, DSD_SCAN_ROW_FIELD_TONE, -1, "Tone filter", act_tone_filter_default);
}

void
act_window_freeze_toggle(void* v) {
    UNUSED(v);
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    int on = (cfg && cfg->window_freeze_is_set) ? cfg->window_freeze : 0;
    ui_env_override("DSD_NEO_WINDOW_FREEZE", on ? "0" : "1");
    (void)reparse_or_report();
}

void
act_auto_ppm_freeze(void* v) {
    UNUSED(v);
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    int on = (cfg && cfg->auto_ppm_freeze_enable) ? 1 : 0;
    ui_env_override("DSD_NEO_AUTO_PPM_FREEZE", on ? "0" : "1");
    (void)reparse_or_report();
}

void
act_tcp_waitall(void* v) {
    const UiCtx* c = ui_ctx_from_action(v);
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    int on = (cfg && cfg->tcp_waitall_enable) ? 1 : 0;
    ui_env_override("DSD_NEO_TCP_WAITALL", on ? "0" : "1");
    /* A restart re-reads the environment itself, so after a failed publication it would apply what was said not to be
       (and stop an I/Q capture for it). */
    if (reparse_or_report() != 0) {
        return;
    }
    if (c && c->opts && c->opts->audio_in_type == AUDIO_IN_RTL) {
        (void)dsd_app_command_action(DSD_APP_CMD_RTL_RESTART);
    }
}

void
act_rt_sched(void* v) {
    UNUSED(v);
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    int on = (cfg && cfg->rt_sched_enable) ? 1 : 0;
    ui_env_override("DSD_NEO_RT_SCHED", on ? "0" : "1");
    (void)reparse_or_report();
}

void
act_env_editor(void* v) {
    EnvEditCtx* ec = (EnvEditCtx*)calloc(1, sizeof(EnvEditCtx));
    if (!ec) {
        return;
    }
    ec->c = (UiCtx*)v;
    ui_prompt_open_string_owned("Enter DSD_NEO_* variable name", "DSD_NEO_", 128, cb_env_edit_name, ec,
                                env_edit_ctx_dispose);
}

// ---- Prompt wrappers for Advanced menu ----

/* The auto-PPM prompts open on the settings in force (the published runtime config, issue #1037), not on the raw
   variable: a value the runtime refused opens as the default it uses. */
void
act_auto_ppm_snr_prompt(void* v) {
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    ui_prompt_open_double_async("Auto-PPM SNR threshold (dB)", cfg ? cfg->auto_ppm_snr_db : 6.0, cb_auto_ppm_snr, v);
}

void
act_auto_ppm_pwr_prompt(void* v) {
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    ui_prompt_open_double_async("Auto-PPM min power (dB)", cfg ? cfg->auto_ppm_pwr_db : -80.0, cb_auto_ppm_pwr, v);
}

void
act_auto_ppm_zeroppm_prompt(void* v) {
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    ui_prompt_open_double_async("Auto-PPM zero-lock PPM", cfg ? cfg->auto_ppm_zerolock_ppm : 0.6, cb_auto_ppm_zeroppm,
                                v);
}

void
act_auto_ppm_zerohz_prompt(void* v) {
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    ui_prompt_open_int_async("Auto-PPM zero-lock Hz", cfg ? cfg->auto_ppm_zerolock_hz : 60, cb_auto_ppm_zerohz, v);
}

/* The rtl_tcp prompts open on the settings a stream opens with (the published runtime config, issue #1037): 1000 ms of
   prebuffer, a 4 MiB receive buffer and a 2000 ms receive timeout unless set. */
void
act_tcp_prebuf_prompt(void* v) {
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    ui_prompt_open_int_async("RTL-TCP prebuffer (ms)", cfg ? cfg->tcp_prebuf_ms : 1000, cb_tcp_prebuf, v);
}

void
act_tcp_rcvbuf_prompt(void* v) {
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    ui_prompt_open_int_async("RTL-TCP SO_RCVBUF (bytes; 0=default)", cfg ? cfg->tcp_rcvbuf_bytes : 4 * 1024 * 1024,
                             cb_tcp_rcvbuf, v);
}

void
act_tcp_rcvtimeo_prompt(void* v) {
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    ui_prompt_open_int_async("RTL-TCP SO_RCVTIMEO (ms; 0=default)", cfg ? cfg->tcp_rcvtimeo_ms : 2000, cb_tcp_rcvtimeo,
                             v);
}

// ---- P25 follower numeric settings ----

static void
act_prompt_p25_num(void* v, const char* env_name, const char* title, double defv) {
    UiCtx* c = (UiCtx*)v;
    P25NumCtx* pc = (P25NumCtx*)calloc(1, sizeof(P25NumCtx));
    if (!pc) {
        return;
    }
    pc->c = c;
    pc->name = env_name;
    ui_prompt_open_double_async(title, defv, cb_set_p25_num, pc);
}

/* The P25 timing prompts open on the settings in force, as the decoder reads them (issue #1037): VC grace is 0.75 s
   and the Phase 1 error hold is off unless set. The CC hunt grace and grant timeout have no row: the P25 state machine
   copies them only when it initialises, which a running session has no dependable point for. */
void
act_set_p25_vc_grace(void* v) {
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    act_prompt_p25_num(v, "DSD_NEO_P25_VC_GRACE", "P25: VC grace seconds", cfg ? cfg->p25_vc_grace_s : 0.75);
}

void
act_set_p25_p1_err_pct(void* v) {
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    act_prompt_p25_num(v, "DSD_NEO_P25P1_ERR_HOLD_PCT", "P25p1: Error-hold percent",
                       (cfg && cfg->p25p1_err_hold_pct_is_set) ? cfg->p25p1_err_hold_pct : 0.0);
}

void
act_set_p25_p1_err_sec(void* v) {
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    act_prompt_p25_num(v, "DSD_NEO_P25P1_ERR_HOLD_S", "P25p1: Error-hold seconds",
                       (cfg && cfg->p25p1_err_hold_s_is_set) ? cfg->p25p1_err_hold_s : 0.0);
}

// ---- IO actions ----

void
io_toggle_mute_enc(void* vctx) {
    UNUSED(vctx);
    (void)dsd_app_command_action(DSD_APP_CMD_ALL_MUTES_TOGGLE);
}

void
io_toggle_call_alert(void* vctx) {
    UNUSED(vctx);
    (void)dsd_app_command_action(DSD_APP_CMD_CALL_ALERT_TOGGLE);
}

typedef struct {
    const char* label;
    uint8_t events;
} CallAlertChoice;

static const CallAlertChoice k_call_alert_choices[] = {
    {"Off", 0},
    {"Start", DSD_CALL_ALERT_EVENT_VOICE_START},
    {"End", DSD_CALL_ALERT_EVENT_VOICE_END},
    {"Data", DSD_CALL_ALERT_EVENT_DATA},
    {"Start + End", DSD_CALL_ALERT_EVENT_VOICE_START | DSD_CALL_ALERT_EVENT_VOICE_END},
    {"Start + Data", DSD_CALL_ALERT_EVENT_VOICE_START | DSD_CALL_ALERT_EVENT_DATA},
    {"End + Data", DSD_CALL_ALERT_EVENT_VOICE_END | DSD_CALL_ALERT_EVENT_DATA},
    {"All", DSD_CALL_ALERT_EVENT_ALL},
};

static const char* const k_call_alert_choice_labels[] = {"Off",         "Start",        "End",        "Data",
                                                         "Start + End", "Start + Data", "End + Data", "All"};

static void
chooser_done_call_alert_events(void* u, int sel) {
    UNUSED(u);
    if (sel < 0 || sel >= (int)(sizeof k_call_alert_choices / sizeof k_call_alert_choices[0])) {
        return;
    }

    uint8_t events = k_call_alert_choices[sel].events;
    (void)dsd_app_command_set_u8(DSD_APP_CMD_CALL_ALERT_EVENTS_SET, events);
    ui_statusf("Call alert events: %s", k_call_alert_choices[sel].label);
}

void
io_select_call_alert_events(void* vctx) {
    UNUSED(vctx);
    ui_chooser_start("Call Alert Events", k_call_alert_choice_labels,
                     (int)(sizeof k_call_alert_choice_labels / sizeof k_call_alert_choice_labels[0]),
                     chooser_done_call_alert_events, NULL);
}

void
io_toggle_cc_candidates(void* vctx) {
    UNUSED(vctx);
    (void)dsd_app_command_action(DSD_APP_CMD_P25_CC_CAND_TOGGLE);
}

// cppcheck-suppress-begin constParameterPointer
void
io_enable_per_call_wav(void* vctx) {
    UNUSED(vctx);
    (void)dsd_app_command_action(DSD_APP_CMD_WAV_TOGGLE);
    ui_statusf("Per-call WAV toggle requested");
}

// cppcheck-suppress-end constParameterPointer

void
io_save_symbol_capture(void* vctx) {
    UiCtx* c = (UiCtx*)vctx;
    ui_prompt_open_string_async("Enter Symbol Capture Filename", NULL, 1024, cb_io_save_symbol_capture, c);
}

void
io_replay_last_symbol_bin(void* vctx) {
    UNUSED(vctx);
    (void)dsd_app_command_action(DSD_APP_CMD_REPLAY_LAST);
    ui_statusf("Replay last requested");
}

void
io_stop_symbol_playback(void* vctx) {
    UNUSED(vctx);
    (void)dsd_app_command_action(DSD_APP_CMD_STOP_PLAYBACK);
    ui_statusf("Stop playback requested");
}

void
io_stop_symbol_saving(void* vctx) {
    UNUSED(vctx);
    (void)dsd_app_command_action(DSD_APP_CMD_SYMCAP_STOP);
    ui_statusf("Stop symbol capture requested");
}

static void
free_pulse_choice_lists(const char** labels, const char** names, char** bufs, unsigned char* too_long, int n) {
    for (int i = 0; i < n; i++) {
        free((void*)names[i]);
        free(bufs[i]);
    }
    free((void*)labels);
    free((void*)names);
    free((void*)bufs);
    free(too_long);
}

static void
io_set_pulse_device_common(void* vctx, int is_input, const char* chooser_title, const char* empty_msg,
                           void (*on_done)(void*, int)) {
    enum { kMaxPulseDevices = 16 };

    UiCtx* c = (UiCtx*)vctx;
    dsd_audio_device devices[kMaxPulseDevices];
    const int listed = is_input ? dsd_audio_enumerate_devices(devices, NULL, kMaxPulseDevices)
                                : dsd_audio_enumerate_devices(NULL, devices, kMaxPulseDevices);
    if (listed < 0) {
        ui_statusf("Failed to get audio device list");
        return;
    }

    int n = 0;
    const char** labels = (const char**)calloc(kMaxPulseDevices, sizeof(char*));
    const char** names = (const char**)calloc(kMaxPulseDevices, sizeof(char*));
    char** bufs = (char**)calloc(kMaxPulseDevices, sizeof(char*));
    unsigned char* too_long = (unsigned char*)calloc(kMaxPulseDevices, sizeof(unsigned char));
    if (!labels || !names || !bufs || !too_long) {
        free_pulse_choice_lists(labels, names, bufs, too_long, 0);
        ui_statusf("Out of memory");
        return;
    }

    for (int i = 0; i < kMaxPulseDevices; i++) {
        const dsd_audio_device* dev = &devices[i];
        if (!dev->initialized) {
            break;
        }
        bufs[n] = (char*)calloc(768, sizeof(char));
        if (!bufs[n]) {
            continue;
        }
        int desc_len = (int)strnlen(dev->description, 255);
        if (dev->name_too_long) {
            /* No name to open it by (the backend's is longer than any input or output takes): listed, never picked. */
            DSD_SNPRINTF(bufs[n], 768, "[%d] %.*s (name too long to open)", dev->index, desc_len, dev->description);
            labels[n] = bufs[n];
            names[n] = NULL;
            too_long[n] = 1U;
            n++;
            continue;
        }
        int name_len = (int)strnlen(dev->name, DSD_AUDIO_DEVICE_NAME_MAX);
        DSD_SNPRINTF(bufs[n], 768, "[%d] %.*s - %.*s", dev->index, name_len, dev->name, desc_len, dev->description);
        labels[n] = bufs[n];
        names[n] = dsd_strdup(dev->name);
        n++;
    }

    if (n == 0) {
        free_pulse_choice_lists(labels, names, bufs, too_long, 0);
        ui_statusf("%s", empty_msg);
        return;
    }

    PulseSelCtx* pctx = (PulseSelCtx*)calloc(1, sizeof(PulseSelCtx));
    if (!pctx) {
        free_pulse_choice_lists(labels, names, bufs, too_long, n);
        ui_statusf("Out of memory");
        return;
    }
    pctx->c = c;
    pctx->labels = labels;
    pctx->names = names;
    pctx->bufs = bufs;
    pctx->too_long = too_long;
    pctx->n = n;
    ui_chooser_start_owned(chooser_title, labels, n, 0, on_done, pctx, pulse_sel_ctx_dispose);
}

void
io_set_pulse_out(void* vctx) {
    io_set_pulse_device_common(vctx, 0, "Select Pulse Output", "No Pulse outputs found", chooser_done_pulse_out);
}

void
io_set_pulse_in(void* vctx) {
    io_set_pulse_device_common(vctx, 1, "Select Pulse Input", "No Pulse inputs found", chooser_done_pulse_in);
}

void
io_set_udp_out(void* vctx) {
    UiCtx* c = (UiCtx*)vctx;
    UdpOutCtx* u = (UdpOutCtx*)calloc(1, sizeof(UdpOutCtx));
    if (!u) {
        return;
    }
    u->c = c;
    const char* src = c->opts->udp_hostname[0] ? c->opts->udp_hostname : "127.0.0.1";
    DSD_SNPRINTF(u->host, sizeof u->host, "%.*s", (int)sizeof(u->host) - 1, src);
    ui_prompt_open_string_async("UDP blaster host", u->host, sizeof u->host, cb_udp_out_host, u);
}

void
io_tcp_direct_link(void* vctx) {
    UiCtx* c = (UiCtx*)vctx;
    TcpLinkCtx* u = (TcpLinkCtx*)calloc(1, sizeof(TcpLinkCtx));
    if (!u) {
        return;
    }
    u->c = c;
    const char* defh = c->opts->tcp_hostname[0] ? c->opts->tcp_hostname : "localhost";
    DSD_SNPRINTF(u->host, sizeof u->host, "%.*s", (int)sizeof(u->host) - 1, defh);
    ui_prompt_open_string_async("Enter TCP Direct Link Hostname", u->host, sizeof u->host, cb_tcp_host, u);
}

void
io_set_gain_dig(void* vctx) {
    UiCtx* c = (UiCtx*)vctx;
    ui_prompt_open_double_async("Digital output gain (0 = auto, 0.001..50)", c->opts->audio_gain, cb_gain_dig, c);
}

void
io_set_gain_ana(void* vctx) {
    UiCtx* c = (UiCtx*)vctx;
    ui_prompt_open_double_async("Analog output gain (0 = auto, 1..100)", c->opts->audio_gainA, cb_gain_ana, c);
}

void
io_toggle_monitor(void* vctx) {
    UNUSED(vctx);
    (void)dsd_app_command_action(DSD_APP_CMD_INPUT_MONITOR_TOGGLE);
}

void
io_toggle_cosine(void* vctx) {
    UNUSED(vctx);
    (void)dsd_app_command_action(DSD_APP_CMD_COSINE_FILTER_TOGGLE);
}

void
io_set_input_volume(void* vctx) {
    UiCtx* c = (UiCtx*)vctx;
    int m = c->opts->input_volume_multiplier;
    if (m < 1) {
        m = 1;
    }
    if (m > 16) {
        m = 16;
    }
    ui_prompt_open_int_async("Input Volume Multiplier (1..16)", m, cb_input_vol, c);
}

void
io_rigctl_config(void* vctx) {
    UiCtx* c = (UiCtx*)vctx;
    RigCtx* u = (RigCtx*)calloc(1, sizeof(RigCtx));
    if (!u) {
        return;
    }
    u->c = c;
    const char* defh = c->opts->rigctlhostname[0] ? c->opts->rigctlhostname : "localhost";
    DSD_SNPRINTF(u->host, sizeof u->host, "%.*s", (int)sizeof(u->host) - 1, defh);
    ui_prompt_open_string_async("Enter RIGCTL Hostname", u->host, sizeof u->host, cb_rig_host, u);
}

// ---- Inversion actions ----

void
inv_x2(void* v) {
    UNUSED(v);
    (void)dsd_app_command_action(DSD_APP_CMD_INV_X2_TOGGLE);
}

void
inv_dmr(void* v) {
    UNUSED(v);
    (void)dsd_app_command_action(DSD_APP_CMD_INV_DMR_TOGGLE);
}

void
inv_dpmr(void* v) {
    UNUSED(v);
    (void)dsd_app_command_action(DSD_APP_CMD_INV_DPMR_TOGGLE);
}

void
inv_m17(void* v) {
    UNUSED(v);
    (void)dsd_app_command_action(DSD_APP_CMD_INV_M17_TOGGLE);
}

// ---- Switch input/output actions ----

void
switch_to_pulse(void* vctx) {
    UNUSED(vctx);
    (void)dsd_app_command_action(DSD_APP_CMD_INPUT_SET_PULSE);
    ui_statusf("Pulse input requested");
}

void
switch_to_wav(void* vctx) {
    UiCtx* c = (UiCtx*)vctx;
    ui_prompt_open_string_async("Enter WAV/PCM filename", NULL, 1024, cb_switch_to_wav, c);
}

void
switch_to_symbol(void* vctx) {
    UiCtx* c = (UiCtx*)vctx;
    ui_prompt_open_string_async("Enter symbol .bin/.raw/.sym filename", NULL, 1024, cb_switch_to_symbol, c);
}

void
switch_to_udp(void* vctx) {
    UiCtx* c = (UiCtx*)vctx;
    UdpInCtx* u = (UdpInCtx*)calloc(1, sizeof(UdpInCtx));
    if (!u) {
        return;
    }
    u->c = c;
    const char* defa = c->opts->udp_in_bindaddr[0] ? c->opts->udp_in_bindaddr : "127.0.0.1";
    DSD_SNPRINTF(u->addr, sizeof u->addr, "%.*s", (int)sizeof(u->addr) - 1, defa);
    ui_prompt_open_string_async("Enter UDP bind address", u->addr, sizeof u->addr, cb_udp_in_addr, u);
}

void
switch_out_pulse(void* vctx) {
    UiCtx* c = (UiCtx*)vctx;
    const char* idx = c->opts->pa_output_idx[0] ? c->opts->pa_output_idx : "";
    (void)dsd_app_command_set_string(DSD_APP_CMD_PULSE_OUT_SET, idx);
}

void
switch_out_toggle_mute(void* vctx) {
    UNUSED(vctx);
    (void)dsd_app_command_action(DSD_APP_CMD_TOGGLE_MUTE);
    ui_statusf("Output mute toggle requested");
}

// ---- Key entry actions ----

void
key_basic(void* v) {
    UiCtx* c = (UiCtx*)v;
    ui_prompt_open_int_async("Basic Privacy Key Number (DEC)", 0, cb_key_basic, c);
}

void
key_hytera(void* v) {
    UiCtx* c = (UiCtx*)v;
    HyCtx* hc = (HyCtx*)calloc(1, sizeof(HyCtx));
    if (!hc) {
        return;
    }
    hc->c = c;
    hc->step = 0;
    ui_prompt_open_string_async("Hytera Privacy Key 1 (HEX)", NULL, 128, cb_hytera_step, hc);
}

void
key_scrambler(void* v) {
    UiCtx* c = (UiCtx*)v;
    ui_prompt_open_int_async("NXDN/dPMR Scrambler Key (DEC)", 0, cb_key_scrambler, c);
}

void
key_force_bp(void* v) {
    UNUSED(v);
    (void)dsd_app_command_action(DSD_APP_CMD_FORCE_PRIV_TOGGLE);
}

void
key_rc4des(void* v) {
    UiCtx* c = (UiCtx*)v;
    ui_prompt_open_string_async("RC4/DES Key (HEX)", NULL, 128, cb_key_rc4des, c);
}

void
key_aes(void* v) {
    UiCtx* c = (UiCtx*)v;
    AesCtx* ac = (AesCtx*)calloc(1, sizeof(AesCtx));
    if (!ac) {
        return;
    }
    ac->c = c;
    ac->step = 0;
    ui_prompt_open_string_async("AES Segment 1 (HEX) or 0", NULL, 128, cb_aes_step, ac);
}

// ---- LRRP actions ----

void
lr_home(void* v) {
    UNUSED(v);
    (void)dsd_app_command_action(DSD_APP_CMD_LRRP_SET_HOME);
    ui_statusf("LRRP set home requested");
}

void
lr_dsdp(void* v) {
    UNUSED(v);
    (void)dsd_app_command_action(DSD_APP_CMD_LRRP_SET_DSDP);
    ui_statusf("LRRP set DSDPlus requested");
}

void
lr_custom(void* v) {
    UiCtx* c = (UiCtx*)v;
    ui_prompt_open_string_async("Enter LRRP output filename", NULL, 1024, cb_lr_custom, c);
}

void
lr_off(void* v) {
    UNUSED(v);
    (void)dsd_app_command_action(DSD_APP_CMD_LRRP_DISABLE);
    ui_statusf("LRRP disable requested");
}

// ---- M17 actions ----

void
act_m17_user_data(void* v) {
    UiCtx* c = (UiCtx*)v;
    const char* pre = (c && c->state && c->state->m17dat[0]) ? c->state->m17dat : "";
    M17Ctx* mc = (M17Ctx*)calloc(1, sizeof(M17Ctx));
    if (!mc) {
        return;
    }
    mc->c = c;
    ui_prompt_open_string_async("Enter M17 User Data (CAN,DST,SRC)", pre, 128, cb_m17_user_data, mc);
}

// ---- UI display toggle actions ----

void
act_toggle_ui_p25_metrics(void* v) {
    UNUSED(v);
    (void)dsd_app_command_action(DSD_APP_CMD_UI_SHOW_P25_METRICS_TOGGLE);
}

void
act_toggle_ui_p25_affil(void* v) {
    UNUSED(v);
    (void)dsd_app_command_action(DSD_APP_CMD_UI_SHOW_P25_AFFIL_TOGGLE);
}

void
act_toggle_ui_p25_ga(void* v) {
    UNUSED(v);
    (void)dsd_app_command_action(DSD_APP_CMD_P25_GA_TOGGLE);
}

void
act_toggle_ui_p25_neighbors(void* v) {
    UNUSED(v);
    (void)dsd_app_command_action(DSD_APP_CMD_UI_SHOW_P25_NEIGHBORS_TOGGLE);
}

void
act_toggle_ui_p25_iden(void* v) {
    UNUSED(v);
    (void)dsd_app_command_action(DSD_APP_CMD_UI_SHOW_P25_IDEN_TOGGLE);
}

void
act_toggle_ui_p25_ccc(void* v) {
    UNUSED(v);
    (void)dsd_app_command_action(DSD_APP_CMD_UI_SHOW_P25_CCC_TOGGLE);
}

void
act_toggle_ui_channels(void* v) {
    UNUSED(v);
    (void)dsd_app_command_action(DSD_APP_CMD_UI_SHOW_CHANNELS_TOGGLE);
}

void
act_toggle_ui_unit_activity(void* v) {
    UNUSED(v);
    (void)dsd_app_command_action(DSD_APP_CMD_UI_SHOW_UNIT_ACTIVITY_TOGGLE);
}

void
act_toggle_ui_compact(void* v) {
    UNUSED(v);
    (void)dsd_app_command_action(DSD_APP_CMD_TOGGLE_COMPACT);
}

void
act_toggle_ui_mouse_wheel(void* v) {
    UNUSED(v);
    (void)dsd_app_command_action(DSD_APP_CMD_MOUSE_WHEEL_TOGGLE);
}

void
act_toggle_ui_p25_callsign(void* v) {
    UNUSED(v);
    (void)dsd_app_command_action(DSD_APP_CMD_UI_SHOW_P25_CALLSIGN_TOGGLE);
}

// ---- Frequency prompt ----

/* Kept by pointer while the prompt is open. The capacity leaves room past the parser's limit, so a paste cut at the
   capacity is still too long and refused rather than read as a shorter valid value. */
static const char k_freq_prompt_title[] = "Frequency in MHz, e.g. 146.52 (or add Hz, k, M, G)";
#define UI_FREQ_PROMPT_CAP ((size_t)DSD_FREQ_ENTRY_MAX_LEN + 2U)

void
ui_open_freq_prompt(UiCtx* c, const char* prefill) {
    ui_prompt_open_string_async(k_freq_prompt_title, prefill, UI_FREQ_PROMPT_CAP, cb_rtl_freq_text, c);
}

/* Room for `serial=` and the longest serial, so a paste past it is cut to text the parser refuses, never another
   serial it accepts. */
#define UI_RTL_DEVICE_PROMPT_CAP (DSD_RTL_SERIAL_MAX + 9U)

void
ui_open_rtl_device_prompt(UiCtx* c, const char* prefill) {
    ui_prompt_open_string_async("Device (index or serial)", prefill, UI_RTL_DEVICE_PROMPT_CAP, cb_rtl_dev_text, c);
}

void
act_set_freq(void* v) {
    ui_open_freq_prompt((UiCtx*)v, NULL);
}

/* Kept by pointer while help is open. */
static const char k_freq_key_needs_rigctl[] =
    "Nothing to tune: this input needs a connected rigctl peer (key 9, or Input > Rigctl).";
static const char k_freq_key_files[] = "MBE file playback cannot retune: a file plays what it recorded.";
static const char k_freq_key_replay[] = "An I/Q replay cannot retune: it plays the tuning it recorded.";

/* '=' decides on the frame's published options, as the row's predicate does. Where the row would be hidden the reason
   opens, rather than a prompt whose answer the command then refuses. */
void
act_freq_key(void* v) {
    UiCtx* c = (UiCtx*)v;
    const dsd_opts* opts = c ? c->opts : NULL;
    if (freq_entry_offered(opts)) {
        ui_open_freq_prompt(c, NULL);
        return;
    }
    const char* why = k_freq_key_needs_rigctl;
    if (dsd_app_input_plays_files(opts)) {
        why = k_freq_key_files;
    } else if (opts && dsd_opts_input_is_iq_replay(opts)) {
        why = k_freq_key_replay;
    } else if (opts && dsd_opts_input_is_fixed_stream(opts)) {
        why = dsd_opts_fixed_stream_words(opts)->cannot_retune; /* static, so kept by pointer too */
    }
    ui_help_open(why);
}

// ---- RTL-SDR actions ----

#ifdef USE_RADIO

static void
submit_airspy_setting(void* key, const char* value) {
    if (!value) {
        return;
    }
    dsd_app_airspy_setting_payload p = {0};
    DSD_SNPRINTF(p.key, sizeof p.key, "%s", (const char*)key);
    DSD_SNPRINTF(p.value, sizeof p.value, "%s", value);
    (void)dsd_app_command_submit(DSD_APP_CMD_AIRSPY_SET, &p, sizeof p);
}

bool
is_airspy_input(const void* v) {
    const UiCtx* c = (const UiCtx*)v;
    return c && c->opts && !dsd_app_input_plays_files(c->opts)
           && dsd_opts_audio_in_dev_is_airspy_spec(c->opts->audio_in_dev);
}

bool
is_non_airspy_input(const void* v) {
    return !is_airspy_input(v);
}

/* The tuner rows (gain, PPM, tuner autogain, bias tee, device index, auto-PPM and rtl_tcp tuning): never an Airspy's,
   which has rows of its own, nor those of a radio input DSD-neo cannot tune (dsd_opts_radio_can_tune()), an I/Q replay
   or an I/Q stream, whose program or capture set them (issue #743). An audio input keeps them: they set up the RTL-SDR
   a switch opens. */
bool
tuner_rows_offered(const void* v) {
    const UiCtx* c = (const UiCtx*)v;
    if (is_airspy_input(v)) {
        return false;
    }
    return !c || !c->opts || !dsd_opts_input_is_radio(c->opts) || dsd_opts_radio_can_tune(c->opts);
}

/* Device...: a tuner row (tuner_rows_offered()), but not on a running rtl_tcp input, whose server chose its dongle:
   every answer there is refused (svc_rtl_set_device()). Its gain and PPM rows stay. */
bool
rtl_device_row_offered(const void* v) {
    const UiCtx* c = (const UiCtx*)v;
    if (c && c->opts && c->opts->audio_in_type == AUDIO_IN_RTL
        && dsd_opts_audio_in_dev_is_rtltcp_spec(c->opts->audio_in_dev)) {
        return false;
    }
    return tuner_rows_offered(v);
}

// NcMenuItem action callbacks require a mutable context signature.
// cppcheck-suppress-begin constParameterPointer
void
ui_airspy_set_serial(void* v) {
    const UiCtx* c = (const UiCtx*)v;
    char current[40];
    DSD_SNPRINTF(current, sizeof current, "%s", c->opts->airspy.serial);
    ui_prompt_open_string_async("Serial (16 hex digits; empty selects first device)", current, 39,
                                submit_airspy_setting, (void*)"airspy_serial");
}

void
ui_airspy_set_sample_rate(void* v) {
    const UiCtx* c = (const UiCtx*)v;
    char current[40];
    DSD_SNPRINTF(current, sizeof current, "%u", c->opts->airspy.sample_rate);
    ui_prompt_open_string_async("Sample rate in samples/s (auto selects automatically)", current, 39,
                                submit_airspy_setting, (void*)"airspy_sample_rate");
}

void
ui_airspy_set_gain_mode(void* v) {
    const UiCtx* c = (const UiCtx*)v;
    char current[40];
    const char* modes[] = {"sensitivity", "linearity", "manual"};
    int mode = c->opts->airspy.gain_mode;
    DSD_SNPRINTF(current, sizeof current, "%s", modes[mode >= 0 && mode <= 2 ? mode : 0]);
    ui_prompt_open_string_async("Gain mode: sensitivity, linearity, manual", current, 39, submit_airspy_setting,
                                (void*)"airspy_gain_mode");
}

void
ui_airspy_set_sensitivity_gain(void* v) {
    const UiCtx* c = (const UiCtx*)v;
    char current[40];
    DSD_SNPRINTF(current, sizeof current, "%d", c->opts->airspy.sensitivity_gain);
    ui_prompt_open_string_async("Sensitivity index (0..21)", current, 39, submit_airspy_setting,
                                (void*)"airspy_sensitivity_gain");
}

void
ui_airspy_set_linearity_gain(void* v) {
    const UiCtx* c = (const UiCtx*)v;
    char current[40];
    DSD_SNPRINTF(current, sizeof current, "%d", c->opts->airspy.linearity_gain);
    ui_prompt_open_string_async("Linearity index (0..21)", current, 39, submit_airspy_setting,
                                (void*)"airspy_linearity_gain");
}

void
ui_airspy_set_lna_gain(void* v) {
    const UiCtx* c = (const UiCtx*)v;
    char current[40];
    DSD_SNPRINTF(current, sizeof current, "%d", c->opts->airspy.lna_gain);
    ui_prompt_open_string_async("LNA index (0..15)", current, 39, submit_airspy_setting, (void*)"airspy_lna_gain");
}

void
ui_airspy_set_mixer_gain(void* v) {
    const UiCtx* c = (const UiCtx*)v;
    char current[40];
    DSD_SNPRINTF(current, sizeof current, "%d", c->opts->airspy.mixer_gain);
    ui_prompt_open_string_async("Mixer index (0..15)", current, 39, submit_airspy_setting, (void*)"airspy_mixer_gain");
}

void
ui_airspy_set_vga_gain(void* v) {
    const UiCtx* c = (const UiCtx*)v;
    char current[40];
    DSD_SNPRINTF(current, sizeof current, "%d", c->opts->airspy.vga_gain);
    ui_prompt_open_string_async("VGA index (0..15)", current, 39, submit_airspy_setting, (void*)"airspy_vga_gain");
}

void
ui_airspy_set_lna_agc(void* v) {
    const UiCtx* c = (const UiCtx*)v;
    char current[40];
    DSD_SNPRINTF(current, sizeof current, "%d", c->opts->airspy.lna_agc);
    ui_prompt_open_string_async("LNA AGC (0 off, 1 on)", current, 39, submit_airspy_setting, (void*)"airspy_lna_agc");
}

void
ui_airspy_set_mixer_agc(void* v) {
    const UiCtx* c = (const UiCtx*)v;
    char current[40];
    DSD_SNPRINTF(current, sizeof current, "%d", c->opts->airspy.mixer_agc);
    ui_prompt_open_string_async("Mixer AGC (0 off, 1 on)", current, 39, submit_airspy_setting,
                                (void*)"airspy_mixer_agc");
}

void
ui_airspy_set_bias_tee(void* v) {
    const UiCtx* c = (const UiCtx*)v;
    char current[40];
    DSD_SNPRINTF(current, sizeof current, "%d", c->opts->airspy.bias_tee);
    ui_prompt_open_string_async("Bias tee (0 off, 1 on)", current, 39, submit_airspy_setting, (void*)"airspy_bias_tee");
}

// cppcheck-suppress-end constParameterPointer

void
rtl_restart(void* v) {
    UNUSED(v);
    (void)dsd_app_command_action(DSD_APP_CMD_RTL_RESTART);
}

/* The prompt opens on the device the spec the next RTL-SDR open reads names (dsd_app_rtl_device_prefill(), the rule
   the change itself writes by): its index, or its serial in the explicit serial=<sn> form, so a serial of digits
   submitted again stays a serial; never the device the options last opened, so Enter confirms what would open. */
void
rtl_set_dev(void* v) {
    UiCtx* c = (UiCtx*)v;
    char current[DSD_RTL_SERIAL_MAX + 16];
    (void)dsd_app_rtl_device_prefill(c->opts, current, sizeof current);
    ui_open_rtl_device_prompt(c, current);
}

static void
rtl_set_gain_default(void* v) {
    UiCtx* c = (UiCtx*)v;
    /* The prompt edits the configured gain the row shows first, not a trunk-scan target's own (issue #518 follow-up). */
    dsd_app_rtl_gain_view view;
    const int start = dsd_app_rtl_gain_view_get(c->opts, c->state, &view) == 0 ? view.configured_gain : 0;
    ui_prompt_open_int_async("Gain (0=AGC, 0..49)", start, cb_rtl_gain, c);
}

void
rtl_set_gain(void* v) {
    scope_or_default(v, DSD_SCAN_ROW_FIELD_GAIN, -1, "Gain", rtl_set_gain_default);
}

void
rtl_set_ppm(void* v) {
    UiCtx* c = (UiCtx*)v;
    dsd_frontend_metrics metrics;
    (void)dsd_app_frontend_get_metrics_for_snapshot(c->opts, c->state, &metrics, 0U);
    ui_prompt_open_int_async("PPM error (-200..200)", metrics.requested_ppm, cb_rtl_ppm, c);
}

void
rtl_set_bw(void* v) {
    UiCtx* c = (UiCtx*)v;
    /* The prompt keeps the title pointer while it is open, so the text lives in static storage. */
    static char title[96];
    char list[64];
    (void)dsd_analog_rtl_dsp_bw_list(DSD_ANALOG_RTL_DSP_BW_MAX_KHZ, list, sizeof list);
    DSD_SNPRINTF(title, sizeof title, "DSP Bandwidth kHz (%s)", list);
    ui_prompt_open_int_async(title, c->opts->rtl_dsp_bw_khz, cb_rtl_bw, c);
}

void
rtl_set_vol(void* v) {
    UiCtx* c = (UiCtx*)v;
    ui_prompt_open_int_async("Monitor gain multiplier (0..3)", c->opts->rtl_volume_multiplier, cb_rtl_vol, c);
}

void
rtl_toggle_bias(void* v) {
    UiCtx* c = (UiCtx*)v;
    int32_t on = c->opts->rtl_bias_tee ? 0 : 1;
    (void)dsd_app_command_set_i32(DSD_APP_CMD_RTL_SET_BIAS_TEE, on);
}

void
rtl_toggle_rtltcp_autotune(void* v) {
    UiCtx* c = (UiCtx*)v;
    int32_t on = c->opts->rtltcp_autotune ? 0 : 1;
    (void)dsd_app_command_set_i32(DSD_APP_CMD_RTLTCP_SET_AUTOTUNE, on);
}

void
rtl_toggle_auto_ppm(void* v) {
    UiCtx* c = (UiCtx*)v;
    int32_t on = c->opts->rtl_auto_ppm ? 0 : 1;
    (void)dsd_app_command_set_i32(DSD_APP_CMD_RTL_SET_AUTO_PPM, on);
}

void
rtl_toggle_tuner_autogain(void* v) {
    const UiCtx* c = ui_ctx_from_action(v);
    if (c && c->state && c->state->rtl_ctx) {
        dsd_app_dsp_payload p = {.op = DSD_APP_DSP_OP_TUNER_AUTOGAIN_TOGGLE};
        (void)dsd_app_command_dsp_op(&p);
    } else {
        const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
        int on = (cfg && cfg->tuner_autogain_enable) ? 1 : 0;
        ui_env_override("DSD_NEO_TUNER_AUTOGAIN", on ? "0" : "1");
        (void)reparse_or_report();
    }
}

void
switch_to_airspy(void* v) {
    UNUSED(v);
    (void)dsd_app_command_action(DSD_APP_CMD_AIRSPY_ENABLE_INPUT);
}

void
switch_to_rtl(void* vctx) {
    UNUSED(vctx);
    (void)dsd_app_command_action(DSD_APP_CMD_RTL_ENABLE_INPUT);
}

// ---- DSP actions ----

void
act_toggle_cq(void* v) {
    UNUSED(v);
    dsd_app_dsp_payload p = {.op = DSD_APP_DSP_OP_TOGGLE_CQ};
    (void)dsd_app_command_dsp_op(&p);
}

void
act_toggle_iqbal(void* v) {
    UNUSED(v);
    dsd_app_dsp_payload p = {.op = DSD_APP_DSP_OP_TOGGLE_IQBAL};
    (void)dsd_app_command_dsp_op(&p);
}

void
act_toggle_iq_dc(void* v) {
    UNUSED(v);
    dsd_app_dsp_payload p = {.op = DSD_APP_DSP_OP_IQ_DC_TOGGLE};
    (void)dsd_app_command_dsp_op(&p);
}

void
act_toggle_dsp_panel(void* v) {
    UNUSED(v);
    (void)dsd_app_command_action(DSD_APP_CMD_UI_SHOW_DSP_PANEL_TOGGLE);
}

#endif /* USE_RADIO */

// ---- Rows the signal-chain menu added: every hotkey-only command gets a row ----

#define DSD_SIMPLE_ACTION(name, cmd)                                                                                   \
    void name(void* v) {                                                                                               \
        UNUSED(v);                                                                                                     \
        (void)dsd_app_command_action(cmd);                                                                             \
    }

DSD_SIMPLE_ACTION(act_mod_cycle, DSD_APP_CMD_MOD_TOGGLE)
DSD_SIMPLE_ACTION(act_mod_p2_toggle, DSD_APP_CMD_MOD_P2_TOGGLE)
DSD_SIMPLE_ACTION(act_lpf_toggle, DSD_APP_CMD_LPF_TOGGLE)
DSD_SIMPLE_ACTION(act_hpf_toggle, DSD_APP_CMD_HPF_TOGGLE)
DSD_SIMPLE_ACTION(act_pbf_toggle, DSD_APP_CMD_PBF_TOGGLE)
DSD_SIMPLE_ACTION(act_hpf_d_toggle, DSD_APP_CMD_HPF_D_TOGGLE)
DSD_SIMPLE_ACTION(act_slot1_toggle, DSD_APP_CMD_SLOT1_TOGGLE)
DSD_SIMPLE_ACTION(act_slot2_toggle, DSD_APP_CMD_SLOT2_TOGGLE)
DSD_SIMPLE_ACTION(act_dmr_reset, DSD_APP_CMD_DMR_RESET)
DSD_SIMPLE_ACTION(act_provoice_esk, DSD_APP_CMD_PROVOICE_ESK_TOGGLE)
DSD_SIMPLE_ACTION(act_provoice_mode, DSD_APP_CMD_PROVOICE_MODE_TOGGLE)
DSD_SIMPLE_ACTION(act_return_cc, DSD_APP_CMD_RETURN_CC)
DSD_SIMPLE_ACTION(act_channel_cycle, DSD_APP_CMD_CHANNEL_CYCLE)
DSD_SIMPLE_ACTION(act_channel_prev, DSD_APP_CMD_CHANNEL_CYCLE_PREV)
DSD_SIMPLE_ACTION(act_scan_hold_toggle, DSD_APP_CMD_SCAN_HOLD_TOGGLE)
DSD_SIMPLE_ACTION(act_scan_avoid, DSD_APP_CMD_SCAN_AVOID)
DSD_SIMPLE_ACTION(act_scan_avoid_clear, DSD_APP_CMD_SCAN_AVOID_CLEAR)
DSD_SIMPLE_ACTION(act_force_rc4, DSD_APP_CMD_FORCE_RC4_TOGGLE)
DSD_SIMPLE_ACTION(act_history_cycle, DSD_APP_CMD_HISTORY_CYCLE)
DSD_SIMPLE_ACTION(act_eh_toggle_slot, DSD_APP_CMD_EH_TOGGLE_SLOT)
DSD_SIMPLE_ACTION(act_eh_prev, DSD_APP_CMD_EH_PREV)
DSD_SIMPLE_ACTION(act_eh_next, DSD_APP_CMD_EH_NEXT)
DSD_SIMPLE_ACTION(act_sim_nocar, DSD_APP_CMD_SIM_NOCAR)
DSD_SIMPLE_ACTION(act_vis_const, DSD_APP_CMD_CONST_TOGGLE)
DSD_SIMPLE_ACTION(act_vis_const_norm, DSD_APP_CMD_CONST_NORM_TOGGLE)
DSD_SIMPLE_ACTION(act_vis_eye, DSD_APP_CMD_EYE_TOGGLE)
DSD_SIMPLE_ACTION(act_vis_eye_unicode, DSD_APP_CMD_EYE_UNICODE_TOGGLE)
DSD_SIMPLE_ACTION(act_vis_eye_color, DSD_APP_CMD_EYE_COLOR_TOGGLE)
DSD_SIMPLE_ACTION(act_vis_fsk, DSD_APP_CMD_FSK_HIST_TOGGLE)
DSD_SIMPLE_ACTION(act_vis_spectrum, DSD_APP_CMD_SPECTRUM_TOGGLE)

#undef DSD_SIMPLE_ACTION

void
// cppcheck-suppress constParameterPointer -- NcMenuItem.on_select requires a void* callback.
act_tg_lockout_persist(void* v) {
    const UiCtx* ctx = (const UiCtx*)v;
    if (ctx && ctx->opts) {
        (void)dsd_app_command_set_i32(DSD_APP_CMD_TG_LOCKOUT_PERSIST_SET, !ctx->opts->persist_tg_lockouts);
    }
}

void
act_tg_session_avoid_clear(void* v) {
    const UiCtx* c = ui_ctx_from_action(v);
    const dsd_state* snapshot = c ? c->state : NULL;
    if (snapshot) {
        uint64_t context = 0;
        dsd_tg_policy_table_version(snapshot, &context, NULL);
        (void)dsd_app_command_submit(DSD_APP_CMD_TG_SESSION_AVOID_CLEAR, &context, sizeof context);
    }
}

/* The avoided-channel chooser's context (issue #672): the list built from the frame's pair, with every label and
   identity, so a pick answered frames later submits the identity it showed, never an index into newer state. */
typedef struct {
    dsd_app_scan_avoid_list list;
    const char** items;
    char title[48];
} ScanAvoidPickCtx;

static void
scan_avoid_pick_ctx_dispose(void* user) {
    ScanAvoidPickCtx* ctx = (ScanAvoidPickCtx*)user;
    if (!ctx) {
        return;
    }
    dsd_app_scan_avoid_list_free(&ctx->list);
    free((void*)ctx->items);
    free(ctx);
}

/* The context the chooser hands its callback; the callback only reads it, the chooser's dispose frees it. */
static const ScanAvoidPickCtx*
scan_avoid_pick_ctx_of(void* user) {
    return (ScanAvoidPickCtx*)user;
}

/* Enter puts the entry back and the chooser closes (D5); the decoder's toast says what happened, including a list the
   scan changed under it. */
static void
chooser_done_scan_avoid(void* user, int selected) {
    const ScanAvoidPickCtx* ctx = scan_avoid_pick_ctx_of(user);
    if (!ctx || selected < 0 || (size_t)selected >= ctx->list.count) {
        return;
    }
    (void)dsd_app_command_scan_avoid_remove(&ctx->list.entries[selected].identity);
}

static ScanAvoidPickCtx*
scan_avoid_pick_ctx_create(dsd_app_scan_avoid_list* list) {
    ScanAvoidPickCtx* ctx = (ScanAvoidPickCtx*)calloc(1, sizeof *ctx);
    const char** items = (const char**)calloc(list->count, sizeof *items);
    if (!ctx || !items) {
        free(ctx);
        free((void*)items);
        return NULL;
    }
    for (size_t i = 0; i < list->count; i++) {
        items[i] = list->entries[i].label;
    }
    ctx->list = *list;
    DSD_MEMSET(list, 0, sizeof *list);
    ctx->items = items;
    DSD_SNPRINTF(ctx->title, sizeof ctx->title, "Avoided channels (%zu)", ctx->list.count);
    return ctx;
}

/* Avoided channels...: the avoided -Y rows or trunk-scan targets from the frame's pair (issue #672). */
void
act_scan_avoid_list(void* v) {
    const UiCtx* c = ui_ctx_from_action(v);
    if (!c || !c->opts || !c->state) {
        return;
    }
    dsd_app_scan_avoid_list list;
    if (dsd_app_scan_avoid_list_build(c->opts, c->state, &list) != 0) {
        dsd_app_scan_avoid_list_free(&list);
        ui_statusf("Out of memory");
        return;
    }
    /* The chooser counts its rows in an int; like the trunk-scan target loader's "Too many" refusal, a list past that
       says so rather than showing part of it. */
    if (list.count > (size_t)INT_MAX) {
        dsd_app_scan_avoid_list_free(&list);
        ui_statusf("Too many avoided channels to list; Clear avoids still works");
        return;
    }
    if (!list.summary.available) {
        ui_statusf("Avoided channel list not ready; try again");
        return;
    }
    if (list.count == 0) {
        ui_statusf("No avoided channels");
        return;
    }
    ScanAvoidPickCtx* ctx = scan_avoid_pick_ctx_create(&list);
    if (!ctx) {
        dsd_app_scan_avoid_list_free(&list);
        ui_statusf("Out of memory");
        return;
    }
    ui_chooser_start_owned(ctx->title, ctx->items, (int)ctx->list.count, 0, chooser_done_scan_avoid, ctx,
                           scan_avoid_pick_ctx_dispose);
}

/* Kept by pointer while help is open. */
static const char k_scan_lists_none[] =
    "Nothing to switch: scan lists need a trunk scan with two or more lists (one --trunk-scan or --trunk-scan-off per "
    "list).";

/* Scan lists... and the `#` key (issue #697): the lists of the trunk scan, running or paused, on the frame's pair. Where
   there are none to switch, one line of help says why, as `=` does where nothing can be tuned. */
void
act_scan_lists(void* v) {
    const UiCtx* c = ui_ctx_from_action(v);
    if (!c || !scan_list_modal_open(c->opts, c->state)) {
        ui_help_open(k_scan_lists_none);
    }
}

void
act_lockout_slot1(void* v) {
    UNUSED(v);
    (void)dsd_app_command_set_u8(DSD_APP_CMD_LOCKOUT_SLOT, 0U);
}

void
act_lockout_slot2(void* v) {
    UNUSED(v);
    (void)dsd_app_command_set_u8(DSD_APP_CMD_LOCKOUT_SLOT, 1U);
}

// ---- Decoder mode ----

/* Picker order: the catch-all first, then the P25 family, DMR, and the rest
   roughly by how often they are asked for, the digital modes before the analog
   monitor. The names come from the runtime so the picker and the label that
   reads the mode back cannot disagree. */
static const dsdneoUserDecodeMode k_decode_mode_choices[] = {
    DSDCFG_MODE_AUTO,
    DSDCFG_MODE_TDMA,
    DSDCFG_MODE_P25P1,
    DSDCFG_MODE_P25P2,
    DSDCFG_MODE_DMR,
    DSDCFG_MODE_DMR_MONO,
    DSDCFG_MODE_NXDN48,
    DSDCFG_MODE_NXDN96,
    DSDCFG_MODE_X2TDMA,
    DSDCFG_MODE_YSF,
    DSDCFG_MODE_DSTAR,
    DSDCFG_MODE_EDACS_PV,
    DSDCFG_MODE_DPMR,
    DSDCFG_MODE_M17,
    /* TETRA and AM need an I/Q radio input (TETRA a symbol capture too): see k_decode_mode_input_bound. */
    DSDCFG_MODE_TETRA,
    DSDCFG_MODE_ANALOG,
    DSDCFG_MODE_AM,
};
#define DECODE_MODE_CHOICE_COUNT (sizeof k_decode_mode_choices / sizeof k_decode_mode_choices[0])
/* Filled once: every entry is a pointer into the runtime's own static name table,
   so there is nothing to refresh between opens but the input-bound rows'. */
static const char* g_decode_mode_labels[DECODE_MODE_CHOICE_COUNT];
static int g_decode_mode_labels_ready;

/* The modes that run on some inputs only (dsd_decode_mode_runs_on_input(); AM since issue #524). On an input that cannot
   run one, its row stays, so no row moves, but it is shown disabled with the reason, and choosing it repeats the reason
   instead of sending a command the decoder would refuse. With no options snapshot yet the command decides. */
static const struct {
    dsdneoUserDecodeMode mode;
    const char* disabled_label;
} k_decode_mode_input_bound[] = {
    {DSDCFG_MODE_TETRA, "TETRA (needs an I/Q radio input)"},
    {DSDCFG_MODE_AM, "AM (needs an I/Q radio input)"},
};

#define DECODE_MODE_INPUT_BOUND_COUNT (sizeof k_decode_mode_input_bound / sizeof k_decode_mode_input_bound[0])
/* Whether the picker last opened on an input that cannot run each k_decode_mode_input_bound mode. */
static int g_decode_mode_input_bound_refused[DECODE_MODE_INPUT_BOUND_COUNT];

/* Whether @p mode is offered on the input the picker last opened on. */
static int
decode_mode_offered(dsdneoUserDecodeMode mode) {
    for (size_t i = 0; i < DECODE_MODE_INPUT_BOUND_COUNT; i++) {
        if (k_decode_mode_input_bound[i].mode == mode) {
            return !g_decode_mode_input_bound_refused[i];
        }
    }
    return 1;
}

static int
decode_mode_choice_index(dsdneoUserDecodeMode mode) {
    for (size_t i = 0; i < DECODE_MODE_CHOICE_COUNT; i++) {
        if (k_decode_mode_choices[i] == mode) {
            return (int)i;
        }
    }
    return 0;
}

static void
chooser_done_decode_mode(void* u, int sel) {
    UNUSED(u);
    if (sel < 0 || sel >= (int)DECODE_MODE_CHOICE_COUNT) {
        return;
    }
    if (!decode_mode_offered(k_decode_mode_choices[sel])) {
        ui_statusf("%s", dsd_decode_mode_needs_iq_text(k_decode_mode_choices[sel]));
        return;
    }
    /* The command toasts "Decoding <mode>" itself once it has applied. */
    (void)dsd_app_command_set_i32(DSD_APP_CMD_DECODE_MODE_SET, (int32_t)k_decode_mode_choices[sel]);
}

// cppcheck-suppress-begin constParameterPointer
void
act_decode_mode(void* v) {
    const UiCtx* c = (const UiCtx*)v;
    if (!g_decode_mode_labels_ready) {
        for (size_t i = 0; i < DECODE_MODE_CHOICE_COUNT; i++) {
            g_decode_mode_labels[i] = dsd_decode_mode_display_name(k_decode_mode_choices[i]);
        }
        g_decode_mode_labels_ready = 1;
    }
    /* Opened on the mode in effect, not on the first row. The first row is Auto,
       and Auto is the one choice the command layer never treats as a no-op: it
       re-enables every protocol and resets the modulation, so a stray second Enter
       would drag a settled QPSK session back to C4FM. */
    const dsd_opts* opts_snapshot = c ? c->opts : NULL;
    const dsd_state* snapshot = c ? c->state : NULL;
    const dsdneoUserDecodeMode now =
        opts_snapshot ? dsd_scan_mode_configured_preset(opts_snapshot, snapshot) : DSDCFG_MODE_AUTO;
    for (size_t i = 0; i < DECODE_MODE_INPUT_BOUND_COUNT; i++) {
        const dsdneoUserDecodeMode mode = k_decode_mode_input_bound[i].mode;
        g_decode_mode_input_bound_refused[i] = opts_snapshot && !dsd_decode_mode_runs_on_input(mode, opts_snapshot);
        g_decode_mode_labels[decode_mode_choice_index(mode)] = g_decode_mode_input_bound_refused[i]
                                                                   ? k_decode_mode_input_bound[i].disabled_label
                                                                   : dsd_decode_mode_display_name(mode);
    }
    ui_chooser_start_at("Decoder mode", g_decode_mode_labels, (int)DECODE_MODE_CHOICE_COUNT,
                        decode_mode_choice_index(now), chooser_done_decode_mode, NULL);
}

// cppcheck-suppress-end constParameterPointer

#ifdef USE_RADIO
// ---- RTL DSP values entered as a number rather than stepped ----

/* The DSP layer only offers a DELTA op for k, so an absolute value typed into the
   prompt has to be turned into one. The baseline is read here, in the callback,
   rather than snapshotted when the prompt opened: the prompt is modeless, and the
   queue handler applies the delta to whatever k is live by the time it runs, so a
   stale baseline (a stream restart or a config apply in between) lands on a k the
   operator never typed. */
static void
cb_iq_dc_k(void* u, int ok, int k) {
    const UiCtx* c = ui_ctx_from_action(u);
    if (!ok || !c) {
        return;
    }
    if (k < 6) {
        k = 6;
    }
    if (k > 15) {
        k = 15;
    }
    /* The frame this answer arrives in (the menu's context). */
    dsd_frontend_metrics metrics;
    (void)dsd_app_frontend_get_metrics_for_snapshot(c->opts, c->state, &metrics, 0U);
    const int delta = k - metrics.iq_dc_shift_k;
    if (delta == 0) {
        return;
    }
    dsd_app_dsp_payload p = {.op = DSD_APP_DSP_OP_IQ_DC_K_DELTA, .a = delta};
    (void)dsd_app_command_dsp_op(&p);
}

void
act_iq_dc_k_prompt(void* v) {
    const UiCtx* c = ui_ctx_from_action(v);
    if (!c) {
        return;
    }
    dsd_frontend_metrics metrics;
    (void)dsd_app_frontend_get_metrics_for_snapshot(c->opts, c->state, &metrics, 0U);
    ui_prompt_open_int_async("IQ DC shift k (6..15)", metrics.iq_dc_shift_k, cb_iq_dc_k, v);
}

/* 10, not 1: DSD_APP_DSP_OP_TED_GAIN_SET clamps there, so a lower bound of 1 in
   the prompt title accepted 1..9 and then silently applied 10. */
static void
cb_ted_gain(void* u, int ok, int milli) {
    UNUSED(u);
    if (!ok) {
        return;
    }
    if (milli < 10) {
        milli = 10;
    }
    if (milli > 500) {
        milli = 500;
    }
    dsd_app_dsp_payload p = {.op = DSD_APP_DSP_OP_TED_GAIN_SET, .a = milli};
    (void)dsd_app_command_dsp_op(&p);
}

void
act_ted_gain_prompt(void* v) {
    const UiCtx* c = ui_ctx_from_action(v);
    if (!c) {
        return;
    }
    dsd_frontend_metrics metrics;
    (void)dsd_app_frontend_get_metrics_for_snapshot(c->opts, c->state, &metrics, 0U);
    const int milli = (int)(metrics.ted_gain * 1000.0f + 0.5f);
    ui_prompt_open_int_async("CQPSK timing gain (x0.001, 10..500)", milli, cb_ted_gain, NULL);
}
#endif /* USE_RADIO */
