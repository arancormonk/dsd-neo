// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * footer.c
 * Footer panel renderer for the ncurses terminal UI
 */

#include <curses.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/ui/menu_core.h>
#include <dsd-neo/ui/panels.h>
#include <dsd-neo/ui/ui_prims.h>
#include <string.h>
#include <time.h>

#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/state_fwd.h"
#include "ui_notice.h"
#include "ui_text.h"

/* Draw @p text as the message of the main screen, with a line below it. */
static void
footer_draw(const char* text) {
#ifdef PRETTY_COLORS
    // Preserve current color pair to avoid forcing default/white after toast
    attr_t saved_attrs = 0;
    short saved_pair = 0;
    attr_get(&saved_attrs, &saved_pair, NULL);
#endif
    attron(COLOR_PAIR(2));
    printw("| %s\n", text);
    attroff(COLOR_PAIR(2));
    ui_print_hr();
#ifdef PRETTY_COLORS
    // Restore whichever color/attrs were active before the toast
    attr_set(saved_attrs, saved_pair, NULL);
#endif
}

/* Whether all of @p text, @p len bytes, and the line below it have room from where the screen is. */
static int
footer_has_room(const char* text, size_t len) {
    const int cells = (int)strlen("| ") + ui_text_cells(ui_text_unicode_output(), text, len);
    const int rows = COLS > 0 ? (cells / COLS) + 2 : LINES;
    return getcury(stdscr) + rows < LINES;
}

void
ui_panel_footer_status_render(const dsd_opts* opts, dsd_state* state) {
    if (!opts || !state) {
        return;
    }
    // Transient toast message (e.g., mute toggled)
    time_t now = dsd_realtime_time();
    const int has_toast = state->ui_msg[0] != '\0' && state->ui_msg_expire > now;
    const char* notice = ui_notice_text();
    int is_whole = 0;
    if (has_toast) {
        footer_draw(state->ui_msg);
    } else if (state->ui_msg[0] != '\0') {
        // Clear only the UI snapshot copy here. Posting clear commands from the
        // render loop can flood the queue if the demod thread is blocked.
        state->ui_msg[0] = '\0';
        state->ui_msg_expire = 0;
    }
    if (!has_toast && notice != NULL) { /* it can name a folder, which can have any byte */
        char shown[512];
        const size_t len = ui_text_sanitize(ui_text_unicode_output(), notice, strlen(notice), shown, sizeof shown);
        if (footer_has_room(shown, len)) {
            footer_draw(shown);
            is_whole = !ui_menu_is_open();
        }
    }
    ui_notice_drawn(is_whole, dsd_realtime_mono_ns());
}
