// SPDX-License-Identifier: GPL-3.0-or-later
// Coverage fixtures intentionally use private-source inclusion, synthetic sentinels,
// invalid-value negative vectors, or wrapper symbols to exercise guarded behavior.
// NOLINTBEGIN(misc-use-internal-linkage)
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <assert.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/console_line.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/unicode.h>
#include <dsd-neo/ui/ncurses.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "console_line_test_support.h"
#include "curses.h"
#include "dsd-neo/core/opts_fwd.h"
#include "term.h"

struct WINDOW {
    int unused;
};

struct screen {
    int unused;
};

struct term {
    int unused;
};

WINDOW g_stdscr_storage;
WINDOW* stdscr = &g_stdscr_storage;
static SCREEN g_screen_storage;
static TERMINAL g_terminal_storage;
TERMINAL* cur_term;

/* setupterm(), the probe of TERM before newterm(): its answer, and the description's release. PDCurses has no terminal
   types, so newterm() runs alone there. */
#ifdef DSD_USE_PDCURSES
enum { kTermProbes = 0 };
#else
enum { kTermProbes = 1 };
#endif
static int g_setupterm_calls;
static int g_setupterm_err = 1; /* 1: known; 0: no terminfo entry; -1: no database or no TERM */
static int g_del_curterm_calls;

/* newterm() as dsd_terminal_open() calls it, and the screen's lifetime: set_term() to it, delscreen() of it. */
static int g_newterm_calls;
static int g_newterm_fail;
static int g_set_term_calls;
static int g_delscreen_calls;
static int g_def_prog_mode_calls;
static int g_endwin_calls;
static int g_escdelay_value;
static int g_has_colors = 1;
static int g_use_default_colors_calls;
static int g_assume_default_colors_calls;
static int g_init_pair_calls;

static int g_isatty_result;
static int g_dup_result = 10;
static int g_devnull_open_ok = 1;
static int g_fileno_stderr = 2;
static int g_fileno_devnull = 99;
static FILE* g_devnull_file;
static int g_isatty_calls;
static int g_dup_calls;
static int g_dup2_calls;
static int g_dup2_old[4];
static int g_dup2_new[4];
/* The dsd_dup2() call (0-based) that fails, or -1. It runs under the console lock (dsd_console_redirect()), so it
   must not read the line state. */
static int g_dup2_fail_call = -1;
static int g_close_calls;
static int g_closed_fd[4];
static int g_fopen_private_calls;
static const char* g_fopen_private_path;
static const char* g_fopen_private_mode;
static int g_unicode_init_calls;
static int g_payload_warnings;
/* Errors logged: why the terminal could not open. */
static int g_open_errors;
static char g_last_open_error[256];

void
dsd_neo_log_write(dsd_neo_log_level_t level, const char* format, ...) {
    char message[512];
    va_list args;
    va_start(args, format);
    DSD_VSNPRINTF(message, sizeof(message), format, args);
    va_end(args);

    if (level == LOG_LEVEL_ERROR) {
        assert(strstr(message, "Cannot open the terminal") != NULL);
        DSD_SNPRINTF(g_last_open_error, sizeof g_last_open_error, "%s", message);
        g_open_errors++;
        return;
    }
    assert(level == LOG_LEVEL_WARN);
    assert(strstr(message, "payload") != NULL);
    assert(strstr(message, "stderr") != NULL);
    assert(strstr(message, "2>") != NULL);
    /* A warning inside the alternate screen or after redirection is lost. */
    assert(g_newterm_calls == 0);
    assert(g_dup2_calls == 0);
    g_payload_warnings++;
}

int
setupterm(const char* term, int filedes, int* errret) {
    assert(term == NULL);
    (void)filedes;
    assert(errret != NULL);
    assert(cur_term == NULL);
    g_setupterm_calls++;
    *errret = g_setupterm_err;
    if (g_setupterm_err != 1) {
        return ERR;
    }
    cur_term = &g_terminal_storage;
    return OK;
}

int
del_curterm(TERMINAL* oterm) {
    assert(oterm == &g_terminal_storage);
    assert(cur_term == oterm);
    cur_term = NULL;
    g_del_curterm_calls++;
    return OK;
}

