// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2025 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */
/*
 * ncurses_init.c
 * ncurses initialization and cleanup
 */

#include <curses.h>
#include <dsd-neo/core/constants.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/platform/console_line.h>
#include <dsd-neo/platform/curses_compat.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/unicode.h>
#include <dsd-neo/ui/ncurses.h>
#include <stdio.h>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/state_fwd.h"

/* When ncurses UI is active, we temporarily suppress stderr to avoid stdio
 * mixed with the curses screen. Keep track so we can restore on close. */
static int s_stderr_suppressed = 0;
static int s_saved_stderr_fd = -1;
/* The terminal's stderr line state while stderr goes to the null device. */
static dsd_console_line_state s_saved_line_state = DSD_CONSOLE_LINE_CLOSED;

/* dsd_console_redirect() callback: points stderr's descriptor at *(const int*)ctx. */
static int
stderr_to_fd(const void* ctx) {
    const int fd = *(const int*)ctx;
    return dsd_dup2(fd, dsd_fileno(stderr)) < 0 ? -1 : 0;
}

/* Point stderr at the null device, keeping a backup of the terminal's descriptor and its line state for the close. */
static void
suppress_stderr(void) {
    int backup_fd = dsd_dup(dsd_fileno(stderr));
    if (backup_fd < 0) {
        return;
    }
    FILE* devnull = dsd_fopen_private(dsd_null_device(), "w");
    int devnull_fd = devnull ? dsd_fileno(devnull) : -1;
    // The flush, the descriptor change and the line state change as one step, so no print from another thread lands
    // between them.
    if (devnull_fd >= 0
        && dsd_console_redirect(stderr_to_fd, &devnull_fd, DSD_CONSOLE_LINE_CLOSED, &s_saved_line_state) == 0) {
        s_saved_stderr_fd = backup_fd;
        s_stderr_suppressed = 1;
    } else {
        // No null device, or stderr could not be pointed at it: stderr stays as it was.
        dsd_close(backup_fd);
    }
    if (devnull) {
        fclose(devnull);
    }
}

