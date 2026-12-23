// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Dynamic label generators and visibility predicates for menu items.
 */

#include "menu_labels.h"
#include <dsd-neo/app_control/analog_width_view.h>
#include <dsd-neo/app_control/crc_policy_view.h>
#include <dsd-neo/app_control/frontend.h>
#include <dsd-neo/app_control/history.h>
#include <dsd-neo/app_control/input_view.h>
#include <dsd-neo/app_control/radio_source_view.h>
#include <dsd-neo/app_control/rtl_gain_view.h>
#include <dsd-neo/app_control/rx_tone_view.h>
#include <dsd-neo/app_control/scan_avoid_view.h>
#include <dsd-neo/app_control/scan_list_view.h>
#include <dsd-neo/app_control/scan_state_view.h>
#include <dsd-neo/app_control/squelch_view.h>
#include <dsd-neo/core/enc_lockout.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/power.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/talkgroup_policy.h>
#include <dsd-neo/dsp/analog_audio.h>
#include <dsd-neo/dsp/analog_rx.h>
#include <dsd-neo/runtime/analog_channel.h>
#include <dsd-neo/runtime/analog_tones.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/decode_mode.h>
#include <dsd-neo/runtime/fp_mode.h>
#include <dsd-neo/runtime/freq_parse.h>
#include <dsd-neo/runtime/number_text.h>
#include <dsd-neo/runtime/radioreference.h>
#include <dsd-neo/runtime/scan_mode.h>
#include <dsd-neo/runtime/squelch.h>
#include <dsd-neo/runtime/tuner_owner.h>
#include <stdint.h>
#include <string.h>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "dsd-neo/platform/sockets.h"
#include "dsd-neo/runtime/call_alert.h"
#include "menu_env.h"
#include "menu_internal.h"
#include "ui_key_status.h"
#include "ui_text.h"

/* A setting's number to @p precision places, without a negative zero (issue #669): `-t -0` and an environment value of
   -0.0 are accepted settings, and printf would show them as "-0.0". */
static const char*
lbl_num(char* buf, size_t size, double value, int precision) {
    (void)dsd_number_text(buf, size, value, 0, precision, 0);
    return buf;
}

/* The scan scope's configured settings in the frame's state snapshot, or NULL when no scope is live. */
static const dsd_scan_settings*
menu_configured_scan_settings(const UiCtx* c) {
    return dsd_scan_mode_configured_view(c ? c->state : NULL);
}

/* The group list file the session is configured with, from the frame's snapshot: while a -Y row's or trunk-scan
   target's own list is on air, the global file it shadows, which is the one the reload command re-reads (resolved again
   on the decoder thread) and an import replaces. "" when none. */
const char*
menu_configured_group_file(const void* ctx) {
    const UiCtx* c = (const UiCtx*)ctx;
    const dsd_scan_settings* configured = menu_configured_scan_settings(c);
    if (configured) {
        return configured->group_in_file;
    }
    return (c && c->opts) ? c->opts->group_in_file : "";
}

static const char*
onoff(int on) {
    return on ? "On" : "Off";
}

// ---- Visibility/predicate functions ----

/* `-r`: the run plays MBE files and reads no input. The options keep the input that was configured, so every row that
   describes the input in force asks this first. */
static bool
plays_mbe_files(const dsd_opts* opts) {
    return dsd_app_input_plays_files(opts) != 0;
}

bool
io_rtl_active(const void* ctx) {
    const UiCtx* c = (const UiCtx*)ctx;
    if (!c || !c->opts) {
        return false;
    }
    return (c->opts->audio_in_type == AUDIO_IN_RTL) && !plays_mbe_files(c->opts);
}

/* The squelch row: on a radio input, and on audio input, which takes a level or the noise squelch (issue #628);
   not while files play, which nothing squelches. */
bool
io_squelch_offered(const void* ctx) {
    const UiCtx* c = (const UiCtx*)ctx;
    return c && c->opts && !plays_mbe_files(c->opts) && dsd_squelch_input_kind(c->opts) != DSD_SQUELCH_INPUT_OTHER;
}

bool
trunk_enabled(const void* ctx) {
    const UiCtx* c = (const UiCtx*)ctx;
    if (!c || !c->opts || plays_mbe_files(c->opts)) {
        return false;
    }
    /* A conventional --trunk-scan target parks with trunk_enable off, but Next channel still
       has somewhere to go: the next target. A paused one has none until it resumes (issue #671). */
    return c->opts->trunk_enable == 1 || c->opts->scanner_mode == 1 || dsd_trunk_scan_owns_tuner(c->opts, c->state);
}

/* Hold and avoid act on a rotation: the -Y scan list or the --trunk-scan target list, while it runs. Plain
   -T follows one system and has nothing to hold or avoid at channel scope, and a paused scan refuses them (issue
   #671). */
bool
scan_rotation_active(const void* ctx) {
    const UiCtx* c = (const UiCtx*)ctx;
    dsd_app_scan_state_view view;
    if (!c || dsd_app_scan_state_view_get(c->opts, c->state, &view) != 0) {
        return false;
    }
    return view.running != 0;
}

/* The Avoids list and Clear rows (issue #672 D2/D3): offered while a rotation runs, and outside one while avoids are
   left to manage -- a stopped -Y list's rows, -T (whose control-channel hunts skip them) and a paused scan -- or while
   the copy is incomplete, so Clear stays reachable. */
bool
scan_avoids_manageable(const void* ctx) {
    const UiCtx* c = (const UiCtx*)ctx;
    dsd_app_scan_avoid_summary summary;
    if (!c || dsd_app_scan_avoid_summary_get(c->opts, c->state, &summary) != 0) {
        return false;
    }
    return summary.can_manage != 0;
}

/* Scan lists... (issue #697): only while a running trunk scan has two or more lists to switch. A paused scan refuses
   every switch, so the row goes with Avoid current channel; the `#` key still opens the lists then, where Enter says
   why. */
bool
scan_lists_offered(const void* ctx) {
    const UiCtx* c = (const UiCtx*)ctx;
    dsd_app_scan_list_view view;
    if (!c || dsd_app_scan_list_view_get(c->opts, c->state, &view) != 0) {
        return false;
    }
    return view.toggleable != 0;
}

/* The frequency entry tunes a radio input, or a connected rigctl peer from any input (issue #671); a running or paused
   scan pauses for it. An input with fixed tuning refuses every manual tune: an I/Q replay plays the tuning its capture
   recorded, and so do the files -r plays. A live peer, not rigctl configured: a dropped peer's tune would fail. Hidden elsewhere rather than opening
   a prompt whose answer is refused. */
bool
freq_entry_offered(const dsd_opts* opts) {
    if (!opts || plays_mbe_files(opts) || dsd_opts_input_has_fixed_tuning(opts)) {
        return false;
    }
    return dsd_opts_input_is_radio(opts) || dsd_opts_rigctl_live(opts);
}

bool
input_freq_offered(const void* ctx) {
    const UiCtx* c = (const UiCtx*)ctx;
    return c && freq_entry_offered(c->opts);
}

/* The rigctl connect row: not on an input with fixed tuning (an I/Q replay or stream), which refuses a connect, since
   a peer beside it would move a radio the session does not hear (issue #743 B12). */
bool
rigctl_connect_offered(const void* ctx) {
    const UiCtx* c = (const UiCtx*)ctx;
    return !c || !c->opts || !dsd_opts_input_has_fixed_tuning(c->opts);
}

/* The rigctl setmod bandwidth row: not on a fixed live stream (an I/Q stream), whose source sets the passband (issue
   #743). A replay keeps it: its start may have connected a peer, which still takes a passband. */
bool
rigctl_setmod_offered(const void* ctx) {
    const UiCtx* c = (const UiCtx*)ctx;
    return !c || !c->opts || !dsd_opts_input_is_fixed_stream(c->opts);
}

bool
provoice_active(const void* ctx) {
    const UiCtx* c = (const UiCtx*)ctx;
    return c && c->opts && c->opts->frame_provoice == 1;
}

/* The commands behind the constellation and eye sub-options refuse to do anything
   unless their parent view is up (DSD_APP_CMD_CONST_NORM_TOGGLE,
   DSD_APP_CMD_EYE_UNICODE_TOGGLE, DSD_APP_CMD_EYE_COLOR_TOGGLE all test it). Without
   these gates the rows are selectable and Enter is a silent no-op. */
bool
const_view_active(const void* ctx) {
    const UiCtx* c = (const UiCtx*)ctx;
    return c && c->opts && c->opts->frontend_display.constellation == 1;
}

bool
eye_view_active(const void* ctx) {
    const UiCtx* c = (const UiCtx*)ctx;
    return c && c->opts && c->opts->frontend_display.eye_view == 1;
}

bool
rr_feature_available(const void* ctx) {
    (void)ctx;
    return dsd_rr_available() != 0;
}