/* The terminal named by TERM, on stdout and stdin, as initscr() would open it; NULL when curses cannot set it up. */
SCREEN*
newterm(const char* type, FILE* outfd, FILE* infd) {
    assert(type == NULL);
    /* Only after the probe found the terminal known, and released what it loaded. */
    assert(cur_term == NULL);
    assert(kTermProbes == 0 || (g_setupterm_calls > 0 && g_setupterm_err == 1));
    assert(outfd == stdout);
    assert(infd == stdin);
    g_newterm_calls++;
    return g_newterm_fail ? NULL : &g_screen_storage;
}

SCREEN*
set_term(SCREEN* screen) {
    assert(screen == &g_screen_storage);
    g_set_term_calls++;
    return screen;
}

void
delscreen(SCREEN* screen) {
    assert(screen == &g_screen_storage);
    /* Freed after the screen ended, never before. */
    assert(g_endwin_calls == g_delscreen_calls + 1);
    g_delscreen_calls++;
}

int
def_prog_mode(void) {
    g_def_prog_mode_calls++;
    return 0;
}

int
curs_set(int visibility) {
    (void)visibility;
    return 0;
}

void
timeout(int delay) {
    (void)delay;
}

int
start_color(void) {
    return 0;
}

int
keypad(WINDOW* win, int bf) {
    (void)win;
    (void)bf;
    return 0;
}

int
has_colors(void) {
    return g_has_colors;
}

int
use_default_colors(void) {
    g_use_default_colors_calls++;
    return 0;
}

int
assume_default_colors(int fg, int bg) {
    (void)fg;
    (void)bg;
    g_assume_default_colors_calls++;
    return 0;
}

int
init_pair(short pair, short fg, short bg) {
    (void)pair;
    (void)fg;
    (void)bg;
    g_init_pair_calls++;
    return 0;
}

int
noecho(void) {
    return 0;
}

int
cbreak(void) {
    return 0;
}

int
endwin(void) {
    g_endwin_calls++;
    return 0;
}

int
set_escdelay(int size) {
    g_escdelay_value = size;
    return 0;
}

/* PDCurses (Windows) has no set_escdelay(), and dsd_curses_set_escdelay() skips it there. */
#if defined(DSD_USE_PDCURSES)
enum { kExpectedEscdelay = 0 };
#else
enum { kExpectedEscdelay = 25 };
#endif

int
wgetch(WINDOW* win) {
    (void)win;
    return ERR;
}

void
dsd_unicode_init_locale(void) {
    g_unicode_init_calls++;
}

int
dsd_fileno(FILE* fp) {
    if (fp == stderr) {
        return g_fileno_stderr;
    }
    if (fp == g_devnull_file) {
        return g_fileno_devnull;
    }
    return -1;
}

int
dsd_isatty(int fd) {
    g_isatty_calls++;
    assert(fd == g_fileno_stderr);
    return g_isatty_result;
}

int
dsd_dup(int oldfd) {
    g_dup_calls++;
    assert(oldfd == g_fileno_stderr);
    return g_dup_result;
}

int
dsd_dup2(int oldfd, int newfd) {
    assert(g_dup2_calls < 4);
    g_dup2_old[g_dup2_calls] = oldfd;
    g_dup2_new[g_dup2_calls] = newfd;
    const int fail = g_dup2_calls == g_dup2_fail_call;
    g_dup2_calls++;
    return fail ? -1 : newfd;
}

int
dsd_close(int fd) {
    assert(g_close_calls < 4);
    g_closed_fd[g_close_calls++] = fd;
    return 0;
}

FILE*
dsd_fopen_private(const char* path, const char* mode) {
    g_fopen_private_calls++;
    g_fopen_private_path = path;
    g_fopen_private_mode = mode;
    if (!g_devnull_open_ok) {
        return NULL;
    }
    g_devnull_file = tmpfile();
    assert(g_devnull_file != NULL);
    return g_devnull_file;
}

const char*
dsd_null_device(void) {
    return "test-null";
}

