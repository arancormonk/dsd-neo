// SPDX-License-Identifier: ISC
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */
/*-------------------------------------------------------------------------------
* dsd_ncurses_handler.c
* Terminal user input handler
*
* LWVMOBILE
* 2025-05 DSD-FME Florida Man Edition
*-----------------------------------------------------------------------------*/

#include <curses.h>
#include <dsd-neo/app_control/commands.h>
#include <dsd-neo/app_control/frontend.h>
#include <dsd-neo/app_control/history.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/tg_hold.h>
#include <dsd-neo/runtime/telemetry.h>
#include <dsd-neo/ui/keymap.h>
#include <dsd-neo/ui/menu_core.h>
#include <dsd-neo/ui/ncurses.h>
#include <stddef.h>
#include <stdint.h>

#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/state_fwd.h"
#include "dsd-neo/platform/platform.h"
#include "menu_actions.h"
#include "ui_keys.h"
#include "ui_shown.h"

typedef struct {
    int key;
    int cmd;
} ncurses_key_cmd_t;

static void
ncurses_drain_escape_sequence(void) {
    int ch2;
    while ((ch2 = ui_read_key()) != ERR) {
        (void)ch2;
    }
}

static uint32_t DSD_ATTR_USED
ncurses_resolve_tg_hold_target(const dsd_opts* opts, const dsd_state* state, int right_slot) {
    (void)opts;
    if (state->tg_hold != 0) {
        return 0;
    }

    dsd_call_snapshot call;
    if (dsd_call_state_get(state, (uint8_t)(right_slot != 0), &call) && call.phase != DSD_CALL_PHASE_ENDED) {
        /* The one choice of every live-call Hold: never a callsign family's address (an M17 destination whose
           encoding fits 24 bits held an unrelated radio) or a number past 24 bits. */
        return dsd_tg_hold_id_of_snapshot(&call, state->ea_mode);
    }
    return 0;
}