bool
rr_key_prompt_offered(const void* ctx) {
    (void)ctx;
    const char* key = dsd_rr_builtin_app_key();
    if (key == NULL) {
        return true;
    }
    return key[0] == '\0';
}

bool
rr_imports_available(const void* ctx) {
    /* Reports whether an imports directory RESOLVES - whether XDG_CONFIG_HOME /
       HOME (POSIX) or APPDATA (Windows) gave a config root - deliberately not
       whether any import exists. Predicates run on every menu render (up to
       15 FPS), and listing the directory plus reading a sidecar per entry at
       that rate is filesystem traffic for no benefit; the empty case is
       reported once, on activation, by rr_panel_open_library(). */
    (void)ctx;
    const char* dir = dsd_user_imports_dir();
    if (dir == NULL) {
        return false;
    }
    return dir[0] != '\0';
}

/* Reload group list (discussion #748): only while a group list file is configured. */
bool
group_list_reload_offered(const void* ctx) {
    return menu_configured_group_file(ctx)[0] != '\0';
}

/* The RadioReference rows sit inside the Channels & groups submenu, so each
   carries the feature gate itself rather than a parent row doing it. */
bool
rr_imports_available_and_feature(const void* ctx) {
    return rr_feature_available(ctx) && rr_imports_available(ctx);
}

bool
rr_key_prompt_offered_and_feature(const void* ctx) {
    return rr_feature_available(ctx) && rr_key_prompt_offered(ctx);
}

#ifdef USE_RADIO
static dsd_frontend_metrics
menu_frontend_metrics(const void* v) {
    /* The frame's pair, never a fresh acquisition mid-frame (issue #672, B9). */
    const UiCtx* c = (const UiCtx*)v;
    dsd_frontend_metrics metrics;
    (void)dsd_app_frontend_get_metrics_for_snapshot(c ? c->opts : NULL, c ? c->state : NULL, &metrics, 0U);
    return metrics;
}

static bool
rtl_fsk_symbol_output_active_for_ui(const void* v) {
    dsd_frontend_metrics metrics = menu_frontend_metrics(v);
    return metrics.output_kind == DSD_FRONTEND_RTL_OUTPUT_FSK_DISCRIMINATOR;
}

int
ui_current_mod(const void* v) {
    const UiCtx* c = (const UiCtx*)v;
    int mod = -1;

    // Honor an explicitly locked demod selection when present
    if (c && c->opts && c->opts->mod_cli_lock) {
        if (c->opts->mod_qpsk) {
            mod = 1;
        } else if (c->opts->mod_gfsk) {
            mod = 2;
        } else {
            mod = 0;
        }
    }

    // Prefer live state when available (any valid rf_mod)
    if (mod < 0 && c && c->state) {
        int rf = c->state->rf_mod;
        if (rf >= 0 && rf <= 2) {
            mod = rf;
        }
    }

    // Snap to the active DSP path: CQPSK toggle always means QPSK path
    dsd_frontend_metrics metrics = menu_frontend_metrics(v);
    if (metrics.cqpsk_enable) {
        mod = 1;
    }

    // Fallback: default to the 4-level FSK family (or GFSK when hinted)
    if (mod < 0) {
        mod = 0;
    }
    return mod;
}

bool
is_mod_qpsk(const void* v) {
    return ui_current_mod(v) == 1;
}

bool
is_not_qpsk(const void* v) {
    return !is_mod_qpsk(v);
}

bool
is_ted_allowed(const void* v) {
    return !rtl_fsk_symbol_output_active_for_ui(v) && is_mod_qpsk(v);
}
#endif

// ---- Decoder labels ----

const char*
lbl_decode_mode(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    /* The frame's published pair, whose extension-backed reads belong to this UI consumer thread. */
    const dsd_state* snapshot = c ? c->state : NULL;
    const dsd_opts* opts_snapshot = c ? c->opts : NULL;
    dsdneoUserDecodeMode mode =
        opts_snapshot ? dsd_scan_mode_configured_preset(opts_snapshot, snapshot) : DSDCFG_MODE_AUTO;
    /* "..." because the row opens a picker; without it the grammar promises a toggle. */
    const dsd_scan_mode active = dsd_scan_mode_active(snapshot);
    if (active != DSD_SCAN_MODE_INHERIT) {
        DSD_SNPRINTF(b, n, "Mode... [%s; scan %s]", dsd_decode_mode_display_name(mode), dsd_scan_mode_name(active));
    } else {
        DSD_SNPRINTF(b, n, "Mode... [%s]", dsd_decode_mode_display_name(mode));
    }
    return b;
}

typedef struct {
    int modulation;
    int qpsk;
    int p25p2_c4fm;
    int p25p2_profile_lock;
    int flag_modulation;
} menu_modulation_settings;

static menu_modulation_settings
menu_configured_modulation(const UiCtx* c) {
    const dsd_state* state = c ? c->state : NULL;
    const dsd_opts* opts = c ? c->opts : NULL;
    const dsd_scan_settings* configured = dsd_scan_mode_configured_view(state);
    if (configured) {
        const menu_modulation_settings result = {
            configured->state_rf_mod, configured->mod_qpsk, configured->mod_p25p2_c4fm,
            configured->mod_p25p2_profile_lock,
            dsd_modulation_from_flags(configured->mod_c4fm, configured->mod_qpsk, configured->mod_gfsk)};
        return result;
    }
    const menu_modulation_settings result = {state ? state->rf_mod : -1, opts ? opts->mod_qpsk : 0,
                                             opts ? opts->mod_p25p2_c4fm : 0, opts ? opts->mod_p25p2_profile_lock : 0,
                                             dsd_opts_modulation(opts)};
    return result;
}

const char*
lbl_modulation(const void* v, char* b, size_t n) {
    const menu_modulation_settings settings = menu_configured_modulation((const UiCtx*)v);
    const int mod =
        settings.modulation >= 0 && settings.modulation <= 2 ? settings.modulation : settings.flag_modulation;
    const char* name = (mod == 1) ? "QPSK" : ((mod == 2) ? "GFSK" : "C4FM");
    DSD_SNPRINTF(b, n, "Modulation [%s]", name);
    return b;
}

const char*
lbl_p25p2_mod_lock(const void* v, char* b, size_t n) {
    const menu_modulation_settings settings = menu_configured_modulation((const UiCtx*)v);
    const char* s = "Off";
    /* The toggle expresses its lock through rf_mod; the CLI's C4FM helper
     * additionally pins C4FM even when the saved live modulation differs. */
    if (settings.p25p2_profile_lock || settings.p25p2_c4fm) {
        int qpsk = settings.qpsk != 0;
        if (settings.modulation >= 0 && settings.modulation <= 2) {
            qpsk = settings.modulation == 1;
        }
        s = qpsk && !settings.p25p2_c4fm ? "QPSK" : "C4FM";
    }
    DSD_SNPRINTF(b, n, "P25 Phase 2 modulation lock [%s]", s);
    return b;
}

const char*
lbl_lpf(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    DSD_SNPRINTF(b, n, "Low-pass filter (960 Hz) [%s]", onoff(c && c->opts && c->opts->use_lpf));
    return b;
}

const char*
lbl_hpf(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    DSD_SNPRINTF(b, n, "High-pass filter (960 Hz) [%s]", onoff(c && c->opts && c->opts->use_hpf));
    return b;
}

const char*
lbl_pbf(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    DSD_SNPRINTF(b, n, "Voice band-pass [%s]", onoff(c && c->opts && c->opts->use_pbf));
    return b;
}

const char*
lbl_hpf_d(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    DSD_SNPRINTF(b, n, "Digital high-pass filter [%s]", onoff(c && c->opts && c->opts->use_hpf_d));
    return b;
}

const char*
lbl_crc_relax(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    /* The configured value the toggle edits; a scan row's own -F or --strict-crc says so when the toggle is pressed. */
    dsd_app_crc_policy policy;
    dsd_app_crc_policy_view(c ? c->opts : NULL, c ? c->state : NULL, &policy);
    DSD_SNPRINTF(b, n, "Relaxed CRC checks [%s]", onoff(policy.configured));
    return b;
}

const char*
lbl_dmr_le(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    DSD_SNPRINTF(b, n, "DMR late entry [%s]", onoff(c->opts->dmr_le));
    return b;
}

const char*
lbl_slot1(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    DSD_SNPRINTF(b, n, "Slot 1 audio [%s]", onoff(c && c->opts && c->opts->slot1_on));
    return b;
}

const char*
lbl_slot2(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    DSD_SNPRINTF(b, n, "Slot 2 audio [%s]", onoff(c && c->opts && c->opts->slot2_on));
    return b;
}

const char*
lbl_slotpref(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    const char* now = (c->opts->slot_preference == 0) ? "1" : (c->opts->slot_preference == 1) ? "2" : "Auto";
    DSD_SNPRINTF(b, n, "Slot preference... [%s]", now);
    return b;
}