static void
reset_stubs(void) {
    g_newterm_calls = 0;
    g_newterm_fail = 0;
    g_set_term_calls = 0;
    g_delscreen_calls = 0;
    g_def_prog_mode_calls = 0;
    g_endwin_calls = 0;
    g_escdelay_value = 0;
    g_has_colors = 1;
    g_use_default_colors_calls = 0;
    g_assume_default_colors_calls = 0;
    g_init_pair_calls = 0;
    g_isatty_result = 0;
    g_dup_result = 10;
    g_devnull_open_ok = 1;
    g_devnull_file = NULL;
    g_isatty_calls = 0;
    g_dup_calls = 0;
    g_dup2_calls = 0;
    g_dup2_fail_call = -1;
    DSD_MEMSET(g_dup2_old, 0, sizeof(g_dup2_old));
    DSD_MEMSET(g_dup2_new, 0, sizeof(g_dup2_new));
    g_close_calls = 0;
    DSD_MEMSET(g_closed_fd, 0, sizeof(g_closed_fd));
    g_fopen_private_calls = 0;
    g_fopen_private_path = NULL;
    g_fopen_private_mode = NULL;
    g_unicode_init_calls = 0;
    g_payload_warnings = 0;
    g_open_errors = 0;
    g_last_open_error[0] = '\0';
    g_setupterm_calls = 0;
    g_setupterm_err = 1;
    g_del_curterm_calls = 0;
    cur_term = NULL;
}

static void
test_non_tty_stderr_is_not_suppressed(void) {
    reset_stubs();
    g_isatty_result = 0;

    assert(dsd_terminal_open(NULL, NULL) == DSD_TERMINAL_OPEN_OPENED);
    dsd_terminal_close();

    assert(g_unicode_init_calls == 1);
    assert(g_setupterm_calls == kTermProbes);
    assert(g_del_curterm_calls == kTermProbes);
    assert(g_newterm_calls == 1);
    assert(g_set_term_calls == 1);
    assert(g_open_errors == 0);
    assert(g_def_prog_mode_calls == 1);
    assert(g_escdelay_value == kExpectedEscdelay);
    assert(g_use_default_colors_calls == 1);
    assert(g_assume_default_colors_calls == 1);
    assert(g_init_pair_calls > 0);
    assert(g_isatty_calls == 1);
    assert(g_dup_calls == 0);
    assert(g_fopen_private_calls == 0);
    assert(g_dup2_calls == 0);
    assert(g_close_calls == 0);
    assert(g_endwin_calls == 1);
    assert(g_delscreen_calls == 1);
    assert(g_payload_warnings == 0);
}

static void
test_tty_stderr_suppressed_once_and_restored(void) {
    reset_stubs();
    g_isatty_result = 1;
    g_dup_result = 42;

    assert(dsd_terminal_open(NULL, NULL) == DSD_TERMINAL_OPEN_OPENED);
    /* A second open keeps the screen it has. */
    assert(dsd_terminal_open(NULL, NULL) == DSD_TERMINAL_OPEN_OPENED);
    assert(g_newterm_calls == 1);
    dsd_terminal_close();

    assert(g_dup_calls == 1);
    assert(g_fopen_private_calls == 1);
    assert(strcmp(g_fopen_private_path, "test-null") == 0);
    assert(strcmp(g_fopen_private_mode, "w") == 0);
    assert(g_dup2_calls == 2);
    assert(g_dup2_old[0] == g_fileno_devnull);
    assert(g_dup2_new[0] == g_fileno_stderr);
    assert(g_dup2_old[1] == 42);
    assert(g_dup2_new[1] == g_fileno_stderr);
    assert(g_close_calls == 1);
    assert(g_closed_fd[0] == 42);
    assert(g_endwin_calls == 1);
    assert(g_delscreen_calls == 1);
    assert(g_payload_warnings == 0);

    /* The screen is gone: a second close ends and frees nothing. */
    dsd_terminal_close();
    assert(g_dup2_calls == 2);
    assert(g_close_calls == 1);
    assert(g_endwin_calls == 1);
    assert(g_delscreen_calls == 1);
}

/* An unknown TERM fails the open before newterm() (whose failure would leak), where initscr() ended the process: the
   reason is logged, nothing is configured, stderr is left as it was, and the close has no screen to end. */
