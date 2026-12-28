// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* Stands in for dsd-neo-gui beside a copy of dsd-neo (test_cli_launch_window.py). What it does is in its one environment
 * variable: `<word>:<exit code>`, then `:wait` to go on until a signal ends it, or `:crash`. A word of `-` is none. */

#include <dsd-neo/core/safe_api.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

static volatile sig_atomic_t g_signals = 0;

static void
note(int number) {
    (void)number;
    g_signals = g_signals + 1;
}

static void
say(unsigned long pipe, const char* word) {
    char line[32];
    const int length = DSD_SNPRINTF(line, sizeof line, "%s\n", word);
#ifdef _WIN32
    DWORD written = 0;
    (void)WriteFile(ULongToHandle(pipe), line, (DWORD)length, &written, NULL);
    (void)CloseHandle(ULongToHandle(pipe));
#else
    if (write((int)pipe, line, (size_t)length) != length) {
        exit(99);
    }
    (void)close((int)pipe);
#endif
}

int
main(int argc, char** argv) {
    const char* option = "--launched=";
    const char* plan = getenv("DSD_TEST_STAND_IN");
    char word[16] = "";
    char* end = NULL;
    const char* colon = plan != NULL ? strchr(plan, ':') : NULL;
    if (argc != 2 || strncmp(argv[1], option, strlen(option)) != 0 || colon == NULL
        || (size_t)(colon - plan) >= sizeof word) {
        DSD_FPRINTF(stderr, "stand-in: not started as the window is\n");
        return 98;
    }
    DSD_MEMCPY(word, plan, (size_t)(colon - plan));
    const int code = (int)strtol(colon + 1, &end, 10);
    if (end == colon + 1) {
        return 98;
    }
    const char* then = *end == ':' ? end + 1 : end;
    (void)signal(SIGINT, note);
    (void)signal(SIGTERM, note);
    DSD_FPRINTF(stderr, "stand-in: started\n");
    if (strcmp(word, "-") != 0) {
        say(strtoul(argv[1] + strlen(option), NULL, 10), word);
    }
    if (strcmp(then, "crash") == 0) {
        abort();
    }
#ifndef _WIN32
    if (strcmp(then, "wait") == 0) {
        while (g_signals == 0) {
            (void)usleep(10000);
        }
        (void)usleep(200000); // time for a second one, which must not come
        DSD_FPRINTF(stderr, "stand-in: signals %d\n", (int)g_signals);
    }
#endif
    return code;
}