const char*
lbl_provoice_esk(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    DSD_SNPRINTF(b, n, "ProVoice ESK mask [%s]", onoff(c && c->state && c->state->esk_mask != 0));
    return b;
}

const char*
lbl_provoice_mode(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    DSD_SNPRINTF(b, n, "ProVoice EA mode [%s]", onoff(c && c->state && c->state->ea_mode != 0));
    return b;
}

const char*
lbl_invert_all(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    DSD_SNPRINTF(b, n, "Invert signal [%s]", onoff(c->opts->inverted_dmr));
    return b;
}

const char*
lbl_inv_x2(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    DSD_SNPRINTF(b, n, "Invert X2-TDMA [%s]", onoff(c->opts->inverted_x2tdma));
    return b;
}

const char*
lbl_inv_dmr(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    DSD_SNPRINTF(b, n, "Invert DMR [%s]", onoff(c->opts->inverted_dmr));
    return b;
}

const char*
lbl_inv_dpmr(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    DSD_SNPRINTF(b, n, "Invert dPMR [%s]", onoff(c->opts->inverted_dpmr));
    return b;
}

const char*
lbl_inv_m17(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    DSD_SNPRINTF(b, n, "Invert M17 [%s]", onoff(c->opts->inverted_m17));
    return b;
}

const char*
lbl_m17_user_data(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    const char* s = (c && c->state && c->state->m17dat[0]) ? c->state->m17dat : "<unset>";
    int m = (int)n - 28;
    if (m < 0) {
        m = 0;
    }
    DSD_SNPRINTF(b, n, "M17 encoder user data... [%.*s]", m, s);
    return b;
}

// ---- Trunking labels ----

const char*
lbl_trunk(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    DSD_SNPRINTF(b, n, "Trunking [%s]", onoff(dsd_app_input_trunking(c->opts)));
    return b;
}

/* The y row (issue #671): under --trunk-scan, which y pauses and resumes and cannot stop, the trunk scan's state; else
   -Y's, paused included (a resume waiting on its row's tune is still paused). */
const char*
lbl_scan(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    dsd_app_scan_state_view view;
    if (!c || dsd_app_scan_state_view_get(c->opts, c->state, &view) != 0) {
        DSD_MEMSET(&view, 0, sizeof view);
    }
    if (view.kind == (uint8_t)DSD_APP_SCAN_KIND_TRUNK) {
        DSD_SNPRINTF(b, n, "Trunk scan [%s]", view.paused ? "Paused" : "Running");
    } else if (view.paused) {
        DSD_SNPRINTF(b, n, "Conventional scanning [Paused]");
    } else {
        DSD_SNPRINTF(b, n, "Conventional scanning [%s]", onoff(view.running));
    }
    return b;
}

/* The frequency the row would retune (issue #671): on a radio input the tuned one every frontend shows
   (dsd_opts_tuned_freq_hz(): a replay's capture centre), on audio input with a rigctl peer the one last sent to the
   peer, never the startup centre rtlsdr_center_freq holds before any tune; none while files play. */
const char*
lbl_input_freq(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    const dsd_opts* opts = c ? c->opts : NULL;
    uint32_t hz = dsd_opts_tuned_freq_hz(opts);
    if (opts && !dsd_opts_input_is_radio(opts)) {
        hz = dsd_opts_rigctl_live(opts) ? opts->rigctl_sent_freq_hz : 0U;
    }
    if (plays_mbe_files(opts)) {
        hz = 0U;
    }
    char mhz[16];
    if (hz == 0U || dsd_freq_hz_mhz_text(hz, mhz, sizeof mhz) < 0) {
        DSD_SNPRINTF(b, n, "Frequency... [-]");
        return b;
    }
    DSD_SNPRINTF(b, n, "Frequency... [%s MHz]", mhz);
    return b;
}

const char*
lbl_lcw(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    DSD_SNPRINTF(b, n, "LCW explicit retune [%s]", onoff(c->opts->p25_lcw_retune));
    return b;
}

const char*
lbl_allow(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    DSD_SNPRINTF(b, n, "Allow-list mode [%s]", onoff(c->opts->trunk_use_allow_list));
    return b;
}

const char*
lbl_tune_group(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    DSD_SNPRINTF(b, n, "Group calls [%s]", onoff(c->opts->trunk_tune_group_calls));
    return b;
}

const char*
lbl_tune_priv(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    DSD_SNPRINTF(b, n, "Private calls [%s]", onoff(c->opts->trunk_tune_private_calls));
    return b;
}

const char*
lbl_tune_data(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    const dsd_scan_settings* configured = menu_configured_scan_settings(c);
    const dsd_opts* opts = c ? c->opts : NULL;
    const int effective = opts && opts->trunk_tune_data_calls;
    const int enabled = configured ? configured->trunk_tune_data_calls != 0 : effective;
    if (configured && enabled != effective) {
        DSD_SNPRINTF(b, n, "Data calls [%s] (target: %s)", onoff(enabled), onoff(effective));
    } else {
        DSD_SNPRINTF(b, n, "Data calls [%s]", onoff(enabled));
    }
    return b;
}

const char*
lbl_tg_lockout_persist(const void* v, char* b, size_t n) {
    const UiCtx* ctx = (const UiCtx*)v;
    DSD_SNPRINTF(b, n, "Save user TG lockouts [%s]", onoff(ctx && ctx->opts && ctx->opts->persist_tg_lockouts));
    return b;
}

const char*
lbl_tg_session_avoid_clear(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    const size_t count = dsd_tg_policy_session_avoid_count(c ? c->state : NULL, 0, UINT32_MAX);
    DSD_SNPRINTF(b, n, "Clear temporary TG avoids - current list [%zu]", count);
    return b;
}

const char*
lbl_tg_hold(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    const uint32_t tg = (c && c->state) ? c->state->tg_hold : 0U;
    if (tg != 0U) {
        DSD_SNPRINTF(b, n, "Talkgroup hold... [%u]", (unsigned)tg);
    } else {
        DSD_SNPRINTF(b, n, "Talkgroup hold... [none]");
    }
    return b;
}

const char*
lbl_hangtime(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    const double s = (c && c->opts) ? (double)c->opts->trunk_hangtime : 0.0;
    char num[32];
    DSD_SNPRINTF(b, n, "Hangtime... [%s s]", lbl_num(num, sizeof num, s, 1));
    return b;
}

const char*
lbl_scan_voice_only(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    const dsd_scan_settings* configured = menu_configured_scan_settings(c);
    DSD_SNPRINTF(b, n, "Voice-only scan [%s]",
                 onoff(configured ? configured->scan_voice_only : c && c->opts && c->opts->scan_voice_only));
    return b;
}

const char*
lbl_scan_voice_qualify(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    const dsd_scan_settings* configured = menu_configured_scan_settings(c);
    const int ms = configured ? configured->scan_voice_qualify_ms : (c && c->opts) ? c->opts->scan_voice_qualify_ms : 0;
    DSD_SNPRINTF(b, n, "Voice qualify... [%d ms]", ms);
    return b;
}

const char*
lbl_scan_voice_hold(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    const dsd_scan_settings* configured = menu_configured_scan_settings(c);
    const int ms = configured ? configured->scan_voice_hold_ms : (c && c->opts) ? c->opts->scan_voice_hold_ms : 0;
    DSD_SNPRINTF(b, n, "Voice hold... [%d ms]", ms);
    return b;
}

/* Session-wide (#834): the live setting, never an entered row's configured view, which does not hold it. */
const char*
lbl_scan_skip_silent(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    DSD_SNPRINTF(b, n, "Silent channel skip [%s]", onoff(c && c->opts && c->opts->scan_skip_silent));
    return b;
}

const char*
lbl_rev_mute(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    DSD_SNPRINTF(b, n, "Reverse mute [%s]", onoff(c->opts->reverse_mute));
    return b;
}

const char*
lbl_pref_cc(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    DSD_SNPRINTF(b, n, "Prefer CC candidates [%s]", onoff(c->opts->p25_prefer_candidates));
    return b;
}

const char*
lbl_rigctl(const void* vctx, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)vctx;
    int connected = (c->opts->use_rigctl && c->opts->rigctl_sockfd != DSD_INVALID_SOCKET);
    if (c->opts->rigctlhostname[0] != '\0' && c->opts->rigctlportno > 0) {
        int m = (n > 24) ? (int)(n - 24) : 0;
        DSD_SNPRINTF(b, n, "Rigctl: %.*s:%d [%s]", m, c->opts->rigctlhostname, c->opts->rigctlportno, onoff(connected));
    } else {
        DSD_SNPRINTF(b, n, connected ? "Rigctl [On]" : "Rigctl... [Off]");
    }
    return b;
}

