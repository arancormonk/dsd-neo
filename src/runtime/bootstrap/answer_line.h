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

#include <dsd-neo/platform/console_line.h>

#if defined(_WIN32)
#include <io.h>
#include <windows.h>
#else
#include <string.h>
#include <termios.h>
#include <unistd.h>
#endif

/** @brief 1 when descriptors @p in_fd and @p err_fd are the same terminal and it echoes what is typed, else 0. */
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
    if (!isatty(in_fd) || !isatty(err_fd)) {
        return 0;
    }
    char in_name[256];
    char err_name[256];
    if (ttyname_r(in_fd, in_name, sizeof in_name) != 0 || ttyname_r(err_fd, err_name, sizeof err_name) != 0) {
        return 0;
    }
    if (strcmp(in_name, err_name) != 0) {
        return 0;
    }
    struct termios mode;
    if (tcgetattr(in_fd, &mode) != 0) {
        return 0;
    }
    return (mode.c_lflag & ECHO) != 0U;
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
