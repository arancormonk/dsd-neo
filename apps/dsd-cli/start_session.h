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

/**
 * @brief What the list has to do with this start, before the decoder's own command line is read.
 *
 * Nothing at all while the program does not work on the shared library (dsd_app_library_source()): the three options are
 * unknown to the command line then. With it, the list is shown where the setup would ask its questions, when it has
 * something in it, and for `--systems`.
 *
 * @param chosen Receives what was chosen, for dsd_start_session_end(); NULL when the command line goes on as it is.
 * @param exit_rc Receives what to exit with.
 * @return Whether that was all.
 */
int dsd_start_session_choose(int argc, char** argv, const dsd_launch_facts* facts, dsd_start_session** chosen,
                             int* exit_rc);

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
