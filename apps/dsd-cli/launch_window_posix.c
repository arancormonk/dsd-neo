// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "launch_window.h"

#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/env.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <spawn.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#ifdef __APPLE__
#include <Security/AuthSession.h>
#include <crt_externs.h>
#include <mach-o/dyld.h>
#include <stdint.h>
#define dsd_environ (*_NSGetEnviron())
#else
#ifndef _GNU_SOURCE
extern char** environ; // declared by unistd.h with it
#endif
#define dsd_environ environ
#endif

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

#define WINDOW_PROGRAM "dsd-neo-gui"

static const int k_passed_on[] = {SIGINT, SIGTERM, SIGHUP};
#define PASSED_ON (sizeof k_passed_on / sizeof k_passed_on[0])

static volatile sig_atomic_t g_child = 0;
static volatile sig_atomic_t g_cancelled = 0;

static void
pass_on(int number) {
    const int saved = errno;
    g_cancelled = number;
    if (g_child > 0) {
        (void)kill((pid_t)g_child, number);
    }
    errno = saved;
}

/* This program's own file, links resolved: a link in another folder still finds the window beside the real one. */
static int
own_file(const char* argv0, char* out) {
#ifdef __linux__
    (void)argv0;
    return realpath("/proc/self/exe", out) != NULL;
#elif defined(__APPLE__)
    (void)argv0;
    char path[PATH_MAX];
    uint32_t size = sizeof path;
    return _NSGetExecutablePath(path, &size) == 0 && realpath(path, out) != NULL;
#else
    return argv0 != NULL && strchr(argv0, '/') != NULL && realpath(argv0, out) != NULL;
#endif
}

static int
find_program(const char* argv0, char* out, size_t size) {
    char own[PATH_MAX];
    if (!own_file(argv0, own)) {
        return 0;
    }
    char* slash = strrchr(own, '/');
    if (slash == NULL) {
        return 0;
    }
    *slash = '\0';
    const int length = DSD_SNPRINTF(out, size, "%s/%s", own, WINDOW_PROGRAM);
    return length > 0 && (size_t)length < size && access(out, X_OK) == 0;
}

/* Whether this session shows windows. A remote login that brings a display along does. */
static int
has_screen(void) {
#ifdef __APPLE__
    SecuritySessionId session = 0;
    SessionAttributeBits bits = 0;
    return SessionGetInfo(callerSecuritySession, &session, &bits) == errSessionSuccess
           && (bits & sessionHasGraphicAccess) != 0;
#else
    static const char* const names[] = {"WAYLAND_DISPLAY", "WAYLAND_SOCKET", "DISPLAY"};
    char value[16];
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        if (dsd_env_copy(names[i], value, sizeof value) > 1U) {
            return 1;
        }
    }
    // A Wayland session on the socket's usual name need not name it.
    return dsd_env_copy("XDG_SESSION_TYPE", value, sizeof value) > 1U && strcmp(value, "wayland") == 0;
#endif
}

/* The word, without its line end; empty when the pipe closed without one. */
static void
read_word(int fd, char* word, size_t size) {
    size_t have = 0;
    while (have + 1U < size) {
        const ssize_t got = read(fd, word + have, size - 1U - have);
        if (got < 0 && errno == EINTR) {
            continue; // passed on; the program ends, and the pipe with it
        }
        if (got <= 0) {
            break;
        }
        have += (size_t)got;
        if (memchr(word, '\n', have) != NULL) {
            break;
        }
    }
    word[have] = '\0';
    word[strcspn(word, "\n")] = '\0';
}

static int
wait_for(pid_t child) {
    int status = 0;
    while (waitpid(child, &status, 0) < 0) {
        if (errno != EINTR) {
            return 1;
        }
    }
    return WIFSIGNALED(status) ? 128 + WTERMSIG(status) : WEXITSTATUS(status);
}