/* A file name in a label: at most LBL_FILE_NAME_CELLS cells, and LBL_FILE_NAME_BYTES bytes, as the menu renderer
   measures and cuts labels in bytes; a label holding one then fits an 80-column menu whole and is never cut inside a
   code point. */
enum { LBL_FILE_NAME_CELLS = 24, LBL_FILE_NAME_BYTES = 48 };

/* @p name fitted to a label in the shared text model (ui_text.h), so ncurses and PDCurses draw the same cells: a code
   point the terminal cannot draw as '?', and a name too long cut with the marker ("…", or "..." without UTF-8
   output). The file name is the user's own text, so unlike the rest of a label it can be non-ASCII. */
static void
lbl_fit_file_name(const char* name, char* out, size_t out_size) {
    const int unicode = ui_text_unicode_output();
    char clean[1024];
    const size_t len = ui_text_sanitize(unicode, name, strlen(name), clean, sizeof clean);
    const char* marker = NULL;
    size_t cut = ui_text_fit(unicode, clean, len, LBL_FILE_NAME_CELLS, &marker);
    for (int budget = LBL_FILE_NAME_CELLS - 1;
         budget > 0 && cut + (marker ? strlen(marker) : 0U) > (size_t)LBL_FILE_NAME_BYTES; budget--) {
        cut = ui_text_fit(unicode, clean, len, budget, &marker);
    }
    DSD_SNPRINTF(out, out_size, "%.*s%s", (int)cut, clean, marker ? marker : "");
}

/* Reload group list [groups.csv]: the configured file's name, the one the reload re-reads. */
const char*
lbl_group_list_reload(const void* v, char* b, size_t n) {
    char name[LBL_FILE_NAME_BYTES + 1];
    lbl_fit_file_name(ui_text_path_leaf(menu_configured_group_file(v)), name, sizeof name);
    DSD_SNPRINTF(b, n, "Reload group list [%s]", name);
    return b;
}

const char*
lbl_rr_account(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    const char* user = (c && c->opts && c->opts->rr_username[0] != '\0') ? c->opts->rr_username : "(not set)";
    int m = (n > 32) ? (int)(n - 32) : 0;
    DSD_SNPRINTF(b, n, "RadioReference username... [%.*s]", m, user);
    return b;
}

/* The P25 timing rows show the settings in force, as the decoder reads them from the published runtime config, in text
   that reads back as the same value (issue #1037): VC grace is 0.75 s and the Phase 1 error hold off unless set. */
const char*
lbl_p25_vc_grace(const void* v, char* b, size_t n) {
    (void)v;
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    char num[32];
    env_number_text(num, sizeof num, cfg ? cfg->p25_vc_grace_s : 0.75);
    DSD_SNPRINTF(b, n, "VC grace... [%s s]", num);
    return b;
}

const char*
lbl_p25_p1_err_pct(const void* v, char* b, size_t n) {
    (void)v;
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    char num[32];
    env_number_text(num, sizeof num, (cfg && cfg->p25p1_err_hold_pct_is_set) ? cfg->p25p1_err_hold_pct : 0.0);
    DSD_SNPRINTF(b, n, "Phase 1 error hold... [%s%%]", num);
    return b;
}

const char*
lbl_p25_p1_err_sec(const void* v, char* b, size_t n) {
    (void)v;
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    char num[32];
    env_number_text(num, sizeof num, (cfg && cfg->p25p1_err_hold_s_is_set) ? cfg->p25p1_err_hold_s : 0.0);
    DSD_SNPRINTF(b, n, "Phase 1 error hold time... [%s s]", num);
    return b;
}

// ---- Encryption labels ----

const char*
lbl_muting(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    const dsd_scan_settings* configured = menu_configured_scan_settings(c);
    const int left = configured ? configured->dmr_mute_encL : c->opts->dmr_mute_encL;
    const int right = configured ? configured->dmr_mute_encR : c->opts->dmr_mute_encR;
    const int dmr = left == 1 && right == 1;
    const int p25 = (configured ? configured->unmute_encrypted_p25 : c->opts->unmute_encrypted_p25) == 0;
    DSD_SNPRINTF(b, n, "Mute encrypted audio [%s]", onoff(dmr && p25));
    return b;
}

const char*
lbl_p25_enc_lockout(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    const dsd_scan_settings* configured = menu_configured_scan_settings(c);
    const dsd_opts* opts = c ? c->opts : NULL;
    const int effective = opts && opts->trunk_tune_enc_calls == 0;
    const int enabled = configured ? configured->trunk_tune_enc_calls == 0 : effective;
    if (configured && enabled != effective) {
        DSD_SNPRINTF(b, n, "Lock out encrypted calls [%s] (target: %s)", onoff(enabled), onoff(effective));
    } else {
        DSD_SNPRINTF(b, n, "Lock out encrypted calls [%s]", onoff(enabled));
    }
    return b;
}

const char*
lbl_scan_hold(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    int on = 0;
    if (c && c->opts && c->state) {
        on = (c->opts->trunk_scan_enabled == 1) ? (c->state->trunk_scan_hold != 0) : (c->state->lcn_scan_hold != 0);
    }
    DSD_SNPRINTF(b, n, "Scan hold [%s]", onoff(on));
    return b;
}

/* The count both Avoids rows show, from the frame's pair through the view (issue #672 B2, B6): exact past 65,535, and
   "?" while the copy could not hold the whole store. */
static const char*
scan_avoid_count_text(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    dsd_app_scan_avoid_summary summary;
    if (!c || dsd_app_scan_avoid_summary_get(c->opts, c->state, &summary) != 0) {
        DSD_MEMSET(&summary, 0, sizeof summary);
        summary.total_known = 1;
    }
    if (!summary.total_known) {
        DSD_SNPRINTF(b, n, "?");
    } else {
        DSD_SNPRINTF(b, n, "%zu", summary.total);
    }
    return b;
}

const char*
lbl_scan_avoid_list(const void* v, char* b, size_t n) {
    char count[24];
    DSD_SNPRINTF(b, n, "Avoided channels... [%s]", scan_avoid_count_text(v, count, sizeof count));
    return b;
}

const char*
lbl_scan_avoid_clear(const void* v, char* b, size_t n) {
    char count[24];
    DSD_SNPRINTF(b, n, "Clear avoids [%s]", scan_avoid_count_text(v, count, sizeof count));
    return b;
}

/* "Scan lists... [2 of 3 on]": how many of the loaded lists the rotation draws from now. */
const char*
lbl_scan_lists(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    dsd_app_scan_list_view view;
    if (!c || dsd_app_scan_list_view_get(c->opts, c->state, &view) != 0) {
        DSD_MEMSET(&view, 0, sizeof view);
    }
    DSD_SNPRINTF(b, n, "Scan lists... [%u of %u on]", (unsigned)view.lists_on, (unsigned)view.list_count);
    return b;
}

const char*
lbl_enc_lockout_clear(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    const int count = (c && c->state) ? dsd_enc_lockout_active_count(c->state) : 0;
    DSD_SNPRINTF(b, n, "Clear lockouts [%d]", count);
    return b;
}

const char*
lbl_key_force_bp(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    const dsd_scan_settings* configured = menu_configured_scan_settings(c);
    const int on = configured ? configured->force_key == 1 : (c && c->state && c->state->M == 1);
    DSD_SNPRINTF(b, n, "Force basic/scrambler key [%s]", onoff(on));
    return b;
}

const char*
lbl_key_force_rc4(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    const dsd_scan_settings* configured = menu_configured_scan_settings(c);
    const int on = configured ? configured->force_key == 0x21 : (c && c->state && c->state->M == 0x21);
    DSD_SNPRINTF(b, n, "Force RC4 key [%s]", onoff(on));
    return b;
}

const char*
lbl_key_hytera(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    if (!c || !c->state) {
        DSD_SNPRINTF(b, n, "Hytera privacy key (hex)...");
        return b;
    }
    const dsd_state* s = c->state;
    /* The key the user loaded: a talkgroup's key the autoload put in the working key is its call's. */
    ui_dmr_key key;
    ui_dmr_key_loaded(s, &key);
    const int loaded = (key.words[5] != 0ULL && s->tyt_bp == 0);
    const unsigned int segment_count = ui_dmr_key_hytera_segment_count(&key);
    ui_dmr_key_clear(&key);
    if (!loaded) {
        DSD_SNPRINTF(b, n, "Hytera privacy key (hex)...");
        return b;
    }
    const char* kind = (segment_count == 1U) ? "40-bit" : ((segment_count == 2U) ? "128-bit" : "256-bit");
    DSD_SNPRINTF(b, n, "Hytera privacy key (hex)... [%s]", kind);
    return b;
}

// ---- Input / Audio labels ----

