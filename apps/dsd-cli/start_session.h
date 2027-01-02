// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/** @file
 * @brief A session on something that was chosen from the list: asked for by an option (start_options.h) or by a number
 * (start_prompt.h), and started without a command line of its own. */

#ifndef DSD_NEO_APPS_DSD_CLI_START_SESSION_H_
#define DSD_NEO_APPS_DSD_CLI_START_SESSION_H_

#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/state_fwd.h>

#include "launch_rule.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct dsd_start_session dsd_start_session;

/** What a program does about the library that the programs of a user share. main.c alone knows which. */
typedef enum {
    DSD_CLI_LIBRARY_OFF = 0,      /**< nothing: no start of it, and the three options are unknown */
    DSD_CLI_LIBRARY_ON = 1,       /**< works on it, and makes the first one where it may */
    DSD_CLI_LIBRARY_NO_FIRST = 2, /**< works on one that is there or was there, and makes no first one */
} dsd_cli_library;

/**
 * @brief What the library and its list have to do with this start, before the decoder's own command line is read.
 *
 * Nothing at all with DSD_CLI_LIBRARY_OFF: the three options are unknown to the command line then. Else the start of the
 * library comes first (dsd_app_library_start_terminal()), but not for a line that is refused or ends by itself
 * (dsd_runtime_read_start()). A first library is made only for a plain line (dsd_launch_is_plain()) where somebody is
 * there; any other only joins one.
 *
 * On the library the list is shown where the setup would ask its questions, when it has something in it, and for
 * `--systems`. What the user was not told yet stands above the first question, the list's or the setup's. Without a
 * library the three options say why there is no list, and everything else goes on as it was typed.
 *
 * @param chosen Receives what was chosen, for dsd_start_session_end(); NULL when the command line goes on as it is.
 * @param exit_rc Receives what to exit with.
 * @return Whether that was all.
 */
int dsd_start_session_choose(int argc, char** argv, const dsd_launch_facts* facts, dsd_cli_library library,
                             dsd_start_session** chosen, int* exit_rc);

/** @brief The bootstrap of @p chosen, once; as dsd_runtime_bootstrap(). Why it cannot start is said. After this
 * dsd_cli_frontend_run() runs it: the library notes the start then, and the storage limit is kept. */
int dsd_start_session_bootstrap(dsd_start_session* chosen, dsd_opts* opts, dsd_state* state, int* exit_rc);

/** @brief After the run, or instead of one: gives everything back, with one more look at the storage limit. NULL is
 * nothing. */
void dsd_start_session_end(dsd_start_session* chosen);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_APPS_DSD_CLI_START_SESSION_H_ */
