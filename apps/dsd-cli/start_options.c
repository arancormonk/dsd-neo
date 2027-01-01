// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "start_options.h"

#include <dsd-neo/runtime/cli.h>
#include <string.h>

/* Whether @p arg is the long option @p name, alone or with "=value". */
static int
is_option(const char* arg, const char* name) {
    const size_t length = strlen(name);
    return strncmp(arg, name, length) == 0 && (arg[length] == '\0' || arg[length] == '=');
}

/* The first letter of the short options @p arg that takes a value, which is the rest of it or the next argument; its end
   for none. */
static const char*
value_letter(const char* arg) {
    const char* letter = arg + 1;
    while (*letter != '\0' && !dsd_cli_short_option_takes_value(*letter)) {
        letter++;
    }
    return letter;
}

/* How many arguments the option at @p i takes as the parser reads it, its value included; 1 for a word that is none, and
   0 for an option without the value it needs. */
static int
option_span(int argc, char** argv, int i) {
    const char* arg = argv[i];
    if (arg[0] != '-' || arg[1] == '\0') {
        return 1;
    }
    if (arg[1] == '-') {
        const dsd_cli_long_arity arity = dsd_cli_long_option_arity(arg);
        const int span = dsd_cli_long_option_span(argc, argv, i);
        const int needs_one = (arity == DSD_CLI_LONG_NEXT || arity == DSD_CLI_LONG_NEXT_NON_OPTION)
                              && !dsd_cli_long_option_value_optional(arg);
        if (needs_one && span < 2) {
            return 0;
        }
        return span > 0 ? span : 1;
    }
    const char* letter = value_letter(arg);
    if (*letter == '\0' || letter[1] != '\0') {
        return 1;
    }
    return i + 1 < argc ? 2 : 0;
}

/* Whether the option @p arg is the program's own, which goes with an entry of the list. */
static int
is_host_option(const char* arg) {
    static const char* const k_names[] = {"--frontend", "--api", "--api-bind", "--api-token", "--api-token-file"};
    for (size_t i = 0; i < sizeof k_names / sizeof k_names[0]; i++) {
        if (is_option(arg, k_names[i])) {
            return 1;
        }
    }
    if (arg[0] != '-' || arg[1] == '-' || arg[1] == '\0') {
        return 0;
    }
    /* A group of them: "-N" as often as it likes, and -o with its value last. */
    const char* rest = arg + 1 + strspn(arg + 1, "N");
    return *rest == '\0' || *rest == 'o';
}

/* Whether the option at @p i, which takes @p span arguments, has an empty value, which none of these takes. */
static int
value_is_empty(char** argv, int i, int span) {
    const char* attached = strchr(argv[i], '=');
    return span == 2 ? argv[i + 1][0] == '\0' : argv[i][1] == '-' && attached != NULL && attached[1] == '\0';
}

/* Whether the host option @p arg names the front end. */
static int
names_frontend(const char* arg) {
    return is_option(arg, "--frontend") || (arg[1] == 'N');
}

/* Notes that the line asks @p question. Two of them do not go together, nor does one twice. */
static void
ask(dsd_start_asked* asked, dsd_start_question question) {
    if (asked->question != DSD_START_ASKS_NOTHING && asked->error == NULL) {
        asked->error = "--systems, --system and --list-systems go one at a time.";
    }
    asked->question = question;
}

/* Reads one of the three at @p i. @return How many arguments it takes, 0 when it is none of them. */
static int
read_own(int argc, char** argv, int i, dsd_start_asked* asked) {
    const char* arg = argv[i];
    if (strcmp(arg, "--systems") == 0) {
        ask(asked, DSD_START_ASKS_LIST);
        return 1;
    }
    if (strcmp(arg, "--list-systems") == 0) {
        ask(asked, DSD_START_ASKS_PRINT);
        return 1;
    }
    if (!is_option(arg, "--system")) {
        return 0;
    }
    ask(asked, DSD_START_ASKS_ONE);
    const char* attached = strchr(arg, '=');
    asked->name = attached != NULL ? attached + 1 : (i + 1 < argc ? argv[i + 1] : NULL);
    if ((asked->name == NULL || asked->name[0] == '\0') && asked->error == NULL) {
        asked->error = "--system needs the name or the id of what to start (--list-systems prints them).";
    }
    return attached != NULL || i + 1 >= argc ? 1 : 2;
}

/* What does not go together with what is @p asked; NULL for nothing. */
static const char*
misfit(const dsd_start_asked* asked, int others, int lacks_value) {
    if (asked->question == DSD_START_ASKS_PRINT && (others || asked->host_argc > 0)) {
        return "--list-systems goes alone.";
    }
    if (others) {
        return "Beside --system and --systems go only -N, --frontend, -o and the options of the API. What else a "
               "system "
               "needs is saved with it.";
    }
    return lacks_value ? "One of the options has no value." : NULL;
}

dsd_start_asked
dsd_start_read_options(int argc, char** argv, char** host_argv) {
    dsd_start_asked asked = {DSD_START_ASKS_NOTHING, NULL, NULL, 0, 0};
    int others = 0;
    int lacks_value = 0;
    int i = 1;
    while (i < argc) {
        const int own = read_own(argc, argv, i, &asked);
        if (own > 0) {
            i += own;
            continue;
        }
        if (strcmp(argv[i], "--") == 0) {
            others = 1;
            break;
        }
        const int span = option_span(argc, argv, i);
        if (is_host_option(argv[i])) {
            for (int k = 0; k < span; k++) {
                host_argv[asked.host_argc++] = argv[i + k];
            }
            asked.names_frontend = asked.names_frontend || names_frontend(argv[i]);
            lacks_value = lacks_value || span == 0 || value_is_empty(argv, i, span);
        } else {
            others = 1;
        }
        i += span > 0 ? span : 1;
    }
    if (asked.question == DSD_START_ASKS_NOTHING) {
        return asked;
    }
    asked.error = asked.error != NULL ? asked.error : misfit(&asked, others, lacks_value);
    if (asked.error != NULL) {
        asked.question = DSD_START_ASKS_WRONG;
    }
    return asked;
}