const char*
lbl_current_output(const void* vctx, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)vctx;
    const char* name;
    switch (c->opts->audio_out_type) {
        case 0: name = "Pulse Digital"; break;
        case 8: name = "UDP"; break;
        default: name = "?"; break;
    }
    if (c->opts->audio_out_type == 0) {
        if (c->opts->pa_output_idx[0]) {
            size_t prefix = strlen("Output: Pulse []") - 2; /* exclude %s */
            int m = (n > prefix) ? (int)(n - prefix) : 0;
            DSD_SNPRINTF(b, n, "Output: Pulse [%.*s]", m, c->opts->pa_output_idx);
        } else {
            DSD_SNPRINTF(b, n, "Output: Pulse [default]");
        }
    } else if (c->opts->audio_out_type == 8) {
        int m = (n > 24) ? (int)(n - 24) : 0; /* leave room for prefix and port */
        DSD_SNPRINTF(b, n, "Output: UDP %.*s:%d", m, c->opts->udp_hostname, c->opts->udp_portno);
    } else {
        DSD_SNPRINTF(b, n, "Output: %s", name);
    }
    return b;
}

static const char*
lbl_current_input_tcp(const dsd_opts* opts, char* b, size_t n) {
    int m = (n > 24) ? (int)(n - 24) : 0;
    DSD_SNPRINTF(b, n, "Source: TCP %.*s:%d", m, opts->tcp_hostname, opts->tcp_portno);
    return b;
}

static const char*
lbl_current_input_udp(const dsd_opts* opts, char* b, size_t n) {
    const char* addr = opts->udp_in_bindaddr[0] ? opts->udp_in_bindaddr : "127.0.0.1";
    int m = (n > 24) ? (int)(n - 24) : 0;
    DSD_SNPRINTF(b, n, "Source: UDP %.*s:%d", m, addr, opts->udp_in_portno);
    return b;
}

static const char*
lbl_current_input_file_like(const dsd_opts* opts, char* b, size_t n) {
    int m = (n > 10) ? (int)(n - 10) : 0;
    DSD_SNPRINTF(b, n, "Source: %.*s", m, opts->audio_in_dev);
    return b;
}

/* "Source: MBE file call.mbe": the file -r plays, or "Source: MBE file" before the first one. */
static const char*
lbl_current_input_mbe_file(const dsd_opts* opts, char* b, size_t n) {
    if (opts->mbe_in_file[0] == '\0') {
        DSD_SNPRINTF(b, n, "Source: MBE file");
        return b;
    }
    char name[LBL_FILE_NAME_BYTES + 1];
    lbl_fit_file_name(ui_text_path_leaf(opts->mbe_in_file), name, sizeof name);
    DSD_SNPRINTF(b, n, "Source: MBE file %s", name);
    return b;
}

/* A radio input by its own kind (issue #743, B5): "Source: RTL-SDR dev 0", "Source: rtl_tcp radio.example:1234",
   "Source: Airspy", "Source: SoapySDR [driver=lime]", "Source: I/Q replay capture.iq.json", "Source: I/Q stream
   127.0.0.1:1234 (cs16, 240 kHz)" (dsd_app_radio_source_name()). */
static const char*
lbl_current_input_rtl(const dsd_opts* opts, char* b, size_t n) {
    static const char k_prefix[] = "Source: ";
    char name[DSD_APP_RADIO_SOURCE_NAME_MAX];
    const size_t room = n > sizeof k_prefix ? n - (sizeof k_prefix - 1U) : 1U;
    int if_channels = 0;
    (void)dsd_app_frontend_if_audio_state(opts, &if_channels);
    dsd_app_radio_source_name_ex(opts, opts->audio_in_dev, if_channels, name, room < sizeof name ? room : sizeof name);
    DSD_SNPRINTF(b, n, "%s%s", k_prefix, name);
    return b;
}

/* Input's radio submenu, by the input it sets up (issue #743): a fixed live stream (an I/Q stream) or a replay keeps
   only its DSP rows there, so it is not named an RTL-SDR. */
const char*
lbl_input_rtl(const void* vctx, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)vctx;
    const dsd_opts* opts = c ? c->opts : NULL;
    const char* name = "RTL-SDR";
    if (opts && dsd_opts_input_is_fixed_stream(opts)) {
        name = dsd_opts_fixed_stream_words(opts)->name;
    } else if (opts && dsd_opts_input_is_iq_replay(opts)) {
        name = "I/Q replay";
    }
    DSD_SNPRINTF(b, n, "%s", name);
    return b;
}

/* Input > Switch source's radio row names the device it opens (svc_rtl_row_destination()): "RTL-SDR" for an RTL-SDR,
   else the remembered or running input by its kind, so a row that brings back an I/Q stream or rtl_tcp server says
   which (issue #743). */
const char*
lbl_src_rtl(const void* vctx, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)vctx;
    char dev[sizeof(((dsd_opts*)0)->audio_in_dev)];
    dsd_app_radio_row_destination(c ? c->opts : NULL, dev, sizeof dev);
    if (!dsd_opts_audio_in_dev_is_fixed_stream_spec(dev) && !dsd_opts_audio_in_dev_is_iqreplay_spec(dev)
        && !dsd_opts_audio_in_dev_is_rtltcp_spec(dev) && !dsd_opts_audio_in_dev_is_soapy_spec(dev)) {
        DSD_SNPRINTF(b, n, "RTL-SDR");
        return b;
    }
    dsd_app_radio_source_name(c ? c->opts : NULL, dev, b, n);
    return b;
}

const char*
lbl_current_input(const void* vctx, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)vctx;
    if (c == NULL || c->opts == NULL) {
        DSD_SNPRINTF(b, n, "Source: ?");
        return b;
    }

    const dsd_opts* opts = c->opts;
    if (plays_mbe_files(opts)) {
        return lbl_current_input_mbe_file(opts, b, n);
    }
    switch (opts->audio_in_type) {
        case AUDIO_IN_TCP: return lbl_current_input_tcp(opts, b, n);
        case AUDIO_IN_UDP: return lbl_current_input_udp(opts, b, n);
        case AUDIO_IN_WAV:
        case AUDIO_IN_SYMBOL_BIN:
        case AUDIO_IN_SYMBOL_FLT: return lbl_current_input_file_like(opts, b, n);
        case AUDIO_IN_RTL: return lbl_current_input_rtl(opts, b, n);
        case AUDIO_IN_PULSE: DSD_SNPRINTF(b, n, "Source: Pulse"); return b;
        case AUDIO_IN_STDIN: DSD_SNPRINTF(b, n, "Source: STDIN"); return b;
        default: DSD_SNPRINTF(b, n, "Source: ?"); return b;
    }
}

const char*
lbl_input_volume(const void* vctx, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)vctx;
    int m = c->opts->input_volume_multiplier;
    if (m < 1) {
        m = 1;
    }
    DSD_SNPRINTF(b, n, "Input volume... [%dX]", m);
    return b;
}

const char*
lbl_input_warn(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    double thr = c ? c->opts->input_warn_db : env_get_double("DSD_NEO_INPUT_WARN_DB", -40.0);
    char num[32];
    DSD_SNPRINTF(b, n, "Low-input warning... [%s dBFS]", lbl_num(num, sizeof num, thr, 1));
    return b;
}

/* The configured squelch the row edits: "Squelch... [-60.0 dB]", "[off]", "[auto +10 dB]", "[noise +10 dB]" (issue #518
   follow-up), on radio and audio input alike (issue #628). A scan row's own squelch is what the readouts show; this row
   edits the default beneath it. */
const char*
lbl_input_sql(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    char text[DSD_SQUELCH_TEXT_SIZE] = "off";
    if (c && c->opts) {
        dsd_app_squelch_view view;
        if (dsd_app_squelch_view_get(c->opts, c->state, &view) == 0) {
            const dsd_squelch_setting setting =
                view.configured_noise  ? dsd_squelch_setting_noise(view.configured_margin_db)
                : view.configured_auto ? dsd_squelch_setting_auto(view.configured_margin_db)
                                       : dsd_squelch_setting_of_level(view.configured_level);
            (void)dsd_squelch_setting_format(&setting, text, sizeof text);
        } else {
            const dsd_squelch_setting setting = dsd_squelch_setting_of_opts(c->opts);
            (void)dsd_squelch_setting_format(&setting, text, sizeof text);
        }
    }
    DSD_SNPRINTF(b, n, "Squelch... [%s]", text);
    return b;
}

/* The configured channel width of analog @p kind (issues #524, #525), a setting rather than a reading: an explicit
   width as set, the unset default as "default" (the status line's width field shows what that gives). On audio input
   with a rigctl peer (-U) the row edits the passband the peer is asked for (issue #621), and an unset NFM width reads
   as what stands in for it, "-B 12.5 kHz" or "peer's own". App-control's spelling. The scan scope's configured view
   while one is live: a row's own width (issue #526) runs over dsd_opts, and the row edits the configured width. */
