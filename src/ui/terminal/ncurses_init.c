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
#include <errno.h>
#include <stdio.h>
#ifndef DSD_USE_PDCURSES
#include <term.h>
#endif
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/state_fwd.h"

/*
 * newterm() rather than initscr(): ncurses' initscr() ends the whole process when the terminal cannot be set up (an
 * unknown TERM), from the UI thread, skipping the engine's cleanup, where newterm() returns NULL and lets the start
 * fail. The screen is kept for the close's delscreen(), on the same thread.
 *
 * PDCurses (Windows) implements newterm() by calling initscr(), which still ends the process on a console it cannot
 * set up (redirected input, a console too small, an allocation failure). That happens in the frontend's start, before
 * the run decodes anything, but the engine's cleanup is skipped there.
 */
static SCREEN* s_screen = NULL;
/* Whether the open screen's curses sets the terminal's modes through stderr (stdout was not a terminal at the open). */
static int s_modes_through_stderr = 0;
/* dsd_terminal_screen_generation(): moved at each new screen. */
static unsigned s_screen_generation = 0U;

unsigned
dsd_terminal_screen_generation(void) {
    return s_screen_generation;
}

/*
 * Whether curses knows the terminal TERM names, asked before newterm(): ncurses' newterm() does not free the screen it
 * prepared when it cannot set the terminal up (a leak at every failed start), where setupterm() frees what it read.
 * The description it loaded is released again; newterm() loads its own. A hard-copy terminal (err 1 with ERR) is the
 * one refusal that leaves its description installed, so a failed probe releases whatever it installed too. PDCurses
 * has no terminal types to ask about.
 */
static int
terminal_type_known(void) {
#ifdef DSD_USE_PDCURSES
    return 1;
#else
    const TERMINAL* const before = cur_term;
    int err = 0;
    if (setupterm(NULL, dsd_fileno(stdout), &err) != OK) {
        if (cur_term != NULL && cur_term != before) {
            (void)del_curterm(cur_term);
        }
        if (err == 1) {
            LOG_ERROR("Cannot open the terminal UI: TERM names a hard-copy terminal type, which cannot show it; set "
                      "TERM to your terminal's type, or use --frontend none\n");
        } else if (err == 0) {
            /* No entry, or a generic one (the gn capability, TERM=unknown): neither describes a screen. */
            LOG_ERROR("Cannot open the terminal UI: TERM names no usable terminal description; set TERM to your "
                      "terminal's type, or use --frontend none\n");
        } else {
            LOG_ERROR(
                "Cannot open the terminal UI: TERM is not set, or the terminfo database cannot be read; set TERM, "
                "or use --frontend none\n");
        }
        return 0;
    }
    (void)del_curterm(cur_term);
    return 1;
#endif
}

/* When ncurses UI is active, we temporarily suppress stderr to avoid stdio
 * mixed with the curses screen. Keep track so we can restore on close. */
static int s_stderr_suppressed = 0;
static int s_saved_stderr_fd = -1;
/* The terminal's stderr line state while stderr goes to the null device. */
static dsd_console_line_state s_saved_line_state = DSD_CONSOLE_LINE_CLOSED;

/* The errno value of the last stderr_to_fd() that failed, read once the console lock is released. */
static int s_stderr_change_errno = 0;

/* dsd_console_redirect() callback: points stderr's descriptor at *(const int*)ctx. */
static int
stderr_to_fd(const void* ctx) {
    const int fd = *(const int*)ctx;
    if (dsd_dup2(fd, dsd_fileno(stderr)) < 0) {
        s_stderr_change_errno = errno;
        return -1;
    }
    return 0;
}

/* What the close prints before the errors logged while stderr was hidden (issue #1023). */
static const char k_hidden_errors_header[] = "NOTICE: Messages written while the terminal UI hid the console:\n";