void
dsd_terminal_open(const dsd_opts* opts, dsd_state* state) {

    UNUSED(state);

    // Warn on the normal screen, before curses takes over or stderr is suppressed.
    if (opts && opts->payload && !s_stderr_suppressed && dsd_isatty(dsd_fileno(stderr))) {
        LOG_WARN("MBE/PDU payload logging (-Z) is enabled, but the terminal frontend suppresses stderr; "
                 "re-run with 2> console_log.txt to capture payload output.\n");
        fflush(stderr);
    }

    // menu overlays are nonblocking and do not gate demod processing
    dsd_unicode_init_locale();
    initscr(); // Initialize NCURSES screen window
    // Improve ESC-key responsiveness and UI ergonomics
    dsd_curses_set_escdelay(25);
    curs_set(0); // hide cursor in main UI (menus will show it when needed)
    timeout(0);  // non-blocking input on stdscr; menus use nonblocking wtimeout
    start_color();
    // Ensure special keys (arrows, keypad Enter) are decoded as KEY_* constants
    keypad(stdscr, TRUE);

    if (has_colors()) {
        // Respect terminal themes: use default colors when supported
        use_default_colors();
        assume_default_colors(-1, -1);
#ifdef PRETTY_COLORS
        init_pair(1, COLOR_YELLOW, COLOR_BLACK);  // Yellow/Amber for frame sync/control channel, NV style
        init_pair(2, COLOR_RED, COLOR_BLACK);     // Red for Terminated Calls
        init_pair(3, COLOR_GREEN, COLOR_BLACK);   // Green for Active Calls
        init_pair(4, COLOR_CYAN, COLOR_BLACK);    // Cyan for Site Extra and Patches
        init_pair(5, COLOR_MAGENTA, COLOR_BLACK); // Magenta for no frame sync/signal
        init_pair(6, COLOR_WHITE, COLOR_BLACK);   // White Card Color Scheme
        init_pair(7, COLOR_BLUE, COLOR_BLACK);    // Blue on Black
        init_pair(8, COLOR_BLACK, COLOR_WHITE);   // Black on White
        init_pair(9, COLOR_RED, COLOR_WHITE);     // Red on White
        init_pair(10, COLOR_BLUE, COLOR_WHITE);   // Blue on White
        /* Quality bands for RTL spectrum visualizers */
        init_pair(11, COLOR_GREEN, COLOR_BLACK);  // good/high
        init_pair(12, COLOR_YELLOW, COLOR_BLACK); // moderate/mid
        init_pair(13, COLOR_RED, COLOR_BLACK);    // poor/low
        init_pair(14, COLOR_YELLOW, COLOR_BLACK); // DSP status (explicit yellow)
        /* IDEN color palette (per-bandplan); 8 slots, wrap IDEN nibble modulo 8 */
        init_pair(21, COLOR_YELLOW, COLOR_BLACK);
        init_pair(22, COLOR_GREEN, COLOR_BLACK);
        init_pair(23, COLOR_CYAN, COLOR_BLACK);
        init_pair(24, COLOR_MAGENTA, COLOR_BLACK);
        init_pair(25, COLOR_BLUE, COLOR_BLACK);
        init_pair(26, COLOR_WHITE, COLOR_BLACK);
        init_pair(27, COLOR_RED, COLOR_BLACK);
        init_pair(28, COLOR_BLACK, COLOR_WHITE); /* high contrast alt */
#else
        init_pair(1, COLOR_WHITE, COLOR_BLACK);  // White Card Color Scheme
        init_pair(2, COLOR_WHITE, COLOR_BLACK);  // White Card Color Scheme
        init_pair(3, COLOR_WHITE, COLOR_BLACK);  // White Card Color Scheme
        init_pair(4, COLOR_WHITE, COLOR_BLACK);  // White Card Color Scheme
        init_pair(5, COLOR_WHITE, COLOR_BLACK);  // White Card Color Scheme
        init_pair(6, COLOR_WHITE, COLOR_BLACK);  // White Card Color Scheme
        init_pair(7, COLOR_WHITE, COLOR_BLACK);  // White Card Color Scheme
        init_pair(8, COLOR_BLACK, COLOR_WHITE);  // White Card Color Scheme
        init_pair(9, COLOR_BLACK, COLOR_WHITE);  // White Card Color Scheme
        init_pair(10, COLOR_BLACK, COLOR_WHITE); // White Card Color Scheme
        init_pair(11, COLOR_WHITE, COLOR_BLACK); // fallback
        init_pair(12, COLOR_WHITE, COLOR_BLACK);
        init_pair(13, COLOR_WHITE, COLOR_BLACK);
        init_pair(14, COLOR_YELLOW, COLOR_BLACK); // DSP status stays yellow even on white card scheme
        /* IDEN color palette fallback */
        for (int p = 21; p <= 28; p++) {
            init_pair(p, COLOR_WHITE, COLOR_BLACK);
        }
#endif
    }

    noecho();
    cbreak();
    // When ncurses UI is active, suppress direct stderr logging to prevent
    // screen corruption from background fprintf calls in protocol paths.
    // This avoids mixed ncurses/stdio output overwriting the UI until resize.
    // However, if stderr has already been redirected (not a TTY), honor that
    // redirect so users can capture logs with e.g. 2>log.txt.
    if (!s_stderr_suppressed && dsd_isatty(dsd_fileno(stderr))) {
        suppress_stderr();
    }
}

void
dsd_terminal_close(void) {
    // Restore stderr so exit-time logs (e.g., ring stats) are visible.
    if (s_stderr_suppressed && s_saved_stderr_fd >= 0) {
        // Back to the terminal with the line state it had. A failed restore keeps the backup for a later close.
        if (dsd_console_redirect(stderr_to_fd, &s_saved_stderr_fd, s_saved_line_state, NULL) == 0) {
            dsd_close(s_saved_stderr_fd);
            s_saved_stderr_fd = -1;
            s_stderr_suppressed = 0;
        }
    }
    endwin();
}
