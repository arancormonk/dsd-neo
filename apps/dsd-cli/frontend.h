// SPDX-License-Identifier: ISC
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#ifndef DSD_NEO_APPS_DSD_CLI_FRONTEND_H_
#define DSD_NEO_APPS_DSD_CLI_FRONTEND_H_

#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/state_fwd.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Called on the decoder thread once the session's input is open, before the first of it is decoded. With -r, which
 * opens its files one by one, before the first of them: that one may not be there. */
typedef void (*dsd_cli_started_fn)(const dsd_opts* opts, void* user);

/** @brief Has @p started called by the next dsd_cli_frontend_run() once its frontends run too; NULL for nobody. */
void dsd_cli_frontend_on_start(dsd_cli_started_fn started, void* user);

/** @brief Has @p opened called by the next dsd_cli_frontend_run() before its frontends start, while what it says is still
 * to be seen. One of them can fail after that, and then the session does not run. NULL for nobody. */
void dsd_cli_frontend_on_open(dsd_cli_started_fn opened, void* user);

int dsd_cli_frontend_run(dsd_opts* opts, dsd_state* state);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_APPS_DSD_CLI_FRONTEND_H_ */
