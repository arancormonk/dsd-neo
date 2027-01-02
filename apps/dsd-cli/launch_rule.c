// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "launch_rule.h"

#include <dsd-neo/core/parse.h>
#include <dsd-neo/platform/posix_compat.h>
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

/* A port of 0, in the digits the command line takes for one, is none. Anything else is left to it, also to refuse. */
static int
is_port(const char* value) {
    return is_set(value) && value[strspn(value, "0")] != '\0';
}

/* `--frontend gui` or `--frontend=gui` and nothing else. The value in any case, as the command line reads the others. */
static int
asks_for_window(const dsd_launch_facts* facts) {
    static const char option[] = "--frontend";
    const size_t length = sizeof option - 1U;
    const char* first = facts->first_argument;
    if (first == NULL || strncmp(first, option, length) != 0) {
        return 0;
    }
    const char* value = NULL;
    if (facts->argc == 2 && first[length] == '=') {
        value = first + length + 1U;
    } else if (facts->argc == 3 && first[length] == '\0') {
        value = facts->second_argument;
    }
    return value != NULL && dsd_strcasecmp(value, "gui") == 0;
}

dsd_launch_choice
dsd_launch_choose(const dsd_launch_facts* facts) {
    if (asks_for_window(facts)) {
        return DSD_LAUNCH_WINDOW_ASKED;
    }
    if (facts->argc > 1 || is_set(facts->config) || is_on(facts->no_bootstrap) || is_port(facts->api_port)) {
        return DSD_LAUNCH_TERMINAL;
    }
    return DSD_LAUNCH_WINDOW_IF_IT_CAN;
}

int
dsd_launch_forbids_questions(const dsd_launch_facts* facts) {
    return is_on(facts->no_bootstrap);
}

int
dsd_launch_asks(const dsd_launch_facts* facts) {
    return facts->argc <= 1 && !is_set(facts->config) && !dsd_launch_forbids_questions(facts);
}

/* How many arguments the plain option at @p i takes; 0 when it is none. */
static int
plain_span(int argc, char** argv, int i) {
    static const char* const k_plain[] = {"--systems", "--interactive-setup", "-N", "--frontend=terminal"};
    for (size_t k = 0; k < sizeof k_plain / sizeof k_plain[0]; k++) {
        if (strcmp(argv[i], k_plain[k]) == 0) {
            return 1;
        }
    }
    return i + 1 < argc && strcmp(argv[i], "--frontend") == 0 && strcmp(argv[i + 1], "terminal") == 0 ? 2 : 0;
}

int
dsd_launch_is_plain(const dsd_launch_facts* facts, int argc, char** argv) {
    int is_plain = !is_set(facts->config) && !is_port(facts->api_port);
    int i = 1;
    while (is_plain && i < argc) {
        const int span = plain_span(argc, argv, i);
        is_plain = span > 0;
        i += span;
    }
    return is_plain;
}