static const char*
lbl_input_width(const void* v, int kind, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    dsd_app_analog_width_view view;
    DSD_MEMSET(&view, 0, sizeof view);
    int configured_hz = 0;
    if (c) {
        (void)dsd_app_analog_width_view_get(c->opts, c->state, NULL, &view);
        configured_hz = dsd_scan_mode_configured_analog_width(c->opts, c->state, kind);
    }
    char width[DSD_APP_ANALOG_WIDTH_TEXT_MAX];
    (void)dsd_app_analog_width_setting_text(&view, kind, configured_hz, width, sizeof width);
    DSD_SNPRINTF(b, n, "%s %s... [%s]", dsd_analog_demod_label(kind), view.peer_passband ? "passband" : "bandwidth",
                 width);
    return b;
}

const char*
lbl_input_nfm_bw(const void* v, char* b, size_t n) {
    return lbl_input_width(v, DSD_ANALOG_DEMOD_FM, b, n);
}

const char*
lbl_input_am_bw(const void* v, char* b, size_t n) {
    return lbl_input_width(v, DSD_ANALOG_DEMOD_AM, b, n);
}

const char*
lbl_tcp(const void* vctx, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)vctx;
    /* The snapshot's context pointer is only compared: the decoder frees that context when a reconnect or a switch
       replaces it (issue #634). */
    int active = (c->opts->audio_in_type == AUDIO_IN_TCP && c->opts->tcp_in_ctx != NULL) && !plays_mbe_files(c->opts);
    if (c->opts->tcp_hostname[0] != '\0' && c->opts->tcp_portno > 0) {
        int m = (n > 28) ? (int)(n - 28) : 0;
        DSD_SNPRINTF(b, n, "TCP audio: %.*s:%d [%s]", m, c->opts->tcp_hostname, c->opts->tcp_portno, onoff(active));
    } else {
        DSD_SNPRINTF(b, n, active ? "TCP audio [On]" : "TCP audio... [Off]");
    }
    return b;
}

const char*
lbl_out_mute(const void* vctx, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)vctx;
    DSD_SNPRINTF(b, n, "Mute [%s]", onoff(c->opts->audio_out == 0));
    return b;
}

const char*
lbl_gain_dig(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    const float g = (c && c->opts) ? c->opts->audio_gain : 0.0f;
    /* The setting as set, fractions included (no int cast: a fraction would read 0, and NaN would be undefined), as the
       multiplier the status row shows (issue #518). */
    if (!(g > 0.0f)) {
        DSD_SNPRINTF(b, n, "Digital gain... [auto]");
    } else {
        DSD_SNPRINTF(b, n, "Digital gain... [x%.4g]", (double)g);
    }
    return b;
}

const char*
lbl_gain_ana(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    const float g = (c && c->opts) ? c->opts->audio_gainA : 0.0f;
    if (dsd_analog_gain_is_auto(g)) {
        DSD_SNPRINTF(b, n, "Analog gain... [auto]");
    } else {
        DSD_SNPRINTF(b, n, "Analog gain... [%.4g]", (double)g);
    }
    return b;
}

const char*
lbl_monitor(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    const dsd_opts* opts = c ? c->opts : NULL;
    const dsd_scan_settings* configured = menu_configured_scan_settings(c);
    const int enabled = configured ? configured->monitor_input_audio : (opts && opts->monitor_input_audio);
    DSD_SNPRINTF(b, n, "Source audio monitor [%s]", onoff(enabled));
    return b;
}

const char*
lbl_cosine(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    const dsd_opts* opts = c ? c->opts : NULL;
    const dsd_scan_settings* configured = menu_configured_scan_settings(c);
    const int enabled = configured ? configured->use_cosine_filter : (opts && opts->use_cosine_filter);
    DSD_SNPRINTF(b, n, "Cosine filter [%s]", onoff(enabled));
    return b;
}

const char*
lbl_deemph(const void* v, char* b, size_t n) {
    (void)v;
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    const char* s = "Unset";
    if (cfg) {
        switch (cfg->deemph_mode) {
            case DSD_NEO_DEEMPH_OFF: s = "Off"; break;
            case DSD_NEO_DEEMPH_50: s = "50"; break;
            case DSD_NEO_DEEMPH_75: s = "75"; break;
            case DSD_NEO_DEEMPH_NFM: s = "NFM"; break;
            default: s = "Unset"; break;
        }
    }
    DSD_SNPRINTF(b, n, "Deemphasis [%s]", s);
    return b;
}

const char*
lbl_audio_lpf(const void* v, char* b, size_t n) {
    (void)v;
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    if (cfg && cfg->audio_lpf_is_set && !cfg->audio_lpf_disable && cfg->audio_lpf_cutoff_hz > 0) {
        DSD_SNPRINTF(b, n, "Audio low-pass... [%d Hz]", cfg->audio_lpf_cutoff_hz);
    } else {
        DSD_SNPRINTF(b, n, "Audio low-pass... [Off]");
    }
    return b;
}

/* The CTCSS/DCS receive policy (issue #527), read as the Call Info line and the Qt monitor read it (the shared
   received-tone view): "off", or the mode and its list, and while a scan row's own policy is on air that policy with
   the configured one it shadows, "(row; default X)". The row's editor edits the configured one. It reads the frame's
   snapshot pair, which its picker (act_tone_filter()) opens on. The value keeps the view's lowercase spelling, as Call
   Info prints it and as other rows show a shared view's value ("[default]", "[auto]"); On/Off capitals are the toggles'
   grammar. The view marks what a long list leaves out with a UTF-8 ellipsis; menu labels are ASCII, so it becomes
   "..." (dsd_tone_display_to_ascii()). */
const char*
lbl_tone_filter(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    dsd_app_rx_tone view;
    (void)dsd_app_rx_tone_view(c ? c->opts : NULL, c ? c->state : NULL, 0.0, &view);
    dsd_tone_display_to_ascii(view.configured_text);
    DSD_SNPRINTF(b, n, "Tone filter... [%s]", view.configured_text);
    return b;
}

const char*
lbl_call_alert(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    DSD_SNPRINTF(b, n, "Call alert beep [%s]", onoff(c->opts->call_alert));
    return b;
}

static const char*
call_alert_events_name(uint8_t events) {
    switch (events & DSD_CALL_ALERT_EVENT_ALL) {
        case DSD_CALL_ALERT_EVENT_VOICE_START: return "Start";
        case DSD_CALL_ALERT_EVENT_VOICE_END: return "End";
        case DSD_CALL_ALERT_EVENT_DATA: return "Data";
        case DSD_CALL_ALERT_EVENT_VOICE_START | DSD_CALL_ALERT_EVENT_VOICE_END: return "Start+End";
        case DSD_CALL_ALERT_EVENT_VOICE_START | DSD_CALL_ALERT_EVENT_DATA: return "Start+Data";
        case DSD_CALL_ALERT_EVENT_VOICE_END | DSD_CALL_ALERT_EVENT_DATA: return "End+Data";
        case DSD_CALL_ALERT_EVENT_ALL: return "All";
        default: return "Off";
    }
}

const char*
lbl_call_alert_events(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    uint8_t events = dsd_call_alert_effective_events(c->opts->call_alert, c->opts->call_alert_events);
    DSD_SNPRINTF(b, n, "Alert on... [%s]", call_alert_events_name(events));
    return b;
}

// ---- Recording & logs labels ----

const char*
lbl_sym_save(const void* vctx, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)vctx;
    if (c->opts->symbol_out_f) {
        size_t prefix = strlen("Record symbols... []") - 2; /* exclude %s */
        int m = (n > prefix) ? (int)(n - prefix) : 0;
        DSD_SNPRINTF(b, n, "Record symbols... [%.*s]", m, c->opts->symbol_out_file);
    } else {
        DSD_SNPRINTF(b, n, "Record symbols... [Off]");
    }
    return b;
}

const char*
lbl_stop_symbol_capture(const void* vctx, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)vctx;
    if (c->opts->symbol_out_f) {
        if (c->opts->symbol_out_file[0] != '\0') {
            DSD_SNPRINTF(b, n, "Stop recording [%s]", c->opts->symbol_out_file);
        } else {
            DSD_SNPRINTF(b, n, "Stop recording [On]");
        }
    } else {
        DSD_SNPRINTF(b, n, "Stop recording [Off]");
    }
    return b;
}

const char*
lbl_replay_last(const void* vctx, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)vctx;
    if (c->opts->symbol_capture_last[0] != '\0') {
        DSD_SNPRINTF(b, n, "Replay last capture [%s]", c->opts->symbol_capture_last);
        return b;
    }
    DSD_SNPRINTF(b, n, "Replay last capture [none]");
    return b;
}

