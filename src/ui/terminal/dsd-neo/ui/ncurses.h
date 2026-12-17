// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2025 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Terminal UI lifecycle, rendering, and input entry points.
 *
 * Declares the terminal UI entry points implemented in `src/ui/terminal/`.
 */

#ifndef DSD_NEO_INCLUDE_DSD_NEO_UI_NCURSES_H_
#define DSD_NEO_INCLUDE_DSD_NEO_UI_NCURSES_H_

#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/state_fwd.h>

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* What opening the terminal came to. NONE is the UI thread's own answer when the frontend is not the terminal (nothing
   was opened); dsd_terminal_open() itself returns OPENED or FAILED. Only OPENED is closed. */
typedef enum {
    DSD_TERMINAL_OPEN_FAILED = -1,
    DSD_TERMINAL_OPEN_NONE = 0,
    DSD_TERMINAL_OPEN_OPENED = 1,
} dsd_terminal_open_result;

/* Opens the curses screen on stdout/stdin, on the thread that draws it. A terminal curses cannot set up (an unknown
   TERM) returns FAILED with nothing changed, where initscr() would end the process. A second open while the screen is
   open keeps it and returns OPENED. */
dsd_terminal_open_result dsd_terminal_open(const dsd_opts* opts, dsd_state* state);
void dsd_terminal_render(dsd_opts* opts, dsd_state* state);
/* Restores stderr, ends the screen and frees it, then shows the errors stderr hid; closing again, or with nothing open,
   ends nothing. */
void dsd_terminal_close(void);
/* Which screen is open: 0 before the first open, then one more at each open that makes a new screen. State tied to a
   screen (colour pairs, which delscreen() frees with it) is set up again when this changes. UI thread only. */
unsigned dsd_terminal_screen_generation(void);

/* A main-screen key, on the frame's published snapshot pair (issue #672, B9). Before the first publication (NULL
   @p state) only Quit is handled. */
uint8_t dsd_terminal_handle_input(const dsd_opts* opts, const dsd_state* state, int c);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_INCLUDE_DSD_NEO_UI_NCURSES_H_ */
