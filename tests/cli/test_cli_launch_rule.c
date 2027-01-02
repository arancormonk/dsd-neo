// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* Which starts of dsd-neo open the window: every row of the rule. */

#include <assert.h>
#include <dsd-neo/core/safe_api.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include "launch_rule.h"

typedef struct {
    const char* what;
    dsd_launch_facts facts;
    dsd_launch_choice choice;
} row;

/* Whether @p line is one that the first library can come of. */
static void
expect_plain(int want, const char* line, const dsd_launch_facts* facts) {
    char text[128];
    char* argv[8] = {NULL};
    int argc = 0;
    DSD_SNPRINTF(text, sizeof text, "dsd-neo %s", line);
    for (char* word = text; *word != '\0' && argc < 7;) {
        const size_t length = strcspn(word, " ");
        const int is_last = word[length] == '\0';
        argv[argc++] = word;
        word[length] = '\0';
        word += length + (is_last ? 0U : 1U);
    }
    if (dsd_launch_is_plain(facts, argc, argv) != want) {
        DSD_FPRINTF(stderr, "FAIL: \"%s\" is %splain\n", line, want ? "not " : "");
        assert(0);
    }
}

static void
test_plain(void) {
    static const char* const plain[] = {"",
                                        "--systems",
                                        "--interactive-setup",
                                        "-N",
                                        "--frontend terminal",
                                        "--frontend=terminal",
                                        "-N --systems --frontend terminal",
                                        "--interactive-setup -N"};
    static const char* const others[] = {"-h",
                                         "-NN",
                                         "-N -h",
                                         "--system County",
                                         "--list-systems",
                                         "-N -i rtl",
                                         "--config",
                                         "--config a.ini",
                                         "a.ini",
                                         "-N --frontend none",
                                         "--frontend",
                                         "--frontend gui",
                                         "--frontend -N",
                                         "-N --api 1",
                                         "-N -f3",
                                         "terminal",
                                         "--interactive-setup x",
                                         "--api-token -N",
                                         "--"};
    static const dsd_launch_facts none = {0, NULL, NULL, NULL, NULL, NULL};
    static const dsd_launch_facts empty = {0, NULL, NULL, "", "1", "0"};
    static const dsd_launch_facts config = {0, NULL, NULL, "a.ini", NULL, NULL};
    static const dsd_launch_facts port = {0, NULL, NULL, NULL, NULL, "1"};
    for (size_t i = 0; i < sizeof plain / sizeof plain[0]; i++) {
        expect_plain(1, plain[i], &none);
        expect_plain(1, plain[i], &empty);
        expect_plain(0, plain[i], &config);
        expect_plain(0, plain[i], &port);
    }
    for (size_t i = 0; i < sizeof others / sizeof others[0]; i++) {
        expect_plain(0, others[i], &none);
    }
}