/* Point stderr at the null device, keeping a backup of the terminal's descriptor and its line state for the close.
   Errors logged from then on are also kept, so the close shows what the null device swallowed (a short run's start
   failures in particular): the console starts keeping them in the same step as the switch (dsd_console_hide()), so
   none falls between, and if stderr stays as it was nothing is kept. */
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
    if (devnull_fd >= 0 && dsd_console_hide(stderr_to_fd, &devnull_fd, &s_saved_line_state) == 0) {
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

/* Whether curses sets the terminal's modes through stderr: ncurses' setupterm() falls back to descriptor 2 when stdout
   is not a terminal, so stderr must reach the terminal while the modes are set and when endwin() puts them back. */
static int
curses_modes_through_stderr(void) {
    return !dsd_isatty(dsd_fileno(stdout));
}

/* Hide stderr while the UI runs, unless it is already redirected (not a TTY): that redirect is honoured, so a user
   can capture logs with 2>log.txt. */
static void
hide_stderr_on_a_terminal(void) {
    if (!s_stderr_suppressed && dsd_isatty(dsd_fileno(stderr))) {
        suppress_stderr();
    }
}

static void
init_color_pairs(void) {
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
}

dsd_terminal_open_result
dsd_terminal_open(const dsd_opts* opts, dsd_state* state) {

    UNUSED(state);

    if (s_screen != NULL) {
        return DSD_TERMINAL_OPEN_OPENED;
    }

    // Warn on the normal screen, before curses takes over or stderr is suppressed.
    if (opts && opts->payload && !s_stderr_suppressed && dsd_isatty(dsd_fileno(stderr))) {
        LOG_WARN("MBE/PDU payload logging (-Z) is enabled, but the terminal frontend suppresses stderr; "
                 "re-run with 2> console_log.txt to capture payload output.\n");
        fflush(stderr);
    }

    // menu overlays are nonblocking and do not gate demod processing
    dsd_unicode_init_locale();
    // TERM from the environment, as initscr() reads it.
    if (!terminal_type_known()) {
        return DSD_TERMINAL_OPEN_FAILED;
    }
    s_screen = newterm(NULL, stdout, stdin);
    if (s_screen == NULL) {
        LOG_ERROR("Cannot open the terminal UI: curses could not set it up; use --frontend none\n");
        return DSD_TERMINAL_OPEN_FAILED;
    }
    /* stderr is hidden once the screen exists (the reasons above stay visible) and, when curses draws on this terminal,
       before the first call that draws (curs_set() already enters an xterm's alternate screen): an error another
       thread logs from then on is kept and shown at the close instead of landing on the alternate screen, which the
       close discards (issue #1023). When stdout is redirected, curses sets the terminal's modes through stderr instead,
       so stderr is hidden only after the set-up, as the screen does not go to this terminal then. */
    const int modes_through_stderr = curses_modes_through_stderr();
    s_modes_through_stderr = modes_through_stderr;
    if (!modes_through_stderr) {
        hide_stderr_on_a_terminal();
    }
    (void)set_term(s_screen);
    s_screen_generation++;
    def_prog_mode(); // as initscr() does after its newterm()
    // Improve ESC-key responsiveness and UI ergonomics
    dsd_curses_set_escdelay(25);
    curs_set(0); // hide cursor in main UI (menus will show it when needed)
    timeout(0);  // non-blocking input on stdscr; menus use nonblocking wtimeout
    start_color();
    // Ensure special keys (arrows, keypad Enter) are decoded as KEY_* constants
    keypad(stdscr, TRUE);

    init_color_pairs();

    noecho();
    cbreak();
    if (modes_through_stderr) {
        hide_stderr_on_a_terminal();
    }
    return DSD_TERMINAL_OPEN_OPENED;
}

/* Point stderr back at the terminal with the line state it had; errors logged from then on reach it at once
   (dsd_console_show()). An interrupted restore is tried again. 0 when stderr is back (or was never hidden), -1 when it
   is still hidden: the backup and the kept errors stay for a later close. */
static int
restore_stderr(void) {
    if (!s_stderr_suppressed || s_saved_stderr_fd < 0) {
        return 0;
    }
    for (int attempt = 0; attempt < 8; attempt++) {
        s_stderr_change_errno = 0;
        if (dsd_console_show(stderr_to_fd, &s_saved_stderr_fd, s_saved_line_state) == 0) {
            dsd_close(s_saved_stderr_fd);
            s_saved_stderr_fd = -1;
            s_stderr_suppressed = 0;
            return 0;
        }
        if (s_stderr_change_errno != EINTR) {
            break;
        }
    }
    return -1;
}

void
dsd_terminal_close(void) {
    /* With stdout redirected, curses puts the terminal's modes back through stderr at endwin(), so stderr comes back
       first; if it cannot, the screen is kept (endwin() would restore nothing, and delscreen() would drop the modes
       it saved) for a later close, with the errors it hid. Otherwise stderr stays hidden, and errors kept, through
       endwin(): an xterm-like terminal leaves its alternate screen there, which takes along what was written to it. */
    if (s_screen != NULL && s_modes_through_stderr && restore_stderr() != 0) {
        return;
    }
    if (s_screen != NULL) {
        endwin();
        delscreen(s_screen);
        s_screen = NULL;
    }
    // Restore stderr so exit-time logs (e.g., ring stats) are visible.
    (void)restore_stderr();
    /* The errors stderr hid, once, after the screen ended (nothing while stderr is still hidden). */
    dsd_console_write_kept(k_hidden_errors_header);
}
