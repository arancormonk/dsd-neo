// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Starts the desktop window's program and stands in for it until it ends.
 *
 * The two agree on one word, said once over a pipe the window's program inherits (`--launched=<descriptor>`, on Windows
 * `--launched=<pipe>,<semaphore>`; apps/dsd-gui/launch_word.h):
 *  - `open`: the window has the saved data and is about to load. From here the start is the window's, also if it fails.
 *  - `raised`: a window was open already and comes forward.
 *  - `busy`: another has the saved data, or it cannot be used. The user has been told.
 * A program that ends without a word could not show a window here, so nothing has been read or written.
 */

#ifndef DSD_NEO_APPS_DSD_CLI_LAUNCH_WINDOW_H_
#define DSD_NEO_APPS_DSD_CLI_LAUNCH_WINDOW_H_

#ifdef __cplusplus
extern "C" {
#endif

/** The argument that names the pipe to the window's program. Not for users. */
#define DSD_LAUNCH_WORD_OPTION "--launched="

typedef enum {
    DSD_WINDOW_DONE = 0,   /**< It opened, or another start's window did, or the user stopped it. */
    DSD_WINDOW_NO_PROGRAM, /**< This installation has no window. */
    DSD_WINDOW_NO_SCREEN,  /**< This session shows no windows. */
    DSD_WINDOW_FAILED,     /**< Its program ended without a word, or could not be started. */
} dsd_window_result;

/**
 * @brief Open the window and wait for its end, where there is one to wait for.
 *
 * Signals that ask dsd-neo to end are passed on to it meanwhile. On Windows it does not wait once the window is open:
 * the console the start may have made then closes.
 *
 * @param argv0   The program's own first argument, for systems that cannot say which file runs.
 * @param exit_rc On DSD_WINDOW_DONE, what dsd-neo is to exit with.
 */
dsd_window_result dsd_launch_window(const char* argv0, int* exit_rc);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_APPS_DSD_CLI_LAUNCH_WINDOW_H_ */