int
main(void) {
    static const row rows[] = {
        {"nothing", {1, NULL, NULL, NULL, NULL, NULL}, DSD_LAUNCH_WINDOW_IF_IT_CAN},
        {"no name either", {0, NULL, NULL, NULL, NULL, NULL}, DSD_LAUNCH_WINDOW_IF_IT_CAN},
        {"the window", {3, "--frontend", "gui", NULL, NULL, NULL}, DSD_LAUNCH_WINDOW_ASKED},
        {"the window, attached", {2, "--frontend=gui", NULL, NULL, NULL, NULL}, DSD_LAUNCH_WINDOW_ASKED},
        {"the window, in capitals", {3, "--frontend", "GUI", NULL, NULL, NULL}, DSD_LAUNCH_WINDOW_ASKED},
        {"the window, attached, in capitals", {2, "--frontend=Gui", NULL, NULL, NULL, NULL}, DSD_LAUNCH_WINDOW_ASKED},
        {"the window over the variables", {3, "--frontend", "gui", "/c.ini", "1", "8080"}, DSD_LAUNCH_WINDOW_ASKED},
        {"the window with more", {4, "--frontend", "gui", NULL, NULL, NULL}, DSD_LAUNCH_TERMINAL},
        {"the window, attached, with more", {3, "--frontend=gui", "-N", NULL, NULL, NULL}, DSD_LAUNCH_TERMINAL},
        {"the window twice", {3, "--frontend=gui", "gui", NULL, NULL, NULL}, DSD_LAUNCH_TERMINAL},
        {"a frontend without its value", {2, "--frontend", NULL, NULL, NULL, NULL}, DSD_LAUNCH_TERMINAL},
        {"a frontend with an empty value", {2, "--frontend=", NULL, NULL, NULL, NULL}, DSD_LAUNCH_TERMINAL},
        {"the display", {3, "--frontend", "terminal", NULL, NULL, NULL}, DSD_LAUNCH_TERMINAL},
        {"no display", {2, "--frontend=none", NULL, NULL, NULL, NULL}, DSD_LAUNCH_TERMINAL},
        {"a longer value", {3, "--frontend", "guitar", NULL, NULL, NULL}, DSD_LAUNCH_TERMINAL},
        {"a longer option", {3, "--frontends", "gui", NULL, NULL, NULL}, DSD_LAUNCH_TERMINAL},
        {"a word for the parser", {2, "--gui", NULL, NULL, NULL, NULL}, DSD_LAUNCH_TERMINAL},
        {"another for the parser", {2, "--console", NULL, NULL, NULL, NULL}, DSD_LAUNCH_TERMINAL},
        {"any other argument", {2, "-h", NULL, NULL, NULL, NULL}, DSD_LAUNCH_TERMINAL},
        {"an empty argument", {2, "", NULL, NULL, NULL, NULL}, DSD_LAUNCH_TERMINAL},
        {"a config", {1, NULL, NULL, "/c.ini", NULL, NULL}, DSD_LAUNCH_TERMINAL},
        {"an empty config", {1, NULL, NULL, "", NULL, NULL}, DSD_LAUNCH_WINDOW_IF_IT_CAN},
        {"no questions", {1, NULL, NULL, NULL, "1", NULL}, DSD_LAUNCH_TERMINAL},
        {"no questions, in a word", {1, NULL, NULL, NULL, "yes", NULL}, DSD_LAUNCH_TERMINAL},
        {"no questions, in a word of its own", {1, NULL, NULL, NULL, "please", NULL}, DSD_LAUNCH_TERMINAL},
        {"questions", {1, NULL, NULL, NULL, "0", NULL}, DSD_LAUNCH_WINDOW_IF_IT_CAN},
        {"questions, in a word", {1, NULL, NULL, NULL, "false", NULL}, DSD_LAUNCH_WINDOW_IF_IT_CAN},
        {"questions, in a letter", {1, NULL, NULL, NULL, "nope", NULL}, DSD_LAUNCH_WINDOW_IF_IT_CAN},
        {"questions, unset", {1, NULL, NULL, NULL, "", NULL}, DSD_LAUNCH_WINDOW_IF_IT_CAN},
        {"an API port", {1, NULL, NULL, NULL, NULL, "8080"}, DSD_LAUNCH_TERMINAL},
        {"an API port that is none", {1, NULL, NULL, NULL, NULL, "0"}, DSD_LAUNCH_WINDOW_IF_IT_CAN},
        {"an API port that is none, padded", {1, NULL, NULL, NULL, NULL, "000"}, DSD_LAUNCH_WINDOW_IF_IT_CAN},
        {"an API port the command line refuses", {1, NULL, NULL, NULL, NULL, "-0"}, DSD_LAUNCH_TERMINAL},
        {"another", {1, NULL, NULL, NULL, NULL, " 0"}, DSD_LAUNCH_TERMINAL},
        {"an API port that is no number", {1, NULL, NULL, NULL, NULL, "web"}, DSD_LAUNCH_TERMINAL},
        {"an empty API port", {1, NULL, NULL, NULL, NULL, ""}, DSD_LAUNCH_WINDOW_IF_IT_CAN},
    };
    int failed = 0;
    for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
        if (dsd_launch_choose(&rows[i].facts) != rows[i].choice) {
            DSD_FPRINTF(stderr, "FAIL: %s\n", rows[i].what);
            failed = 1;
        }
    }
    test_plain();
    assert(!failed);
    return failed;
}
