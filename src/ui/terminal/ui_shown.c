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

typedef struct {
    dsd_app_call_action_payload lockout[2];
    dsd_app_scan_action_payload scan;
} ui_shown;

/* What the last draws put on the screen, and what the key being handled was typed at. */
static ui_shown g_drawn = {.scan = {.on_air = {.kind = DSD_APP_SCAN_AVOID_KIND_UNKNOWN}, .hold = 1U}};
static ui_shown g_shown = {.scan = {.on_air = {.kind = DSD_APP_SCAN_AVOID_KIND_UNKNOWN}, .hold = 1U}};

void
ui_shown_note_screen(const dsd_opts* opts, const dsd_state* state) {
    for (uint8_t slot = 0U; slot < 2U; slot++) {
        dsd_app_shown_call_action(opts, state, slot, DSD_APP_CMD_LOCKOUT_SLOT, &g_drawn.lockout[slot]);
    }
    dsd_app_shown_scan_action(opts, state, &g_drawn.scan);
}

void
ui_shown_note_menu(const dsd_opts* opts, const dsd_state* state) {
    dsd_app_call_action_payload call;
    dsd_app_shown_call_action(opts, state, 0U, DSD_APP_CMD_LOCKOUT_SLOT, &call);
    g_drawn.lockout[0].persist = call.persist;
    g_drawn.lockout[1].persist = call.persist;
    dsd_app_scan_action_payload scan;
    dsd_app_shown_scan_action(opts, state, &scan);
    g_drawn.scan.hold = scan.hold;
    g_drawn.scan.entry_seq = scan.entry_seq;
}

void
ui_shown_menu_opened(void) {
    const dsd_app_scan_action_payload scan = g_drawn.scan;
    const uint8_t persist = g_drawn.lockout[0].persist;
    g_drawn = g_shown;
    g_drawn.lockout[0].persist = persist;
    g_drawn.lockout[1].persist = persist;
    g_drawn.scan.hold = scan.hold;
    g_drawn.scan.entry_seq = scan.entry_seq;
}

void
ui_shown_settle(void) {
    g_shown = g_drawn;
}

/* No screen: no call, and a hold asked for on a channel no one can name, which is refused; an off would let one go. */
static void
ui_shown_clear(ui_shown* shown) {
    DSD_MEMSET(shown, 0, sizeof *shown);
    shown->scan.on_air.kind = DSD_APP_SCAN_AVOID_KIND_UNKNOWN;
    shown->scan.hold = 1U;
}

void
ui_shown_unknown(void) {
    ui_shown_clear(&g_shown);
}

void
ui_shown_forget(void) {
    ui_shown_clear(&g_drawn);
    g_shown = g_drawn;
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