static int
ncurses_try_post_simple_cmd(int c) {
    static const ncurses_key_cmd_t map[] = {
        {DSD_KEY_MUTE_LOWER, DSD_APP_CMD_TOGGLE_MUTE},
        {DSD_KEY_MUTE_UPPER, DSD_APP_CMD_TOGGLE_MUTE},
        {DSD_KEY_COMPACT, DSD_APP_CMD_TOGGLE_COMPACT},
        {DSD_KEY_SLOT1_TOGGLE, DSD_APP_CMD_SLOT1_TOGGLE},
        {DSD_KEY_SLOT2_TOGGLE, DSD_APP_CMD_SLOT2_TOGGLE},
        {DSD_KEY_SLOT_PREF, DSD_APP_CMD_SLOT_PREF_CYCLE},
        {DSD_KEY_TRUNK_TOGGLE, DSD_APP_CMD_TRUNK_TOGGLE},
        {DSD_KEY_SCANNER_TOGGLE, DSD_APP_CMD_SCANNER_TOGGLE},
        {DSD_KEY_PAYLOAD_TOGGLE, DSD_APP_CMD_PAYLOAD_TOGGLE},
        {DSD_KEY_TOGGLE_P25GA, DSD_APP_CMD_P25_GA_TOGGLE},
        {DSD_KEY_CONST_VIEW_LOWER, DSD_APP_CMD_CONST_TOGGLE},
        {DSD_KEY_CONST_VIEW_UPPER, DSD_APP_CMD_CONST_TOGGLE},
        {DSD_KEY_CONST_NORM, DSD_APP_CMD_CONST_NORM_TOGGLE},
        {DSD_KEY_EYE_VIEW, DSD_APP_CMD_EYE_TOGGLE},
        {DSD_KEY_EYE_UNICODE, DSD_APP_CMD_EYE_UNICODE_TOGGLE},
        {DSD_KEY_EYE_COLOR, DSD_APP_CMD_EYE_COLOR_TOGGLE},
        {DSD_KEY_FSK_HIST, DSD_APP_CMD_FSK_HIST_TOGGLE},
        {DSD_KEY_SPECTRUM, DSD_APP_CMD_SPECTRUM_TOGGLE},
        {DSD_KEY_EH_NEXT, DSD_APP_CMD_EH_NEXT},
        {DSD_KEY_EH_PREV, DSD_APP_CMD_EH_PREV},
        {DSD_KEY_RTL_VOL_CYCLE, DSD_APP_CMD_INPUT_VOL_CYCLE},
        {DSD_KEY_LPF_TOGGLE, DSD_APP_CMD_LPF_TOGGLE},
        {DSD_KEY_HPF_TOGGLE, DSD_APP_CMD_HPF_TOGGLE},
        {DSD_KEY_PBF_TOGGLE, DSD_APP_CMD_PBF_TOGGLE},
        {DSD_KEY_HPF_DIG_TOGGLE, DSD_APP_CMD_HPF_D_TOGGLE},
        {DSD_KEY_AGGR_SYNC, DSD_APP_CMD_AGGR_SYNC_TOGGLE},
        {DSD_KEY_CALL_ALERT, DSD_APP_CMD_CALL_ALERT_TOGGLE},
        {DSD_KEY_INVERT, DSD_APP_CMD_INVERT_TOGGLE},
        {DSD_KEY_MOD_TOGGLE, DSD_APP_CMD_MOD_TOGGLE},
        {DSD_KEY_MOD_P2, DSD_APP_CMD_MOD_P2_TOGGLE},
        {DSD_KEY_DMR_RESET, DSD_APP_CMD_DMR_RESET},
        {DSD_KEY_TRUNK_WLIST, DSD_APP_CMD_TRUNK_WLIST_TOGGLE},
        {DSD_KEY_TRUNK_PRIV, DSD_APP_CMD_TRUNK_PRIV_TOGGLE},
        {DSD_KEY_TRUNK_DATA, DSD_APP_CMD_TRUNK_DATA_TOGGLE},
        {DSD_KEY_TRUNK_ENC, DSD_APP_CMD_TRUNK_ENC_TOGGLE},
        {DSD_KEY_TRUNK_GROUP, DSD_APP_CMD_TRUNK_GROUP_TOGGLE},
        {DSD_KEY_PROVOICE_ESK, DSD_APP_CMD_PROVOICE_ESK_TOGGLE},
        {DSD_KEY_PROVOICE_MODE, DSD_APP_CMD_PROVOICE_MODE_TOGGLE},
        {DSD_KEY_TCP_AUDIO, DSD_APP_CMD_TCP_CONNECT_AUDIO},
        {DSD_KEY_RIGCTL_CONN, DSD_APP_CMD_RIGCTL_CONNECT},
        {DSD_KEY_RETURN_CC, DSD_APP_CMD_RETURN_CC},
        {DSD_KEY_CHANNEL_CYCLE, DSD_APP_CMD_CHANNEL_CYCLE},
        {DSD_KEY_CHANNEL_PREV, DSD_APP_CMD_CHANNEL_CYCLE_PREV},
        {DSD_KEY_SYMCAP_SAVE, DSD_APP_CMD_SYMCAP_SAVE},
        {DSD_KEY_SYMCAP_STOP, DSD_APP_CMD_SYMCAP_STOP},
        {DSD_KEY_REPLAY_LAST, DSD_APP_CMD_REPLAY_LAST},
        {DSD_KEY_WAV_START, DSD_APP_CMD_WAV_START},
        {DSD_KEY_WAV_STOP, DSD_APP_CMD_WAV_STOP},
        {DSD_KEY_STOP_PLAYBACK, DSD_APP_CMD_STOP_PLAYBACK},
        {DSD_KEY_QUIT, DSD_APP_CMD_QUIT},
        {DSD_KEY_FORCE_PRIV, DSD_APP_CMD_FORCE_PRIV_TOGGLE},
        {DSD_KEY_FORCE_RC4, DSD_APP_CMD_FORCE_RC4_TOGGLE},
        {DSD_KEY_SIM_NOCAR, DSD_APP_CMD_SIM_NOCAR},
    };

    for (size_t i = 0; i < (sizeof(map) / sizeof(map[0])); i++) {
        if (map[i].key != c) {
            continue;
        }
        (void)dsd_app_command_action(map[i].cmd);
        return 1;
    }
    return 0;
}