/* Start @p program in a process group of its own. A terminal's Ctrl+C then reaches it once, through pass_on(), not a second
 * time as one of the terminal's own: the window takes a second one for "now". */
static int
spawn(char* program, int out, const sigset_t* mask, pid_t* child) {
    char option[sizeof DSD_LAUNCH_WORD_OPTION + 16];
    DSD_SNPRINTF(option, sizeof option, DSD_LAUNCH_WORD_OPTION "%d", out);
    char* arguments[] = {program, option, NULL};
    posix_spawnattr_t attributes;
    if (posix_spawnattr_init(&attributes) != 0) {
        return 0;
    }
    const int ok = posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETPGROUP | POSIX_SPAWN_SETSIGMASK) == 0
                   && posix_spawnattr_setpgroup(&attributes, 0) == 0
                   && posix_spawnattr_setsigmask(&attributes, mask) == 0
                   && posix_spawn(child, program, NULL, &attributes, arguments, dsd_environ) == 0;
    (void)posix_spawnattr_destroy(&attributes);
    return ok;
}

/* The program runs as @p child: hear its word and wait for its end. */
static dsd_window_result
follow(pid_t child, int in, int* exit_rc) {
    char word[16];
    read_word(in, word, sizeof word);
    const int code = wait_for(child);
    g_child = 0;
    if (strcmp(word, "open") == 0 || strcmp(word, "raised") == 0) {
        *exit_rc = code;
        return DSD_WINDOW_DONE;
    }
    if (strcmp(word, "busy") == 0) {
        *exit_rc = 1;
        return DSD_WINDOW_DONE;
    }
    if (g_cancelled != 0) {
        *exit_rc = 128 + g_cancelled;
        return DSD_WINDOW_DONE;
    }
    return DSD_WINDOW_FAILED;
}

dsd_window_result
dsd_launch_window(const char* argv0, int* exit_rc) {
    char program[PATH_MAX + sizeof WINDOW_PROGRAM + 1];
    if (!find_program(argv0, program, sizeof program)) {
        return DSD_WINDOW_NO_PROGRAM;
    }
    if (!has_screen()) {
        return DSD_WINDOW_NO_SCREEN;
    }
    int ends[2];
    if (pipe(ends) != 0) {
        return DSD_WINDOW_FAILED;
    }
    (void)fcntl(ends[0], F_SETFD, FD_CLOEXEC);

    // Held back until the child is known, so none is lost between the two. One that is ignored stays so, here and there.
    sigset_t held;
    sigset_t before;
    struct sigaction old[PASSED_ON];
    sigemptyset(&held);
    for (size_t i = 0; i < PASSED_ON; i++) {
        sigaddset(&held, k_passed_on[i]);
    }
    (void)sigprocmask(SIG_BLOCK, &held, &before);
    struct sigaction action;
    DSD_MEMSET(&action, 0, sizeof action);
    action.sa_handler = pass_on;
    sigemptyset(&action.sa_mask);
    for (size_t i = 0; i < PASSED_ON; i++) {
        (void)sigaction(k_passed_on[i], NULL, &old[i]);
        if (old[i].sa_handler != SIG_IGN) {
            (void)sigaction(k_passed_on[i], &action, NULL);
        }
    }
    g_cancelled = 0;
    pid_t child = 0;
    const int started = spawn(program, ends[1], &before, &child);
    (void)close(ends[1]);
    g_child = started ? (sig_atomic_t)child : 0;
    (void)sigprocmask(SIG_SETMASK, &before, NULL);

    dsd_window_result result = DSD_WINDOW_FAILED;
    if (started) {
        result = follow(child, ends[0], exit_rc);
    } else if (g_cancelled != 0) {
        *exit_rc = 128 + g_cancelled;
        result = DSD_WINDOW_DONE;
    }
    (void)close(ends[0]);
    for (size_t i = 0; i < PASSED_ON; i++) {
        (void)sigaction(k_passed_on[i], &old[i], NULL);
    }
    return result;
}
