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
#include <poll.h>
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
#ifndef __linux__
#include <sys/stat.h>
#endif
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

#if !defined(__linux__) && !defined(__APPLE__)
/* The program @p name as the shell that ran it found it: an empty folder in the list is the current one. */
static int
find_in_path(const char* name, char* out) {
    const size_t need = dsd_env_copy("PATH", NULL, 0); // a list of paths, with no limit of its own
    char* folders = need > 0 ? (char*)calloc(1, need) : NULL;
    if (folders == NULL || dsd_env_copy("PATH", folders, need) > need) {
        free(folders);
        return 0;
    }
    int found = 0;
    for (const char* folder = folders;;) {
        const size_t length = strcspn(folder, ":");
        char path[PATH_MAX];
        struct stat about;
        const int whole =
            DSD_SNPRINTF(path, sizeof path, "%.*s/%s", length > 0 ? (int)length : 1, length > 0 ? folder : ".", name);
        if (whole > 0 && (size_t)whole < sizeof path && stat(path, &about) == 0 && S_ISREG(about.st_mode)
            && access(path, X_OK) == 0) {
            found = realpath(path, out) != NULL; // the one that runs, and no other
            break;
        }
        if (folder[length] == '\0') {
            break;
        }
        folder += length + 1U;
    }
    free(folders);
    return found;
}
#endif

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
    if (argv0 == NULL) {
        return 0;
    }
    return strchr(argv0, '/') != NULL ? realpath(argv0, out) != NULL : find_in_path(argv0, out);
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

/* How often the child is looked at while its word is awaited. */
#define LOOK_MS 100

/* Whether @p child has ended, or once it has with @p wait; it stays to be reaped, so its number is nobody else's while
 * signals may be sent to it. macOS also tells of a child that is only stopped, though not asked to. */
static int
has_ended(pid_t child, int wait) {
    for (;;) {
        siginfo_t info;
        DSD_MEMSET(&info, 0, sizeof info);
        if (waitid(P_PID, (id_t)child, &info, WEXITED | WNOWAIT | (wait ? 0 : WNOHANG)) != 0) {
            if (errno == EINTR) {
                continue;
            }
            return wait; // no answer is no end: the pipe's own still counts
        }
        if (info.si_pid == child
            && (info.si_code == CLD_EXITED || info.si_code == CLD_KILLED || info.si_code == CLD_DUMPED)) {
            return 1;
        }
        if (!wait) {
            return 0;
        }
        (void)poll(NULL, 0, LOOK_MS);
    }
}

/* Take what is in the pipe into @p word, of which @p have are there. Whether there is a whole line, or no more to come. */
static int
take_word(int fd, char* word, size_t size, size_t* have) {
    while (*have + 1U < size) {
        const ssize_t got = read(fd, word + *have, size - 1U - *have);
        if (got < 0 && errno == EINTR) {
            continue;
        }
        if (got <= 0) {
            return got == 0;
        }
        *have += (size_t)got;
        if (memchr(word, '\n', *have) != NULL) {
            return 1;
        }
    }
    return 1;
}

/* The child's word, without its line end; empty when it ended or closed the pipe without one. Its end counts by itself: a
 * process it left behind can hold the pipe open. */
static void
hear_word(pid_t child, int fd, char* word, size_t size) {
    size_t have = 0;
    for (int ended = 0; !take_word(fd, word, size, &have) && !ended;) {
        ended = has_ended(child, 0); // then once more: the word can have come just before
        if (!ended) {
            struct pollfd look = {fd, POLLIN, 0};
            (void)poll(&look, 1, LOOK_MS);
        }
    }
    word[have] = '\0';
    word[strcspn(word, "\n")] = '\0';
}

/* The exit code of @p child, which has ended. */
static int
reap(pid_t child) {
    int status = 0;
    while (waitpid(child, &status, 0) < 0) {
        if (errno != EINTR) {
            return 1;
        }
    }
    return WIFSIGNALED(status) ? 128 + WTERMSIG(status) : WEXITSTATUS(status);
}