static int DSD_ATTR_USED
ncurses_handle_escape_or_history(const dsd_opts* opts, const dsd_state* state, int c) {
    (void)opts;
    (void)state;
    if (c == DSD_KEY_ESC) {
        ncurses_drain_escape_sequence();
        return 1;
    }
    if (c == DSD_KEY_HISTORY) {
        (void)dsd_app_frontend_history_cycle_mode();
        dsd_telemetry_request_redraw();
        return 1;
    }
    return 0;
}

static int DSD_ATTR_USED
ncurses_handle_delta_keys(const dsd_opts* opts, const dsd_state* state, int c) {
    (void)opts;
    (void)state;
    switch (c) {
        case DSD_KEY_GAIN_PLUS: (void)dsd_app_command_set_i32(DSD_APP_CMD_GAIN_DELTA, +1); return 1;
        case DSD_KEY_GAIN_MINUS: (void)dsd_app_command_set_i32(DSD_APP_CMD_GAIN_DELTA, -1); return 1;
        case DSD_KEY_AGAIN_PLUS: (void)dsd_app_command_set_i32(DSD_APP_CMD_AGAIN_DELTA, +1); return 1;
        case DSD_KEY_AGAIN_MINUS: (void)dsd_app_command_set_i32(DSD_APP_CMD_AGAIN_DELTA, -1); return 1;
        case DSD_KEY_CONST_GATE_DEC: (void)dsd_app_command_set_float(DSD_APP_CMD_CONST_GATE_DELTA, -0.02f); return 1;
        case DSD_KEY_CONST_GATE_INC: (void)dsd_app_command_set_float(DSD_APP_CMD_CONST_GATE_DELTA, +0.02f); return 1;
        case DSD_KEY_PPM_UP: (void)dsd_app_command_set_i32(DSD_APP_CMD_PPM_DELTA, +1); return 1;
        case DSD_KEY_PPM_DOWN: (void)dsd_app_command_set_i32(DSD_APP_CMD_PPM_DELTA, -1); return 1;
#ifdef USE_RADIO
        case DSD_KEY_SPEC_DEC: {
            dsd_frontend_metrics metrics;
            (void)dsd_app_frontend_get_metrics_for_snapshot(opts, state, &metrics, 0U);
            (void)dsd_app_command_set_i32(DSD_APP_CMD_SPEC_SIZE_DELTA, -(metrics.spectrum_size / 2));
            return 1;
        }
        case DSD_KEY_SPEC_INC: {
            dsd_frontend_metrics metrics;
            (void)dsd_app_frontend_get_metrics_for_snapshot(opts, state, &metrics, 0U);
            (void)dsd_app_command_set_i32(DSD_APP_CMD_SPEC_SIZE_DELTA, +metrics.spectrum_size);
            return 1;
        }
#endif
        default: return 0;
    }
}

static int DSD_ATTR_USED
ncurses_handle_tg_hold_keys(const dsd_opts* opts, const dsd_state* state, int c) {
    if (c != DSD_KEY_TG_HOLD1 && c != DSD_KEY_TG_HOLD2) {
        return 0;
    }
    uint32_t tg = ncurses_resolve_tg_hold_target(opts, state, c == DSD_KEY_TG_HOLD2);
    /* 0 is a release only while a hold is shown: with nothing to hold the key sends nothing, so it can never clear a
       hold another frontend has queued that this snapshot does not show yet. */
    if (tg == 0U && state->tg_hold == 0U) {
        return 1;
    }
    (void)dsd_app_command_set_u32(DSD_APP_CMD_TG_HOLD_SET, tg);
    return 1;
}

/* '=', and its Windows (PDCurses) aliases: Shift+keypad Enter has a code of its own, and Shift+Enter arrives as Enter
   with the Shift modifier, which PDCurses reports for the key getch() returned last. ncurses has neither (a terminal
   sends Shift+Enter as Enter, or as an escape sequence), so the aliases exist only where curses.h defines them. */