#ifndef DSD_USE_PDCURSES
static void
test_unknown_terminal_fails_before_newterm(void) {
    static const int kErrs[] = {0, -1};
    for (size_t i = 0; i < sizeof kErrs / sizeof kErrs[0]; i++) {
        reset_stubs();
        g_isatty_result = 1;
        g_setupterm_err = kErrs[i];

        assert(dsd_terminal_open(NULL, NULL) == DSD_TERMINAL_OPEN_FAILED);
        assert(g_setupterm_calls == 1);
        assert(g_del_curterm_calls == 0);
        assert(g_newterm_calls == 0);
        assert(g_open_errors == 1);
        assert(strstr(g_last_open_error, kErrs[i] == 0 ? "no terminfo entry" : "TERM is not set") != NULL);
        assert(g_init_pair_calls == 0);
        assert(g_dup_calls == 0);

        dsd_terminal_close();
        assert(g_endwin_calls == 0);
        assert(g_delscreen_calls == 0);
    }
}
#endif

/* A known terminal newterm() still cannot set up fails the open the same way. A later open starts anew. */
static void
test_failed_open_changes_nothing(void) {
    reset_stubs();
    g_isatty_result = 1;
    g_dup_result = 45;
    g_newterm_fail = 1;

    assert(dsd_terminal_open(NULL, NULL) == DSD_TERMINAL_OPEN_FAILED);
    assert(g_newterm_calls == 1);
    assert(g_open_errors == 1);
    assert(g_set_term_calls == 0);
    assert(g_def_prog_mode_calls == 0);
    assert(g_escdelay_value == 0);
    assert(g_init_pair_calls == 0);
    assert(g_dup_calls == 0);
    assert(g_dup2_calls == 0);

    dsd_terminal_close();
    assert(g_endwin_calls == 0);
    assert(g_delscreen_calls == 0);
    assert(g_dup2_calls == 0);

    g_newterm_fail = 0;
    assert(dsd_terminal_open(NULL, NULL) == DSD_TERMINAL_OPEN_OPENED);
    assert(g_newterm_calls == 2);
    assert(g_set_term_calls == 1);
    assert(g_dup_calls == 1);
    dsd_terminal_close();
    assert(g_endwin_calls == 1);
    assert(g_delscreen_calls == 1);
    assert(g_dup2_calls == 2);
    assert(g_close_calls == 1);
    assert(g_closed_fd[0] == 45);
}

/* A closed terminal freed its screen; reopening makes a new one, which the next close frees in turn. */
static void
test_reopen_after_close_makes_a_new_screen(void) {
    reset_stubs();

    /* Each new screen moves the generation that screen-bound state (the plots' colour pairs) follows; a second open of
       the same screen does not. */
    const unsigned before = dsd_terminal_screen_generation();
    assert(dsd_terminal_open(NULL, NULL) == DSD_TERMINAL_OPEN_OPENED);
    assert(dsd_terminal_open(NULL, NULL) == DSD_TERMINAL_OPEN_OPENED);
    assert(dsd_terminal_screen_generation() == before + 1U);
    dsd_terminal_close();
    assert(dsd_terminal_open(NULL, NULL) == DSD_TERMINAL_OPEN_OPENED);
    assert(dsd_terminal_screen_generation() == before + 2U);
    assert(g_newterm_calls == 2);
    assert(g_set_term_calls == 2);
    dsd_terminal_close();
    assert(g_endwin_calls == 2);
    assert(g_delscreen_calls == 2);
}

static void
test_devnull_open_failure_closes_backup(void) {
    reset_stubs();
    g_isatty_result = 1;
    g_dup_result = 77;
    g_devnull_open_ok = 0;

    dsd_terminal_open(NULL, NULL);
    dsd_terminal_close();

    assert(g_dup_calls == 1);
    assert(g_fopen_private_calls == 1);
    assert(g_dup2_calls == 0);
    assert(g_close_calls == 1);
    assert(g_closed_fd[0] == 77);
    assert(g_endwin_calls == 1);
}

