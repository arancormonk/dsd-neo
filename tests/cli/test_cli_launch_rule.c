// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* Which starts of dsd-neo open the window: every row of the rule. */

#include <assert.h>
#include <dsd-neo/core/safe_api.h>
#include <stddef.h>
#include <stdio.h>
#include "launch_rule.h"

typedef struct {
    const char* what;
    dsd_launch_facts facts;
    dsd_launch_choice choice;
} row;

int
main(void) {
    static const row rows[] = {
        {"nothing", {1, NULL, NULL, NULL, NULL}, DSD_LAUNCH_WINDOW_IF_IT_CAN},
        {"no name either", {0, NULL, NULL, NULL, NULL}, DSD_LAUNCH_WINDOW_IF_IT_CAN},
        {"--gui", {2, "--gui", NULL, NULL, NULL}, DSD_LAUNCH_WINDOW_ASKED},
        {"--gui over a variable", {2, "--gui", "/c.ini", "1", "8080"}, DSD_LAUNCH_WINDOW_ASKED},
        {"--gui with more", {3, "--gui", NULL, NULL, NULL}, DSD_LAUNCH_TERMINAL},
        {"--console", {2, "--console", NULL, NULL, NULL}, DSD_LAUNCH_TERMINAL_ASKED},
        {"--console with more", {3, "--console", NULL, NULL, NULL}, DSD_LAUNCH_TERMINAL},
        {"any other argument", {2, "-h", NULL, NULL, NULL}, DSD_LAUNCH_TERMINAL},
        {"an empty argument", {2, "", NULL, NULL, NULL}, DSD_LAUNCH_TERMINAL},
        {"a config", {1, NULL, "/c.ini", NULL, NULL}, DSD_LAUNCH_TERMINAL},
        {"an empty config", {1, NULL, "", NULL, NULL}, DSD_LAUNCH_WINDOW_IF_IT_CAN},
        {"no questions", {1, NULL, NULL, "1", NULL}, DSD_LAUNCH_TERMINAL},
        {"no questions, in a word", {1, NULL, NULL, "yes", NULL}, DSD_LAUNCH_TERMINAL},
        {"no questions, in a word of its own", {1, NULL, NULL, "please", NULL}, DSD_LAUNCH_TERMINAL},
        {"questions", {1, NULL, NULL, "0", NULL}, DSD_LAUNCH_WINDOW_IF_IT_CAN},
        {"questions, in a word", {1, NULL, NULL, "false", NULL}, DSD_LAUNCH_WINDOW_IF_IT_CAN},
        {"questions, in a letter", {1, NULL, NULL, "nope", NULL}, DSD_LAUNCH_WINDOW_IF_IT_CAN},
        {"questions, unset", {1, NULL, NULL, "", NULL}, DSD_LAUNCH_WINDOW_IF_IT_CAN},
        {"an API port", {1, NULL, NULL, NULL, "8080"}, DSD_LAUNCH_TERMINAL},
        {"an API port that is none", {1, NULL, NULL, NULL, "0"}, DSD_LAUNCH_WINDOW_IF_IT_CAN},
        {"an API port that is none, padded", {1, NULL, NULL, NULL, "000"}, DSD_LAUNCH_WINDOW_IF_IT_CAN},
        {"an API port the command line refuses", {1, NULL, NULL, NULL, "-0"}, DSD_LAUNCH_TERMINAL},
        {"another", {1, NULL, NULL, NULL, " 0"}, DSD_LAUNCH_TERMINAL},
        {"an API port that is no number", {1, NULL, NULL, NULL, "web"}, DSD_LAUNCH_TERMINAL},
        {"an empty API port", {1, NULL, NULL, NULL, ""}, DSD_LAUNCH_WINDOW_IF_IT_CAN},
    };
    int failed = 0;
    for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
        if (dsd_launch_choose(&rows[i].facts) != rows[i].choice) {
            DSD_FPRINTF(stderr, "FAIL: %s\n", rows[i].what);
            failed = 1;
        }
    }
    assert(!failed);
    return failed;
}