/* A pipe clear of the three standard descriptors, which a caller can have closed; only its writing end is inherited. */
static int
open_pipe(int* in, int* out) {
    int ends[2];
    if (pipe(ends) != 0) {
        return 0;
    }
    *in = fcntl(ends[0], F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
    *out = fcntl(ends[1], F_DUPFD, STDERR_FILENO + 1);
    (void)close(ends[0]);
    (void)close(ends[1]);
    if (*in >= 0 && *out >= 0 && fcntl(*in, F_SETFL, O_NONBLOCK) == 0) {
        return 1;
    }
    if (*in >= 0) {
        (void)close(*in);
    }
    if (*out >= 0) {
        (void)close(*out);
    }
    return 0;
}

/* Start @p program in this one's own job: the terminal stops, continues and hangs up both. Its Ctrl+C reaches the window
 * twice then, once through pass_on(), which the window takes for the one it is (quit_signals.h). */
static int
spawn(char* program, int out, const sigset_t* mask, pid_t* child) {
    char option[sizeof DSD_LAUNCH_WORD_OPTION + 16];
    DSD_SNPRINTF(option, sizeof option, DSD_LAUNCH_WORD_OPTION "%d", out);
    posix_spawnattr_t attributes;
    if (posix_spawnattr_init(&attributes) != 0) {
        return 0;
    }
    int ok = posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETSIGMASK) == 0
             && posix_spawnattr_setsigmask(&attributes, mask) == 0;
    if (ok) {
        char* arguments[] = {program, option, NULL};
        // The window beside this program's own file, by its full path: no shell, and nothing the user typed.
        // nosemgrep: dsd-neo.no-shell-exec -- dsd-neo-gui is a program of its own so that this one needs no Qt
        ok = posix_spawn(child, program, NULL, &attributes, arguments, dsd_environ) == 0;
    }
    (void)posix_spawnattr_destroy(&attributes);
    return ok;
}

/* What the signals did before the window was started, to be put back. */
typedef struct {
    sigset_t mask;
    struct sigaction passed_on[PASSED_ON];
    struct sigaction child;
} signal_state;

/* Hold the signals back, then pass them on. Whoever ignored one, as nohup does, goes on ignoring it, here and in the
 * window. A caller that ignored SIGCHLD would have the system throw the window's exit code away. */
static void
take_signals(signal_state* before) {
    sigset_t held;
    sigemptyset(&held);
    for (size_t i = 0; i < PASSED_ON; i++) {
        sigaddset(&held, k_passed_on[i]);
    }
    (void)sigprocmask(SIG_BLOCK, &held, &before->mask);
    struct sigaction action;
    DSD_MEMSET(&action, 0, sizeof action);
    sigemptyset(&action.sa_mask);
    action.sa_handler = SIG_DFL;
    (void)sigaction(SIGCHLD, &action, &before->child);
    action.sa_handler = pass_on;
    for (size_t i = 0; i < PASSED_ON; i++) {
        (void)sigaction(k_passed_on[i], NULL, &before->passed_on[i]);
        if (before->passed_on[i].sa_handler != SIG_IGN) {
            (void)sigaction(k_passed_on[i], &action, NULL);
        }
    }
    g_cancelled = 0;
}

/* Put them back. One that comes meanwhile is held, and then does what it did before: it ends the program. */
static void
give_signals_back(const signal_state* before) {
    for (size_t i = 0; i < PASSED_ON; i++) {
        (void)sigaction(k_passed_on[i], &before->passed_on[i], NULL);
    }
    (void)sigaction(SIGCHLD, &before->child, NULL);
    (void)sigprocmask(SIG_SETMASK, &before->mask, NULL);
}

static void
hold_signals(void) {
    sigset_t held;
    sigemptyset(&held);
    for (size_t i = 0; i < PASSED_ON; i++) {
        sigaddset(&held, k_passed_on[i]);
    }
    (void)sigprocmask(SIG_BLOCK, &held, NULL);
}

/* What the window's @p word and its exit @p code make of the start. The signals are held. */
static dsd_window_result
outcome(const char* word, int code, int* exit_rc) {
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
    for (size_t i = 0; i < PASSED_ON; i++) {
        if (code == 128 + k_passed_on[i]) { // the user ended the window's program itself
            *exit_rc = code;
            return DSD_WINDOW_DONE;
        }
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
    int in = -1;
    int out = -1;
    if (!open_pipe(&in, &out)) {
        return DSD_WINDOW_FAILED;
    }
    signal_state before;
    take_signals(&before);
    char word[16] = "";
    int code = 1;
    pid_t child = 0;
    const int started = spawn(program, out, &before.mask, &child);
    (void)close(out);
    if (started) {
        g_child = (sig_atomic_t)child;
        (void)sigprocmask(SIG_SETMASK, &before.mask, NULL); // what came since is passed on now
        hear_word(child, in, word, sizeof word);
        (void)has_ended(child, 1);
        hold_signals();
        g_child = 0;
        code = reap(child);
    }
    (void)close(in);
    const dsd_window_result result = outcome(word, code, exit_rc);
    give_signals_back(&before);
    return result;
}
