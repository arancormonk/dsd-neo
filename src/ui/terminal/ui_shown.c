// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "ui_shown.h"
#include <dsd-neo/app_control/commands.h>
#include <dsd-neo/app_control/shown_action.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state_fwd.h>
#include <stdint.h>

static struct {
    dsd_app_call_action_payload lockout[2];
    dsd_app_scan_action_payload scan;
} g_shown;

void
ui_shown_note_screen(const dsd_opts* opts, const dsd_state* state) {
    for (uint8_t slot = 0U; slot < 2U; slot++) {
        dsd_app_shown_call_action(opts, state, slot, DSD_APP_CMD_LOCKOUT_SLOT, &g_shown.lockout[slot]);
    }
    dsd_app_shown_scan_action(opts, state, &g_shown.scan);
}

void
ui_shown_note_screen_after_input(const dsd_opts* opts, const dsd_state* state, int input_waited) {
    if (!input_waited) {
        ui_shown_note_screen(opts, state);
    }
}

void
ui_shown_note_menu(const dsd_opts* opts, const dsd_state* state) {
    dsd_app_call_action_payload call;
    dsd_app_shown_call_action(opts, state, 0U, DSD_APP_CMD_LOCKOUT_SLOT, &call);
    g_shown.lockout[0].persist = call.persist;
    g_shown.lockout[1].persist = call.persist;
    dsd_app_scan_action_payload scan;
    dsd_app_shown_scan_action(opts, state, &scan);
    g_shown.scan.hold = scan.hold;
    g_shown.scan.entry_seq = scan.entry_seq;
}

void
ui_shown_forget(void) {
    DSD_MEMSET(&g_shown, 0, sizeof g_shown);
    g_shown.lockout[1].slot = 1U;
}

void
ui_shown_lockout(uint8_t slot) {
    dsd_app_call_action_payload shown = g_shown.lockout[slot & 1U];
    shown.slot = slot & 1U;
    (void)dsd_app_command_call_action(DSD_APP_CMD_LOCKOUT_SLOT, &shown);
}

void
ui_shown_scan_action(int cmd_id) {
    (void)dsd_app_command_scan_action(cmd_id, &g_shown.scan);
}
