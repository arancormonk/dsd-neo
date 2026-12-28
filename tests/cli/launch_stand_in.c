// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* Stands in for dsd-neo-gui beside a copy of dsd-neo (test_cli_launch_window.py). What it does is in DSD_TEST_STAND_IN:
 * `<word>:<exit code>`, then `:wait` to go on until a signal ends it, `:crash`,
 * `:stop` to stop itself before its word, or `:leave` to leave a process behind that has the pipe open. A word of `-` is none. That it ran is in
 * the file DSD_TEST_STAND_IN_MARK names: on Windows it has no standard error of its caller's. */

#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/file_compat.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#define HANDLES 2
#else
#include <unistd.h>
#define HANDLES 1
#endif

static volatile sig_atomic_t g_signals = 0;

static void
note(int number) {
    (void)number;
    g_signals = g_signals + 1;
}

/* The handles after `--launched=`, as the window reads them: @p count numbers with commas between, and nothing else. */
static int
handed_down(const char* text, unsigned long* handles, int count) {
    for (int i = 0; i < count; i++) {
        char* end = NULL;
        if (*text < '0' || *text > '9') {
            return 0;
        }
        errno = 0;
        handles[i] = strtoul(text, &end, 10);
        if (errno != 0 || *end != (i + 1 < count ? ',' : '\0')) {
            return 0;
        }
        text = end + 1;
    }
    return 1;
}

static void
leave_mark(void) {
    const char* path = getenv("DSD_TEST_STAND_IN_MARK");
    FILE* mark = path != NULL ? dsd_fopen_private(path, "wb") : NULL;
    if (mark != NULL) {
        (void)fclose(mark);
    }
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
    unsigned long handles[HANDLES] = {0};
    const char* colon = plan != NULL ? strchr(plan, ':') : NULL;
    if (argc != 2 || strncmp(argv[1], option, strlen(option)) != 0 || colon == NULL
        || !handed_down(argv[1] + strlen(option), handles, HANDLES) || (size_t)(colon - plan) >= sizeof word) {
        DSD_FPRINTF(stderr, "stand-in: not started as the window is\n");
        return 98;
    }
    DSD_MEMCPY(word, plan, (size_t)(colon - plan));
    const int code = (int)strtol(colon + 1, &end, 10);
    if (end == colon + 1) {
        return 98;
    }
    const char* then = *end == ':' ? end + 1 : end;
    leave_mark();
    (void)signal(SIGINT, note);
    (void)signal(SIGTERM, note);
    DSD_FPRINTF(stderr, "stand-in: started\n");
#ifndef _WIN32
    if (strcmp(then, "stop") == 0) {
        DSD_FPRINTF(stderr, "stand-in: stops %ld\n", (long)getpid());
        (void)raise(SIGSTOP);
    }
#endif
    if (strcmp(word, "-") != 0) {
        say(handles[0], word);
    }
    if (strcmp(then, "crash") == 0) {
        abort();
    }
#ifndef _WIN32
    if (strcmp(then, "leave") == 0 && fork() == 0) {
        (void)close(STDOUT_FILENO);
        (void)close(STDERR_FILENO);
        (void)sleep(20); // with the pipe still open
        return 0;
    }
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
