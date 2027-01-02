// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* dsd-neo on a shared library: before its own look at the list it starts on the one in DSD_TEST_CONFIG_DIR, or makes an
   empty one there. */

#include <dsd-neo/app_control/commands.h>
#include <dsd-neo/app_control/frontend_runtime.h>
#include <dsd-neo/app_control/library_start.h>
#include <dsd-neo/app_control/recording_tidy.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/env.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/timing.h>
#include <stdio.h>

#include "cli_on_a_library.h"
#include "frontend.h"
#include "launch_rule.h"
#include "start_session.h"

/* The value of the variable @p name; "" for none. */
static const char*
value_of(const char* name, char* out, size_t size) {
    const size_t need = dsd_env_copy(name, out, size);
    return need != 0U && need <= size ? out : "";
}

/* With DSD_TEST_DISK_HANGS a look at a disk that never answers, which makes the file of that name when it begins. */
dsd_app_tidy_answer
test_recording_tidy(const dsd_app_tidy_request* request, size_t* removed) {
    char path[1024];
    if (value_of("DSD_TEST_DISK_HANGS", path, sizeof path)[0] == '\0') {
        return dsd_app_recording_tidy(request, removed);
    }
    FILE* const sign = dsd_fopen_private(path, "wb");
    if (sign != NULL) {
        (void)fclose(sign);
    }
    for (;;) {
        dsd_sleep_ms(1000);
    }
}

/* The end waits as long as it has to for the last look at the limit, but not for the one that never answers. */
void
test_storage_limit_end(dsd_storage_limit* limit, unsigned wait_ms) {
    char path[1024];
    (void)wait_ms;
    dsd_storage_limit_end(limit, value_of("DSD_TEST_DISK_HANGS", path, sizeof path)[0] != '\0' ? 200U : 60000U);
}

static dsd_cli_started_fn g_started;

/* With DSD_TEST_SWITCH_TO the session goes on with the file of that name, as by a command of its menu. */
static void
start_and_switch(const dsd_opts* opts, void* user) {
    char path[1024];
    g_started(opts, user);
    if (value_of("DSD_TEST_SWITCH_TO", path, sizeof path)[0] != '\0') {
        dsd_app_frontend_runtime_start(opts, NULL);
        (void)dsd_app_command_set_string(DSD_APP_CMD_INPUT_WAV_SET, path);
    }
}

void
test_on_start(dsd_cli_started_fn started, void* user) {
    char path[1024];
    g_started = started;
    dsd_cli_frontend_on_start(started != NULL ? start_and_switch : NULL, user);
    if (started == NULL && value_of("DSD_TEST_SWITCH_TO", path, sizeof path)[0] != '\0') {
        dsd_app_frontend_runtime_stop();
    }
}

static void
may_make(void* user, dsd_app_lists_obstacle* obstacle) {
    (void)user;
    (void)obstacle;
}

int
dsd_start_session_choose(int argc, char** argv, const dsd_launch_facts* facts, dsd_cli_library library,
                         dsd_start_session** chosen, int* exit_rc) {
    (void)library;
    char folder[1024];
    const size_t need = dsd_env_copy("DSD_TEST_CONFIG_DIR", folder, sizeof folder);
    const dsd_app_library_request request = {.config_dir = folder, .program = "terminal program", .may_make = may_make};
    if (need == 0U || need > sizeof folder || dsd_app_library_start(&request).lists != DSD_APP_LISTS_LIBRARY) {
        DSD_FPRINTF(stderr, "DSD_TEST_CONFIG_DIR has no library\n");
        *exit_rc = 99;
        return 1;
    }
    return real_start_session_choose(argc, argv, facts, DSD_CLI_LIBRARY_ON, chosen, exit_rc);
}