const char*
lbl_stop_symbol_playback(const void* vctx, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)vctx;
    const int playback = (c->opts->audio_in_type == AUDIO_IN_WAV || c->opts->audio_in_type == AUDIO_IN_SYMBOL_BIN
                          || c->opts->audio_in_type == AUDIO_IN_SYMBOL_FLT)
                         && !plays_mbe_files(c->opts);
    if (playback) {
        if (c->opts->audio_in_dev[0] != '\0') {
            DSD_SNPRINTF(b, n, "Stop replay [%s]", c->opts->audio_in_dev);
        } else {
            DSD_SNPRINTF(b, n, "Stop replay [On]");
        }
    } else {
        DSD_SNPRINTF(b, n, "Stop replay [Off]");
    }
    return b;
}

const char*
lbl_per_call_wav(const void* vctx, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)vctx;
    /* The mode, as the toggle reads it (issue #708): on while a slot whose file failed to open waits to open again. */
    const int on = (c->opts->dmr_stereo_wav == 1);
    DSD_SNPRINTF(b, n, "Per-call WAV [%s]", onoff(on));
    return b;
}

/* The analog pause hold (issues #756 and #667): Off at 200 ms or less, the carrier's own hangover, which joins
   no pause. */
const char*
lbl_analog_record_max_gap(const void* vctx, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)vctx;
    const int ms = (c && c->opts) ? c->opts->analog_record_max_gap_ms : 0;
    if (ms > DSD_ANALOG_CARRIER_HANGOVER_MS) {
        DSD_SNPRINTF(b, n, "Analog pause hold... [%d ms]", ms);
    } else {
        DSD_SNPRINTF(b, n, "Analog pause hold... [Off]");
    }
    return b;
}

/* The NFM pre-roll (issue #668): Off at 0. */
const char*
lbl_analog_record_preroll(const void* vctx, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)vctx;
    const int ms = (c && c->opts) ? c->opts->analog_record_preroll_ms : 0;
    if (ms > 0) {
        DSD_SNPRINTF(b, n, "NFM pre-roll... [%d ms]", ms);
    } else {
        DSD_SNPRINTF(b, n, "NFM pre-roll... [Off]");
    }
    return b;
}

const char*
lbl_event_log(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    if (c && c->opts && c->opts->event_out_file[0] != '\0') {
        int m = (n > 22) ? (int)(n - 22) : 0;
        DSD_SNPRINTF(b, n, "Event log file... [%.*s]", m, c->opts->event_out_file);
    } else {
        DSD_SNPRINTF(b, n, "Event log file... [off]");
    }
    return b;
}

const char*
lbl_toggle_payload(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    DSD_SNPRINTF(b, n, "Payload logging to console [%s]", onoff(c->opts->payload));
    return b;
}

const char*
lbl_lrrp_current(const void* vctx, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)vctx;
    if (c->opts->lrrp_file_output && c->opts->lrrp_out_file[0] != '\0') {
        DSD_SNPRINTF(b, n, "LRRP output: %s", c->opts->lrrp_out_file);
    } else {
        DSD_SNPRINTF(b, n, "LRRP output: off");
    }
    return b;
}

// ---- Display labels ----

const char*
lbl_ui_compact(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    DSD_SNPRINTF(b, n, "Compact view [%s]", onoff(c && c->opts && c->opts->frontend_terminal_display.terminal_compact));
    return b;
}

const char*
lbl_ui_mouse_wheel(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    DSD_SNPRINTF(b, n, "Mouse wheel steps channels [%s]",
                 onoff(c && c->opts && c->opts->frontend_terminal_display.mouse_wheel));
    return b;
}

const char*
lbl_ui_channels(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    DSD_SNPRINTF(b, n, "Channels [%s]", onoff(c && c->opts && c->opts->frontend_display.show_channels));
    return b;
}

const char*
lbl_ui_unit_activity(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    DSD_SNPRINTF(b, n, "Unit activity [%s]", onoff(c && c->opts && c->opts->frontend_display.show_unit_activity));
    return b;
}

const char*
lbl_ui_p25_metrics(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    DSD_SNPRINTF(b, n, "P25 metrics [%s]", onoff(c && c->opts && c->opts->frontend_display.show_p25_metrics));
    return b;
}

const char*
lbl_ui_p25_affil(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    DSD_SNPRINTF(b, n, "P25 affiliations [%s]", onoff(c && c->opts && c->opts->frontend_display.show_p25_affiliations));
    return b;
}

const char*
lbl_ui_p25_ga(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    DSD_SNPRINTF(b, n, "P25 group affiliation [%s]",
                 onoff(c && c->opts && c->opts->frontend_display.show_p25_group_affiliations));
    return b;
}

const char*
lbl_ui_p25_neighbors(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    DSD_SNPRINTF(b, n, "P25 neighbors [%s]", onoff(c && c->opts && c->opts->frontend_display.show_p25_neighbors));
    return b;
}

const char*
lbl_ui_p25_iden(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    DSD_SNPRINTF(b, n, "P25 IDEN plan [%s]", onoff(c && c->opts && c->opts->frontend_display.show_p25_iden_plan));
    return b;
}

const char*
lbl_ui_p25_ccc(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    DSD_SNPRINTF(b, n, "P25 CC candidates [%s]",
                 onoff(c && c->opts && c->opts->frontend_display.show_p25_cc_candidates));
    return b;
}

const char*
lbl_ui_p25_callsign(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    DSD_SNPRINTF(b, n, "P25 callsign decode [%s]",
                 onoff(c && c->opts && c->opts->frontend_display.show_p25_callsign_decode));
    return b;
}

const char*
lbl_vis_const(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    DSD_SNPRINTF(b, n, "Constellation [%s]", onoff(c && c->opts && c->opts->frontend_display.constellation));
    return b;
}

const char*
lbl_vis_const_norm(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    /* Two normalizations, not on/off: 0 is radial p99, which is the default and is
       still normalizing. "Off" said the opposite, and disagreed with the main screen
       ("Norm: radial/unit") and the visualizer's own legend. */
    const int unit = (c && c->opts && c->opts->frontend_display.const_norm_mode) ? 1 : 0;
    DSD_SNPRINTF(b, n, "Constellation normalization [%s]", unit ? "Unit circle" : "Radial");
    return b;
}

const char*
lbl_vis_eye(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    DSD_SNPRINTF(b, n, "Eye diagram [%s]", onoff(c && c->opts && c->opts->frontend_display.eye_view));
    return b;
}

const char*
lbl_vis_eye_unicode(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    DSD_SNPRINTF(b, n, "Eye diagram Unicode [%s]",
                 onoff(c && c->opts && c->opts->frontend_terminal_display.eye_unicode));
    return b;
}

const char*
lbl_vis_eye_color(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    DSD_SNPRINTF(b, n, "Eye diagram color [%s]", onoff(c && c->opts && c->opts->frontend_terminal_display.eye_color));
    return b;
}

const char*
lbl_vis_fsk(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    DSD_SNPRINTF(b, n, "FSK histogram [%s]", onoff(c && c->opts && c->opts->frontend_display.fsk_hist_view));
    return b;
}

const char*
lbl_vis_spectrum(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    DSD_SNPRINTF(b, n, "Spectrum analyzer [%s]", onoff(c && c->opts && c->opts->frontend_display.spectrum_view));
    return b;
}

const char*
lbl_history_mode(const void* v, char* b, size_t n) {
    (void)v;
    const int mode = dsd_app_frontend_history_get_mode();
    const char* s = (mode == 1) ? "Short" : ((mode == 2) ? "Long" : "Off");
    DSD_SNPRINTF(b, n, "Mode [%s]", s);
    return b;
}

const char*
lbl_history_slot(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    /* Three states, not two: ui_handle_eh_toggle_slot() cycles 0 -> 1 -> 2 -> 0 and
       the session starts on 2. Naming 2 "1" made the merged view read exactly like
       slot 1, so cycling off it looked as if the row had done nothing. Matches what
       the main screen's history header prints. */
    const unsigned slot = (c && c->state) ? (unsigned)c->state->eh_slot : 2U;
    const char* s = (slot == 0U) ? "1" : ((slot == 1U) ? "2" : "1+2");
    DSD_SNPRINTF(b, n, "Slot [%s]", s);
    return b;
}

// ---- Advanced labels ----

/* The mode the run started with: DSD_NEO_FTZ_DAZ is read once at start and applied on every float thread, so the
   row only reports it (fp_mode.h). */
const char*
lbl_ftz_daz(const void* v, char* b, size_t n) {
    (void)v;
    if (!dsd_runtime_fp_mode_supported()) {
        DSD_SNPRINTF(b, n, "SSE FTZ/DAZ [Unavailable]");
        return b;
    }
    const dsd_fp_mode mode = dsd_runtime_fp_mode_current();
    const char* state = (mode == DSD_FP_MODE_ON) ? "On" : ((mode == DSD_FP_MODE_OFF) ? "Off" : "Default");
    DSD_SNPRINTF(b, n, "SSE FTZ/DAZ [%s] (set DSD_NEO_FTZ_DAZ before start)", state);
    return b;
}

