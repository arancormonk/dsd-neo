// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief What the terminal shows on the screen now, for the keys and menu rows that act on it (issue #1086).
 *
 * A frame takes its snapshots before it reads a key, and draws them after, or not at all when no redraw is due. The
 * snapshots a key handler gets can therefore already hold a call or a channel the screen does not show yet, so the keys
 * that act on the call on a slot, or on the channel on air, name the ones last drawn.
 *
 * UI thread only.
 */

#ifndef DSD_NEO_SRC_UI_TERMINAL_UI_SHOWN_H_
#define DSD_NEO_SRC_UI_TERMINAL_UI_SHOWN_H_

#include <dsd-neo/app_control/commands.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/state_fwd.h>
#include <stdint.h>

/** What one screen showed. */
typedef struct {
    dsd_app_call_action_payload lockout[2];
    dsd_app_scan_action_payload scan;
} ui_shown;

/** The main display was drawn from this pair: the calls, the channel on air and the settings are what it shows. */
void ui_shown_note_screen(const dsd_opts* opts, const dsd_state* state);

/** The menu alone was drawn from this pair, over a display drawn earlier: the settings its rows show (whether lockouts
 * are saved, the scan's hold) are this pair's, the calls and the channel stay the display's. */
void ui_shown_note_menu(const dsd_opts* opts, const dsd_state* state);

/** What is on the screen now, to keep with a key that was typed at it and is handled after the next draw. */
void ui_shown_now(ui_shown* out);

/** The key handled next was typed at @p at; NULL: at what is on the screen now. */
void ui_shown_key_typed_at(const ui_shown* at);

/** Nothing is on the screen: until the next draw the keys name no call and no channel. */
void ui_shown_forget(void);

/** Lock out the talkgroup shown on @p slot (0 or 1). */
void ui_shown_lockout(uint8_t slot);

/** DSD_APP_CMD_SCAN_HOLD_TOGGLE or DSD_APP_CMD_SCAN_AVOID for the channel shown on air. */
void ui_shown_scan_action(int cmd_id);

#endif /* DSD_NEO_SRC_UI_TERMINAL_UI_SHOWN_H_ */
