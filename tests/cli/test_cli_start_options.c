// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* The options that start something from the list, told from what belongs to the decoder's own command line. */

#include <dsd-neo/core/safe_api.h>
#include <stdio.h>
#include <string.h>

#include "start_options.h"

enum { MOST = 12 };

typedef struct {
    const char* line[MOST]; /* after the program's name, up to NULL */
    dsd_start_question question;
    const char* name;
    const char* host[MOST];
} start_case;

static const start_case k_cases[] = {
    /* The decoder's, as they stand. */
    {{NULL}, DSD_START_ASKS_NOTHING, NULL, {NULL}},
    {{"-i", "rtl", "-fs", "-N"}, DSD_START_ASKS_NOTHING, NULL, {NULL}},
    {{"-o", "--systems"}, DSD_START_ASKS_NOTHING, NULL, {NULL}},
    {{"-No", "--systems"}, DSD_START_ASKS_NOTHING, NULL, {NULL}},
    {{"--api-token", "--system", "-N"}, DSD_START_ASKS_NOTHING, NULL, {NULL}},
    {{"-N", "--", "--systems"}, DSD_START_ASKS_NOTHING, NULL, {NULL}},
    {{"--systemsx"}, DSD_START_ASKS_NOTHING, NULL, {NULL}},
    {{"systems"}, DSD_START_ASKS_NOTHING, NULL, {NULL}},
    /* The three. */
    {{"--systems"}, DSD_START_ASKS_LIST, NULL, {NULL}},
    {{"--list-systems"}, DSD_START_ASKS_PRINT, NULL, {NULL}},
    {{"--system", "County - Site A"}, DSD_START_ASKS_ONE, "County - Site A", {NULL}},
    {{"--system=County"}, DSD_START_ASKS_ONE, "County", {NULL}},
    {{"--system=a=b"}, DSD_START_ASKS_ONE, "a=b", {NULL}},
    /* Every name can be asked for, also one that reads like an option. */
    {{"--system", "- Site"}, DSD_START_ASKS_ONE, "- Site", {NULL}},
    {{"--system", "--systems"}, DSD_START_ASKS_ONE, "--systems", {NULL}},
    {{"--system", "--"}, DSD_START_ASKS_ONE, "--", {NULL}},
    /* The program's own options beside them, with their values. */
    {{"-N", "--system", "a", "-o", "null"}, DSD_START_ASKS_ONE, "a", {"-N", "-o", "null"}},
    {{"--system", "a", "-No", "null"}, DSD_START_ASKS_ONE, "a", {"-No", "null"}},
    {{"--systems", "-NNonull"}, DSD_START_ASKS_LIST, NULL, {"-NNonull"}},
    {{"--frontend", "none", "--systems", "-onull"}, DSD_START_ASKS_LIST, NULL, {"--frontend", "none", "-onull"}},
    {{"--api=8080", "--api-bind", "127.0.0.1", "--api-token", "--systems", "--api-token-file=x", "--systems"},
     DSD_START_ASKS_LIST,
     NULL,
     {"--api=8080", "--api-bind", "127.0.0.1", "--api-token", "--systems", "--api-token-file=x"}},
    /* What does not go together. */
    {{"--systems", "--systems"}, DSD_START_ASKS_WRONG, NULL, {NULL}},
    {{"--system", "a", "--list-systems"}, DSD_START_ASKS_WRONG, NULL, {NULL}},
    {{"--system"}, DSD_START_ASKS_WRONG, NULL, {NULL}},
    {{"--system", ""}, DSD_START_ASKS_WRONG, NULL, {NULL}},
    {{"--system="}, DSD_START_ASKS_WRONG, NULL, {NULL}},
    {{"--system", "a", "-fs"}, DSD_START_ASKS_WRONG, NULL, {NULL}},
    {{"--system", "County", "-", "Site"}, DSD_START_ASKS_WRONG, NULL, {NULL}},
    {{"--config", "x.ini", "--systems"}, DSD_START_ASKS_WRONG, NULL, {NULL}},
    {{"--systems", "--"}, DSD_START_ASKS_WRONG, NULL, {NULL}},
    {{"-i", "--", "--systems"}, DSD_START_ASKS_WRONG, NULL, {NULL}}, /* the first "--" is the value of -i */
    {{"--list-systems", "-N"}, DSD_START_ASKS_WRONG, NULL, {NULL}},
    {{"--system", "a", "-Nfs"}, DSD_START_ASKS_WRONG, NULL, {NULL}},
    /* One that would take what comes after it. */
    {{"--system", "a", "--api-token"}, DSD_START_ASKS_WRONG, NULL, {NULL}},
    {{"--system", "a", "-o"}, DSD_START_ASKS_WRONG, NULL, {NULL}},
    {{"--system", "a", "-No"}, DSD_START_ASKS_WRONG, NULL, {NULL}},
    /* An empty one, as of a variable of the shell that is not set. */
    {{"--systems", "--api-token-file="}, DSD_START_ASKS_WRONG, NULL, {NULL}},
    {{"--system", "a", "-o", ""}, DSD_START_ASKS_WRONG, NULL, {NULL}},
    {{"--system", "a", "--api-bind", "", "-N"}, DSD_START_ASKS_WRONG, NULL, {NULL}},
};

