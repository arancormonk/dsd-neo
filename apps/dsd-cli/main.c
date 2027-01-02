// SPDX-License-Identifier: ISC
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */
/*
 * Copyright (C) 2010 DSD Author
 * GPG Key ID: 0x3F1D7FD0 (74EF 430D F7F2 0A48 FCE6  F630 FAA2 635D 3F1D 7FD0)
 *
 * Permission to use, copy, modify, and/or distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND ISC DISCLAIMS ALL WARRANTIES WITH
 * REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF MERCHANTABILITY
 * AND FITNESS.  IN NO EVENT SHALL ISC BE LIABLE FOR ANY SPECIAL, DIRECT,
 * INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES WHATSOEVER RESULTING FROM
 * LOSS OF USE, DATA OR PROFITS, WHETHER IN AN ACTION OF CONTRACT, NEGLIGENCE
 * OR OTHER TORTIOUS ACTION, ARISING OUT OF OR IN CONNECTION WITH THE USE OR
 * PERFORMANCE OF THIS SOFTWARE.
 */

#include <dsd-neo/core/init.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/engine/engine.h>
#include <dsd-neo/platform/env.h>
#include <dsd-neo/runtime/bootstrap.h>
#include <dsd-neo/runtime/cli.h>
#include <dsd-neo/runtime/exitflag.h>
#ifdef USE_RADIO
#include <dsd-neo/io/rtl_device.h>
#include <dsd-neo/io/rtl_device_select.h>
#endif
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "frontend.h"
#include "launch_rule.h"
#include "launch_window.h"
#include "start_session.h"

/* The variable @p name in @p buf, or NULL without it. One longer than that ends in a mark, so that it is not taken for the
 * short value it starts with. */
static const char*
read_variable(const char* name, char* buf, size_t size) {
    const size_t need = dsd_env_copy(name, buf, size);
    if (need > size) {
        buf[size - 2U] = '?';
    }
    return need > 0 ? buf : NULL;
}

/* Open the desktop window where the start that @p facts tell of asks for one and this session shows it. Whether that was
 * all: *exit_rc then holds what to exit with. Otherwise the command line goes on. */
static int
start_was_the_windows(const dsd_launch_facts* facts, char** argv, int* exit_rc) {
    const dsd_launch_choice choice = dsd_launch_choose(facts);
    if (choice == DSD_LAUNCH_TERMINAL) {
        return 0;
    }
    const char* why = NULL;
    int tried = 0;
    switch (dsd_launch_window(argv[0], exit_rc)) {
        case DSD_WINDOW_DONE: return 1;
        case DSD_WINDOW_NO_PROGRAM: why = "this installation has no window (dsd-neo-gui)"; break;
        case DSD_WINDOW_NO_SCREEN: why = "this session shows no windows"; break;
        case DSD_WINDOW_FAILED:
            why = "the window could not open";
            tried = 1;
            break;
    }
    if (choice == DSD_LAUNCH_WINDOW_ASKED) {
        DSD_FPRINTF(stderr, "dsd-neo --frontend gui: %s.\n", why != NULL ? why : "no window");
        *exit_rc = 1;
        return 1;
    }
    if (tried) {
        DSD_FPRINTF(stderr, "dsd-neo: %s; starting in the terminal instead.\n", why);
    }
    return 0;
}

/* What was @p chosen from the list, or, for NULL, the command line as it was typed. */
static int
bootstrap(int argc, char** argv, dsd_start_session* chosen, dsd_opts* opts, dsd_state* state, int* exit_rc) {
    if (chosen != NULL) {
        return dsd_start_session_bootstrap(chosen, opts, state, exit_rc);
    }
    return dsd_runtime_bootstrap(argc, argv, opts, state, NULL, exit_rc);
}

static int
run_command_line(int argc, char** argv, dsd_start_session* chosen) {
    dsd_opts* opts = calloc(1, sizeof(dsd_opts));
    dsd_state* state = calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        DSD_FPRINTF(stderr, "Failed to allocate memory for opts/state\n");
        free(opts);
        free(state);
        return 1;
    }

    initOpts(opts);
    initState(state);
    /* initState() logged which buffer it could not allocate; a state missing one cannot decode. */
    if (state->init_failed || dsd_exitflag_load() != 0) {
        freeState(state);
        freeOpts(opts);
        free(opts);
        free(state);
        return 1;
    }

    int exit_rc = 1;
    int bootstrap_rc = bootstrap(argc, argv, chosen, opts, state, &exit_rc);
    if (bootstrap_rc != DSD_BOOTSTRAP_CONTINUE) {
        /* No run, so no output was opened: the options only ask for them, and a run opens them when it starts (issue
           #1023). The release drops the session's requests and closes anything an embedder attached by hand. */
        dsd_engine_release_outputs(opts, state);
        freeState(state);
        freeOpts(opts);
        free(opts);
        free(state);
        return exit_rc;
    }
    int rc;
    if (opts->airspy_list) {
#ifdef USE_RADIO
        uint64_t serials[256];
        int count = rtl_device_airspy_list(serials, 256);
        for (int i = 0; i < count && i < 256; ++i) {
            DSD_FPRINTF(stdout, "Airspy serial=%016" PRIX64 "\n", serials[i]);
        }
        if (count <= 0) {
            DSD_FPRINTF(stderr, count < 0 ? "Airspy support unavailable or enumeration failed.\n"
                                          : "No Airspy devices found.\n");
        }
        rc = count < 0 ? 1 : 0;
#else
        DSD_FPRINTF(stderr, "Airspy support unavailable in this build.\n");
        rc = 1;
#endif
        dsd_engine_release_outputs(opts, state);
    } else if (opts->rtl_list) {
#ifdef USE_RADIO
        rc = rtl_device_list_cli(stdout, stderr);
#else
        DSD_FPRINTF(stderr, "RTL-SDR support unavailable in this build.\n");
        rc = 1;
#endif
        dsd_engine_release_outputs(opts, state);
    } else {
        rc = dsd_cli_frontend_run(opts, state);
    }
    freeState(state);
    freeOpts(opts);
    free(opts);
    free(state);
    return rc;
}

/* What this program does about the library that the programs of a user share: a number of dsd_cli_library, by the build.
   Nobody else reads it. */
#ifndef DSD_APP_LIBRARY
#define DSD_APP_LIBRARY 0
#endif

int
main(int argc, char** argv) {
    const dsd_cli_library library = (dsd_cli_library)DSD_APP_LIBRARY;
    char config[32];
    char no_bootstrap[32];
    char api_port[DSD_ENV_PATH_MAX]; // as much as the command line reads of it
    dsd_launch_facts facts;
    facts.argc = argc;
    facts.first_argument = argc > 1 ? argv[1] : NULL;
    facts.second_argument = argc > 2 ? argv[2] : NULL;
    facts.config = read_variable("DSD_NEO_CONFIG", config, sizeof config);
    facts.no_bootstrap = read_variable("DSD_NEO_NO_BOOTSTRAP", no_bootstrap, sizeof no_bootstrap);
    facts.api_port = read_variable("DSD_NEO_API_PORT", api_port, sizeof api_port);

    int rc = 0;
    if (start_was_the_windows(&facts, argv, &rc)) {
        return rc;
    }
    if (library != DSD_CLI_LIBRARY_OFF) {
        dsd_cli_usage_with_systems();
    }
    dsd_start_session* chosen = NULL;
    if (dsd_start_session_choose(argc, argv, &facts, library, &chosen, &rc)) {
        return rc;
    }
    rc = run_command_line(argc, argv, chosen);
    dsd_start_session_end(chosen);
    return rc;
}
