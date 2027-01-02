// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* What dsd-neo's own files call, or are called, in the program of CLI_START_SYSTEMS_* (tests/CMakeLists.txt). */
#ifndef DSD_NEO_TESTS_CLI_ON_A_LIBRARY_H
#define DSD_NEO_TESTS_CLI_ON_A_LIBRARY_H

#include <dsd-neo/app_control/recording_tidy.h>
#include <stddef.h>

#include "frontend.h"
#include "launch_rule.h"
#include "start_session.h"
#include "storage_limit.h"

/* What storage_limit.c calls for dsd_app_recording_tidy(). */
dsd_app_tidy_answer test_recording_tidy(const dsd_app_tidy_request* request, size_t* removed);

/* What start_session.cpp calls for dsd_storage_limit_end(). */
void test_storage_limit_end(dsd_storage_limit* limit, unsigned wait_ms);

/* What start_session.cpp calls for dsd_cli_frontend_on_start(). */
void test_on_start(dsd_cli_started_fn started, void* user);

/* What start_session.cpp calls its dsd_start_session_choose(). */
int real_start_session_choose(int argc, char** argv, const dsd_launch_facts* facts, dsd_cli_library library,
                              dsd_start_session** chosen, int* exit_rc);

#endif /* DSD_NEO_TESTS_CLI_ON_A_LIBRARY_H */