static int
same_text(const char* a, const char* b) {
    return a == NULL || b == NULL ? a == b : strcmp(a, b) == 0;
}

/* Whether @p host is what the case has, no more and no less. */
static int
same_host(const start_case* c, char* const* host, int host_argc) {
    int count = 0;
    while (count < MOST && c->host[count] != NULL) {
        count++;
    }
    int ok = host_argc == count;
    for (int i = 0; ok && i < count; i++) {
        ok = same_text(host[i], c->host[i]);
    }
    return ok;
}

static int
check_case(const start_case* c) {
    char program[] = "dsd-neo";
    char room[MOST][64];
    char* argv[MOST + 2] = {program};
    char* host[MOST + 2] = {NULL};
    int argc = 1;
    for (int i = 0; i < MOST && c->line[i] != NULL; i++) {
        DSD_SNPRINTF(room[i], sizeof room[i], "%s", c->line[i]);
        argv[argc++] = room[i];
    }
    const dsd_start_asked asked = dsd_start_read_options(argc, argv, host);
    int ok = asked.question == c->question && (asked.error != NULL) == (c->question == DSD_START_ASKS_WRONG);
    if (c->question != DSD_START_ASKS_WRONG && c->question != DSD_START_ASKS_NOTHING) {
        ok = ok && same_text(asked.name, c->name) && same_host(c, host, asked.host_argc);
    }
    if (!ok) {
        DSD_FPRINTF(stderr, "FAIL: %s %s: %d, %s\n", argc > 1 ? argv[1] : "", argc > 2 ? argv[2] : "",
                    (int)asked.question, asked.error != NULL ? asked.error : "");
    }
    return ok ? 0 : 1;
}

/* Whether the program's own options name the front end, which a value of another one does not. */
static int
check_front_end(void) {
    char program[] = "dsd-neo";
    char list[] = "--systems";

    static const struct {
        const char* option;
        const char* value;
        int names;
    } k_lines[] = {{"-NNo", "null", 1},      {"--frontend", "none", 1}, {"-N", NULL, 1}, {"--frontend=none", NULL, 1},
                   {"--api-token", "-N", 0}, {"-oN", NULL, 0},          {"-o", "-N", 0}};

    int failures = 0;
    for (size_t i = 0; i < sizeof k_lines / sizeof k_lines[0]; i++) {
        char option[32];
        char value[32];
        char* host[5] = {NULL};
        DSD_SNPRINTF(option, sizeof option, "%s", k_lines[i].option);
        DSD_SNPRINTF(value, sizeof value, "%s", k_lines[i].value != NULL ? k_lines[i].value : "");
        char* argv[] = {program, list, option, k_lines[i].value != NULL ? value : NULL, NULL};
        const dsd_start_asked asked = dsd_start_read_options(k_lines[i].value != NULL ? 4 : 3, argv, host);
        if (asked.question != DSD_START_ASKS_LIST || asked.names_frontend != k_lines[i].names) {
            DSD_FPRINTF(stderr, "FAIL: front end: %s %s\n", option, value);
            failures++;
        }
    }
    return failures;
}

int
main(void) {
    int failures = check_front_end();
    for (size_t i = 0; i < sizeof k_cases / sizeof k_cases[0]; i++) {
        failures += check_case(&k_cases[i]);
    }
    return failures == 0 ? 0 : 1;
}