const char*
lbl_window_freeze(const void* v, char* b, size_t n) {
    (void)v;
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    int on = (cfg && cfg->window_freeze_is_set) ? cfg->window_freeze : 0;
    DSD_SNPRINTF(b, n, "Freeze symbol window [%s]", onoff(on));
    return b;
}

const char*
lbl_rt_sched(const void* v, char* b, size_t n) {
    (void)v;
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    int on = (cfg && cfg->rt_sched_enable) ? 1 : 0;
    DSD_SNPRINTF(b, n, "Realtime scheduling [%s]", onoff(on));
    return b;
}

/* The auto-PPM rows show the settings the controller uses (the published runtime config, issue #1037), not the raw
   variable: a value the runtime refused shows as the default in use. */
const char*
lbl_auto_ppm_snr(const void* v, char* b, size_t n) {
    (void)v;
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    char num[32];
    env_number_text(num, sizeof num, cfg ? cfg->auto_ppm_snr_db : 6.0);
    DSD_SNPRINTF(b, n, "Auto-PPM SNR threshold... [%s dB]", num);
    return b;
}

const char*
lbl_auto_ppm_pwr(const void* v, char* b, size_t n) {
    (void)v;
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    char num[32];
    env_number_text(num, sizeof num, cfg ? cfg->auto_ppm_pwr_db : -80.0);
    DSD_SNPRINTF(b, n, "Auto-PPM minimum power... [%s dB]", num);
    return b;
}

const char*
lbl_auto_ppm_zeroppm(const void* v, char* b, size_t n) {
    (void)v;
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    char num[32];
    env_number_text(num, sizeof num, cfg ? cfg->auto_ppm_zerolock_ppm : 0.6);
    DSD_SNPRINTF(b, n, "Auto-PPM zero-lock PPM... [%s]", num);
    return b;
}

const char*
lbl_auto_ppm_zerohz(const void* v, char* b, size_t n) {
    (void)v;
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    DSD_SNPRINTF(b, n, "Auto-PPM zero-lock Hz... [%d]", cfg ? cfg->auto_ppm_zerolock_hz : 60);
    return b;
}

const char*
lbl_auto_ppm_freeze(const void* v, char* b, size_t n) {
    (void)v;
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    int on = (cfg && cfg->auto_ppm_freeze_enable) ? 1 : 0;
    DSD_SNPRINTF(b, n, "Auto-PPM freeze [%s]", onoff(on));
    return b;
}

/* The rtl_tcp rows show the settings a stream opens with (the published runtime config, issue #1037), never the raw
   variable: unset or refused, that is 1000 ms of prebuffer, a 4 MiB receive buffer and a 2000 ms receive timeout. */
const char*
lbl_tcp_prebuf(const void* v, char* b, size_t n) {
    (void)v;
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    DSD_SNPRINTF(b, n, "rtl_tcp prebuffer... [%d ms]", cfg ? cfg->tcp_prebuf_ms : 1000);
    return b;
}

const char*
lbl_tcp_rcvbuf(const void* v, char* b, size_t n) {
    (void)v;
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    DSD_SNPRINTF(b, n, "rtl_tcp SO_RCVBUF... [%d bytes]", cfg ? cfg->tcp_rcvbuf_bytes : 4 * 1024 * 1024);
    return b;
}

const char*
lbl_tcp_rcvtimeo(const void* v, char* b, size_t n) {
    (void)v;
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    DSD_SNPRINTF(b, n, "rtl_tcp SO_RCVTIMEO... [%d ms]", cfg ? cfg->tcp_rcvtimeo_ms : 2000);
    return b;
}

const char*
lbl_tcp_waitall(const void* v, char* b, size_t n) {
    (void)v;
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    int on = (cfg && cfg->tcp_waitall_enable) ? 1 : 0;
    DSD_SNPRINTF(b, n, "rtl_tcp MSG_WAITALL [%s]", onoff(on));
    return b;
}

// ---- RTL-SDR and DSP labels (USE_RADIO only) ----

#ifdef USE_RADIO

const char*
lbl_rtl_gain(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    dsd_app_rtl_gain_view view;
    if (!c || dsd_app_rtl_gain_view_get(c->opts, c->state, &view) != 0) {
        DSD_SNPRINTF(b, n, "Gain... [AGC]");
        return b;
    }
    (void)dsd_app_rtl_gain_view_label(&view, b, n);
    return b;
}

const char*
lbl_rtl_ppm(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    DSD_SNPRINTF(b, n, "PPM correction... [%d]", (c && c->opts) ? c->opts->rtlsdr_ppm_error : 0);
    return b;
}

const char*
lbl_rtl_bw(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    DSD_SNPRINTF(b, n, "DSP bandwidth... [%d kHz]", (c && c->opts) ? c->opts->rtl_dsp_bw_khz : 0);
    return b;
}

const char*
lbl_rtl_vol(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    DSD_SNPRINTF(b, n, "Volume multiplier... [%d]", (c && c->opts) ? c->opts->rtl_volume_multiplier : 0);
    return b;
}

const char*
lbl_rtl_bias(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    DSD_SNPRINTF(b, n, "Bias tee [%s]", onoff(c->opts->rtl_bias_tee));
    return b;
}

const char*
lbl_rtl_rtltcp_autotune(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    DSD_SNPRINTF(b, n, "rtl_tcp adaptive buffering [%s]", onoff(c->opts->rtltcp_autotune));
    return b;
}

const char*
lbl_rtl_auto_ppm(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    int on = (c && c->opts && c->opts->rtl_auto_ppm) ? 1 : 0;
    if (c && c->state && c->state->rtl_ctx) {
        dsd_frontend_metrics metrics = menu_frontend_metrics(v);
        on = metrics.auto_ppm_enabled;
    }
    DSD_SNPRINTF(b, n, "Auto-PPM [%s]", onoff(on));
    return b;
}

const char*
lbl_rtl_tuner_autogain(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    int on = (cfg && cfg->tuner_autogain_enable) ? 1 : 0;
    if (c && c->state && c->state->rtl_ctx) {
        dsd_frontend_metrics metrics = menu_frontend_metrics(v);
        on = metrics.tuner_autogain;
    }
    dsd_app_rtl_gain_view view;
    if (c && dsd_app_rtl_gain_view_get(c->opts, c->state, &view) == 0) {
        (void)dsd_app_rtl_autogain_view_label(&view, on, b, n);
        return b;
    }
    DSD_SNPRINTF(b, n, "Tuner autogain [%s]", onoff(on));
    return b;
}

const char*
lbl_onoff_cq(const void* v, char* b, size_t n) {
    dsd_frontend_metrics metrics = menu_frontend_metrics(v);
    DSD_SNPRINTF(b, n, "CQPSK path [%s]", onoff(metrics.cqpsk_enable));
    return b;
}

const char*
lbl_onoff_iqbal(const void* v, char* b, size_t n) {
    dsd_frontend_metrics metrics = menu_frontend_metrics(v);
    DSD_SNPRINTF(b, n, "IQ balance [%s]", onoff(metrics.iq_balance));
    return b;
}

const char*
lbl_iq_dc(const void* v, char* b, size_t n) {
    dsd_frontend_metrics metrics = menu_frontend_metrics(v);
    DSD_SNPRINTF(b, n, "IQ DC block [%s]", onoff(metrics.iq_dc_enabled));
    return b;
}

const char*
lbl_iq_dc_k(const void* v, char* b, size_t n) {
    dsd_frontend_metrics metrics = menu_frontend_metrics(v);
    DSD_SNPRINTF(b, n, "IQ DC shift k... [%d]", metrics.iq_dc_shift_k);
    return b;
}

const char*
lbl_ted_gain(const void* v, char* b, size_t n) {
    dsd_frontend_metrics metrics = menu_frontend_metrics(v);
    float g = metrics.ted_gain;
    int g_milli = (int)(g * 1000.0f + 0.5f);
    DSD_SNPRINTF(b, n, "CQPSK timing gain... [%d x0.001]", g_milli);
    return b;
}

const char*
lbl_cqpsk_timing_bias(const void* v, char* b, size_t n) {
    dsd_frontend_metrics metrics = menu_frontend_metrics(v);
    DSD_SNPRINTF(b, n, "CQPSK timing bias (EMA) %d", metrics.cqpsk_timing_bias);
    return b;
}

const char*
lbl_dsp_panel(const void* v, char* b, size_t n) {
    const UiCtx* c = (const UiCtx*)v;
    DSD_SNPRINTF(b, n, "DSP panel [%s]", onoff(c && c->opts && c->opts->frontend_display.show_dsp_panel));
    return b;
}

#endif /* USE_RADIO */