static int
ncurses_key_opens_tune(int c) {
    if (c == DSD_KEY_TUNE) {
        return 1;
    }
#ifdef PADENTER
    if (c == SHF_PADENTER) {
        return 1;
    }
#endif
#if defined(PDC_KEY_MODIFIER_SHIFT)
    if ((c == '\n' || c == '\r') && (PDC_get_key_modifiers() & PDC_KEY_MODIFIER_SHIFT) != 0) {
        return 1;
    }
#endif
    return 0;
}

/* '=' opens the frequency entry alone over the main screen (issue #671); act_freq_key() decides from the published
   snapshots whether this input can be tuned, and says why not where it cannot. Not gated on the M17 encoder, which
   only takes plain Enter. */
static int
ncurses_handle_tune_key(const dsd_opts* opts, const dsd_state* state, int c) {
    if (!ncurses_key_opens_tune(c)) {
        return 0;
    }
    ui_menu_open_modal_async(opts, state, act_freq_key);
    return 1;
}

/* '#' opens the Scan lists modal alone over the main screen (issue #697); act_scan_lists() decides from the published
   snapshots whether the trunk scan has lists to switch, and says why not where it has none. */
static int
ncurses_handle_scan_lists_key(const dsd_opts* opts, const dsd_state* state, int c) {
    if (c != DSD_KEY_SCAN_LISTS) {
        return 0;
    }
    ui_menu_open_modal_async(opts, state, act_scan_lists);
    return 1;
}

static int DSD_ATTR_USED
ncurses_handle_encoder_and_lockout_keys(const dsd_opts* opts, const dsd_state* state, int c) {
    if (c == DSD_KEY_EH_TOGGLE) {
        (void)dsd_app_command_action(opts->m17encoder == 1 ? DSD_APP_CMD_M17_TX_TOGGLE : DSD_APP_CMD_EH_TOGGLE_SLOT);
        return 1;
    }
    if (c == DSD_KEY_LOCKOUT_SLOT1 || c == DSD_KEY_LOCKOUT_SLOT2) {
        ui_shown_lockout((uint8_t)((c == DSD_KEY_LOCKOUT_SLOT2) ? 1 : 0));
        return 1;
    }
    if (c == DSD_KEY_SCAN_HOLD || c == DSD_KEY_SCAN_AVOID) {
        ui_shown_scan_action(c == DSD_KEY_SCAN_HOLD ? DSD_APP_CMD_SCAN_HOLD_TOGGLE : DSD_APP_CMD_SCAN_AVOID);
        return 1;
    }
    if (ui_key_is_enter(c)) {
        if (opts->m17encoder == 0) {
            ui_menu_open_async(opts, state);
        }
        return 1;
    }
    return 0;
}

uint8_t
dsd_terminal_handle_input(const dsd_opts* opts, const dsd_state* state, int c) {

    /* Nothing published yet (runtime start publishes before the UI thread exists, so practically never): no key reads
       the decoder's live structs instead, and Quit still quits. */
    if (!opts || !state) {
        if (c == DSD_KEY_QUIT) {
            (void)dsd_app_command_action(DSD_APP_CMD_QUIT);
        }
        return 1;
    }

    // If the nonblocking menu overlay is open, route keys to it first.
    if (ui_menu_is_open()) {
        if (c == -1) {
            return 1;
        }
        return (uint8_t)(ui_menu_handle_key(c, opts, state) || ui_menu_is_open());
    }

    if (ncurses_handle_escape_or_history(opts, state, c)) {
        return 1;
    }
    if (ncurses_handle_tg_hold_keys(opts, state, c)) {
        return 1;
    }
    if (ncurses_handle_delta_keys(opts, state, c)) {
        return 1;
    }
    if (ncurses_handle_tune_key(opts, state, c)) {
        return 1;
    }
    if (ncurses_handle_scan_lists_key(opts, state, c)) {
        return 1;
    }
    if (ncurses_handle_encoder_and_lockout_keys(opts, state, c)) {
        return 1;
    }
    (void)ncurses_try_post_simple_cmd(c);
    return 1;
}
