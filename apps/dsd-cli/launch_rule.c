// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "launch_rule.h"

#include <dsd-neo/core/parse.h>
#include <limits.h>
#include <stddef.h>
#include <string.h>

static int
is_set(const char* value) {
    return value != NULL && value[0] != '\0';
}

/* As the runtime reads it (runtime/config.cpp): set, and not a word or letter for no. */
static int
is_on(const char* value) {
    if (!is_set(value)) {
        return 0;
    }
    int word = 0;
    if (dsd_parse_bool_strict(value, &word) == 0) {
        return word;
    }
    return strchr("0nNfF", value[0]) == NULL;
}

/* A port of 0 is none. One that is no number is left to the command line, which says so. */
static int
is_port(const char* value) {
    int port = 0;
    return is_set(value) && (dsd_parse_int_strict(value, 10, INT_MIN, INT_MAX, &port) != 0 || port != 0);
}

dsd_launch_choice
dsd_launch_choose(const dsd_launch_facts* facts) {
    if (facts->argc == 2 && facts->first_argument != NULL) {
        if (strcmp(facts->first_argument, "--gui") == 0) {
            return DSD_LAUNCH_WINDOW_ASKED;
        }
        if (strcmp(facts->first_argument, "--console") == 0) {
            return DSD_LAUNCH_TERMINAL_ASKED;
        }
    }
    if (facts->argc > 1 || is_set(facts->config) || is_on(facts->no_bootstrap) || is_port(facts->api_port)) {
        return DSD_LAUNCH_TERMINAL;
    }
    return DSD_LAUNCH_WINDOW_IF_IT_CAN;
}
