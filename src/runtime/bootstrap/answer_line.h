// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The stderr line after an answer typed at a startup prompt (interactive.c, audio.c).
 *
 * A prompt leaves its stderr line open. When the answer comes from the same terminal and the terminal echoes it, the
 * echoed newline ends that line on the screen though no byte the program wrote says so: the next diagnostic needs no
 * separator. In every other case (a script on stdin, stderr in a file, echo off, end of input) nothing ended the line
 * and it stays open. A terminal that does not echo the way its mode says is the one case this cannot see.
 */

#ifndef DSD_NEO_RUNTIME_BOOTSTRAP_ANSWER_LINE_H
#define DSD_NEO_RUNTIME_BOOTSTRAP_ANSWER_LINE_H

#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/console_line.h>

#if defined(_WIN32)
#include <io.h>
#include <windows.h>
#else
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>
#endif

#if !defined(_WIN32)
/** @brief 1 when terminal descriptors @p a and @p b are one terminal, else 0.
 *
 * By the terminal itself where the system tells it (Linux TIOCGDEV, which also sees through /dev/tty), else by device
 * number, and by name only when neither can be read. */
static inline int
dsd_bootstrap_same_terminal(int a, int b) {
#if defined(TIOCGDEV)
    unsigned int dev_a = 0U;
    unsigned int dev_b = 0U;
    if (ioctl(a, TIOCGDEV, &dev_a) == 0 && ioctl(b, TIOCGDEV, &dev_b) == 0) {
        return dev_a == dev_b;
    }
#endif
    struct stat st_a;
    struct stat st_b;
    DSD_MEMSET(&st_a, 0, sizeof st_a);
    DSD_MEMSET(&st_b, 0, sizeof st_b);
    if (fstat(a, &st_a) == 0 && fstat(b, &st_b) == 0) {
        return S_ISCHR(st_a.st_mode) && S_ISCHR(st_b.st_mode) && st_a.st_rdev == st_b.st_rdev;
    }
    char a_name[256];
    char b_name[256];
    return ttyname_r(a, a_name, sizeof a_name) == 0 && ttyname_r(b, b_name, sizeof b_name) == 0
           && strcmp(a_name, b_name) == 0;
}
#endif

/** @brief 1 when descriptors @p in_fd and @p err_fd are the same terminal and it echoes the newline typed, else 0. */
static inline int
dsd_bootstrap_answer_echoed_on(int in_fd, int err_fd) {
#if defined(_WIN32)
    HANDLE in = (HANDLE)_get_osfhandle(in_fd);
    HANDLE err = (HANDLE)_get_osfhandle(err_fd);
    DWORD in_mode = 0;
    DWORD err_mode = 0;
    if (in == NULL || in == INVALID_HANDLE_VALUE || err == NULL || err == INVALID_HANDLE_VALUE) {
        return 0;
    }
    /* Both console handles: the input buffer and the screen of the one console the process has. */
    if (!GetConsoleMode(in, &in_mode) || !GetConsoleMode(err, &err_mode)) {
        return 0;
    }
    return (in_mode & ENABLE_ECHO_INPUT) != 0U;
#else
    if (!isatty(in_fd) || !isatty(err_fd) || !dsd_bootstrap_same_terminal(in_fd, err_fd)) {
        return 0;
    }
    struct termios mode;
    if (tcgetattr(in_fd, &mode) != 0) {
        return 0;
    }
    /* ECHO echoes the whole answer; with it off, a canonical terminal still echoes the newline under ECHONL. */
    return (mode.c_lflag & ECHO) != 0U || ((mode.c_lflag & ICANON) != 0U && (mode.c_lflag & ECHONL) != 0U);
#endif
}

/**
 * @brief Call after reading one answer: marks the stderr line closed when the terminal echoed its newline.
 *
 * @param consumed_newline nonzero when the read took the answer's newline (not end of input).
 */
static inline void
dsd_bootstrap_answer_done(int consumed_newline) {
    if (consumed_newline && dsd_bootstrap_answer_echoed_on(0, 2)) {
        dsd_console_note_line_closed();
    }
}

#endif /* DSD_NEO_RUNTIME_BOOTSTRAP_ANSWER_LINE_H */