/* The suppression and the restore change stderr's line state with the descriptor: the null device starts CLOSED, and
   the terminal gets back the state it had (an open line stays open for the next diagnostic). */
static void
test_suppression_carries_the_line_state(void) {
    reset_stubs();
    g_isatty_result = 1;
    g_dup_result = 42;
    dsd_console_test_set_state(DSD_CONSOLE_LINE_OPEN);

    dsd_terminal_open(NULL, NULL);
    assert(g_dup2_calls == 1);
    assert(dsd_console_test_state() == DSD_CONSOLE_LINE_CLOSED);

    dsd_terminal_close();
    assert(g_dup2_calls == 2);
    assert(dsd_console_test_state() == DSD_CONSOLE_LINE_OPEN);
    dsd_console_test_set_state(DSD_CONSOLE_LINE_CLOSED);
}

/* A dup2() that fails while suppressing leaves stderr and its line state as they were and drops the backup. */
static void
test_failed_suppression_keeps_stderr(void) {
    reset_stubs();
    g_isatty_result = 1;
    g_dup_result = 43;
    g_dup2_fail_call = 0;
    dsd_console_test_set_state(DSD_CONSOLE_LINE_OPEN);

    dsd_terminal_open(NULL, NULL);
    assert(g_dup2_calls == 1);
    assert(g_close_calls == 1);
    assert(g_closed_fd[0] == 43);
    assert(dsd_console_test_state() == DSD_CONSOLE_LINE_OPEN);

    dsd_terminal_close();
    assert(g_dup2_calls == 1); /* nothing to restore */
    assert(g_close_calls == 1);
    assert(g_endwin_calls == 1);
    dsd_console_test_set_state(DSD_CONSOLE_LINE_CLOSED);
}

/* A restore that fails keeps the backup and the suppression, so a later close tries again. */
static void
test_failed_restore_is_retried(void) {
    reset_stubs();
    g_isatty_result = 1;
    g_dup_result = 44;
    g_dup2_fail_call = 1;
    dsd_console_test_set_state(DSD_CONSOLE_LINE_OPEN);

    dsd_terminal_open(NULL, NULL);
    dsd_terminal_close();
    assert(g_dup2_calls == 2);
    assert(g_close_calls == 0);
    assert(dsd_console_test_state() == DSD_CONSOLE_LINE_CLOSED);

    dsd_terminal_close();
    assert(g_dup2_calls == 3);
    assert(g_dup2_old[2] == 44);
    assert(g_dup2_new[2] == g_fileno_stderr);
    assert(g_close_calls == 1);
    assert(g_closed_fd[0] == 44);
    assert(dsd_console_test_state() == DSD_CONSOLE_LINE_OPEN);
    dsd_console_test_set_state(DSD_CONSOLE_LINE_CLOSED);
}

static void
test_payload_warning_only_when_stderr_will_be_suppressed(void) {
    static dsd_opts opts;
    opts.payload = 1;

    reset_stubs();
    g_isatty_result = 1;
    dsd_terminal_open(&opts, NULL);
    dsd_terminal_open(&opts, NULL);
    dsd_terminal_close();
    assert(g_payload_warnings == 1);

    reset_stubs();
    dsd_terminal_open(&opts, NULL);
    dsd_terminal_close();
    assert(g_payload_warnings == 0);

    reset_stubs();
    opts.payload = 0;
    g_isatty_result = 1;
    dsd_terminal_open(&opts, NULL);
    dsd_terminal_close();
    assert(g_payload_warnings == 0);
}

int
main(void) {
    test_non_tty_stderr_is_not_suppressed();
    test_tty_stderr_suppressed_once_and_restored();
#ifndef DSD_USE_PDCURSES
    test_unknown_terminal_fails_before_newterm();
#endif
    test_failed_open_changes_nothing();
    test_reopen_after_close_makes_a_new_screen();
    test_devnull_open_failure_closes_backup();
    test_suppression_carries_the_line_state();
    test_failed_suppression_keeps_stderr();
    test_failed_restore_is_retried();
    test_payload_warning_only_when_stderr_will_be_suppressed();
    return 0;
}

// NOLINTEND(misc-use-internal-linkage)
