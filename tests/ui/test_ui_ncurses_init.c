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
#include <errno.h>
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
static int g_setupterm_err = 1; /* 1: known; 0: no entry, or a generic one; -1: no database or no TERM */
/* A hard-copy terminal: ERR with err 1, and its description left installed, as ncurses does. */
static int g_setupterm_hardcopy;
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
static int g_fileno_stdout = 1;
/* Whether stdout is a terminal: when it is not, ncurses sets the terminal's modes through stderr. */
static int g_stdout_isatty = 1;
/* endwin() calls made before each dsd_dup2(): the restore must come before endwin(), which puts the modes back through
   stderr when stdout is redirected. */
static int g_endwin_at_dup2[8];
/* An error written when endwin() runs, or NULL. */
static const char* g_error_at_endwin;
static int g_dup2_fail_count = 1;
static int g_dup2_fail_errno = EIO;
static int g_fileno_devnull = 99;
static FILE* g_devnull_file;
static int g_isatty_calls;
static int g_dup_calls;
static int g_dup2_calls;
static int g_dup2_old[8];
static int g_dup2_new[8];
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
        assert(strstr(message, "Cannot open the terminal UI: ") != NULL);
        assert(strstr(message, "--frontend none\n") != NULL);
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

/* What the console wrote through its test writer (the errors kept while stderr was hidden, shown at the close; issue
   #1023), and how far the curses teardown had got when the first of it was written. */
static char g_shown[1024];
static size_t g_shown_len;
static int g_endwin_at_show = -1;
static int g_delscreen_at_show = -1;

static size_t
record_shown(const char* bytes, size_t len, void* ctx) {
    (void)ctx;
    if (g_shown_len == 0U) {
        g_endwin_at_show = g_endwin_calls;
        g_delscreen_at_show = g_delscreen_calls;
    }
    assert(len < sizeof g_shown - g_shown_len);
    DSD_MEMCPY(g_shown + g_shown_len, bytes, len);
    g_shown_len += len;
    g_shown[g_shown_len] = '\0';
    return len;
}

/* Forget what the writer saw so far. */
static void
clear_shown(void) {
    g_shown_len = 0U;
    g_shown[0] = '\0';
    g_endwin_at_show = -1;
    g_delscreen_at_show = -1;
}

/* An error written while the terminal runs, as LOG_ERROR() writes it. */
static void
write_error(const char* text) {
    assert(dsd_console_write_error(DSD_CONSOLE_DIAGNOSTIC, text, strlen(text)) == (int)strlen(text));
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
    return g_setupterm_hardcopy ? ERR : OK;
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
    assert(kTermProbes == 0 || (g_setupterm_calls > 0 && g_setupterm_err == 1 && !g_setupterm_hardcopy));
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

/* Calls that draw on the terminal (curs_set() already enters an xterm's alternate screen) made while stderr was not
   hidden: an error logged then would land on the alternate screen (issue #1023). */
static int g_draws_with_stderr_shown;
static int g_draws;

static void
note_draw(void) {
    g_draws++;
    if (!dsd_console_test_hidden()) {
        g_draws_with_stderr_shown++;
    }
}

int
curs_set(int visibility) {
    (void)visibility;
    note_draw();
    return 0;
}

void
timeout(int delay) {
    (void)delay;
}

int
start_color(void) {
    note_draw();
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
    note_draw();
    return 0;
}

int
cbreak(void) {
    note_draw();
    return 0;
}

int
endwin(void) {
    g_endwin_calls++;
    /* Another thread's error logged as the screen ends (issue #1023): it must be kept or reach stderr, never lost. */
    if (g_error_at_endwin != NULL) {
        const int hidden = dsd_console_test_hidden();
        write_error(g_error_at_endwin);
        if (hidden) {
            clear_shown(); /* what the null device received */
        }
    }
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
    if (fp == stdout) {
        return g_fileno_stdout;
    }
    if (fp == g_devnull_file) {
        return g_fileno_devnull;
    }
    return -1;
}

int
dsd_isatty(int fd) {
    if (fd == g_fileno_stdout) {
        return g_stdout_isatty;
    }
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
    assert(g_dup2_calls < 8);
    g_endwin_at_dup2[g_dup2_calls] = g_endwin_calls;
    g_dup2_old[g_dup2_calls] = oldfd;
    g_dup2_new[g_dup2_calls] = newfd;
    /* g_dup2_fail_count calls from g_dup2_fail_call on fail, with g_dup2_fail_errno. */
    const int fail = g_dup2_fail_call >= 0 && g_dup2_calls >= g_dup2_fail_call
                     && g_dup2_calls < g_dup2_fail_call + g_dup2_fail_count;
    g_dup2_calls++;
    if (fail) {
        errno = g_dup2_fail_errno;
        return -1;
    }
    return newfd;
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
    g_dup2_fail_count = 1;
    g_dup2_fail_errno = EIO;
    g_error_at_endwin = NULL;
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
    g_setupterm_hardcopy = 0;
    g_del_curterm_calls = 0;
    cur_term = NULL;
    dsd_console_test_reset_hidden();
    dsd_console_test_set_writer(record_shown, NULL);
    g_draws = 0;
    g_draws_with_stderr_shown = 0;
    g_stdout_isatty = 1;
    DSD_MEMSET(g_endwin_at_dup2, 0, sizeof(g_endwin_at_dup2));
    clear_shown();
}

static const char k_hidden_header[] = "NOTICE: Messages written while the terminal UI hid the console:\n";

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
    /* Redirected stderr shows every error as it happens: nothing is kept or shown again. */
    assert(dsd_console_test_hidden() == 0);
    assert(strcmp(g_shown, "") == 0);
}

/* stderr that is not hidden (redirected, so not suppressed) gets an error once, as it is written. */
static void
test_error_on_unhidden_stderr_is_written_once(void) {
    reset_stubs();
    g_isatty_result = 0;

    assert(dsd_terminal_open(NULL, NULL) == DSD_TERMINAL_OPEN_OPENED);
    write_error("written as it happens\n");
    dsd_terminal_close();
    assert(strcmp(g_shown, "written as it happens\n") == 0);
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
    /* Errors are kept from the step that points stderr at the null device, so none falls between, and that step comes
       before the first call that draws. */
    assert(dsd_console_test_hidden() == 1);
    assert(g_draws > 0);
    assert(g_draws_with_stderr_shown == 0);
    write_error("hidden error\n");
    clear_shown(); /* what the null device received */
    g_error_at_endwin = "logged as the screen ends\n";
    dsd_terminal_close();
    /* stdout is the terminal: stderr stays hidden through endwin(), which leaves an xterm's alternate screen and would
       take along what was written to it, and comes back after it; the errors it hid, the one logged during endwin()
       included, are shown once after the screen ended. */
    assert(g_endwin_at_dup2[1] == 1);
    assert(dsd_console_test_hidden() == 0);
    assert(strncmp(g_shown, k_hidden_header, strlen(k_hidden_header)) == 0);
    assert(strcmp(g_shown + strlen(k_hidden_header), "hidden error\nlogged as the screen ends\n") == 0);
    assert(g_endwin_at_show == 1);
    assert(g_delscreen_at_show == 1);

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

    /* The screen is gone: a second close ends and frees nothing, and shows nothing again. */
    clear_shown();
    dsd_terminal_close();
    assert(strcmp(g_shown, "") == 0);
    assert(g_dup2_calls == 2);
    assert(g_close_calls == 1);
    assert(g_endwin_calls == 1);
    assert(g_delscreen_calls == 1);
}

/* stdout redirected, stderr a terminal: ncurses sets the modes through stderr, so stderr stays on the terminal through
   the set-up (hidden only after it) and comes back before endwin() puts the modes back. The screen goes to stdout, not
   to this terminal, so there is no alternate screen to keep the errors from. */
static void
test_modes_through_stderr_when_stdout_is_redirected(void) {
    reset_stubs();
    g_isatty_result = 1;
    g_stdout_isatty = 0;
    g_dup_result = 46;

    assert(dsd_terminal_open(NULL, NULL) == DSD_TERMINAL_OPEN_OPENED);
    assert(g_draws > 0);
    assert(g_draws_with_stderr_shown == g_draws);
    assert(dsd_console_test_hidden() == 1);
    write_error("hidden while stdout is redirected\n");
    clear_shown();
    g_error_at_endwin = "logged as the screen ends\n";
    dsd_terminal_close();
    assert(g_dup2_calls == 2);
    assert(g_endwin_at_dup2[1] == 0);
    assert(g_endwin_calls == 1);
    /* stderr was back before endwin(): the error logged then reached it at once, and the kept one follows. */
    const char k_direct[] = "logged as the screen ends\n";
    assert(strncmp(g_shown, k_direct, strlen(k_direct)) == 0);
    assert(strncmp(g_shown + strlen(k_direct), k_hidden_header, strlen(k_hidden_header)) == 0);
    assert(strcmp(g_shown + strlen(k_direct) + strlen(k_hidden_header), "hidden while stdout is redirected\n") == 0);
}

/* stdout redirected, a restore interrupted once (EINTR): tried again at once, and the close goes on. */
static void
test_interrupted_restore_is_tried_again(void) {
    reset_stubs();
    g_isatty_result = 1;
    g_stdout_isatty = 0;
    g_dup_result = 47;
    g_dup2_fail_call = 1;
    g_dup2_fail_errno = EINTR;

    assert(dsd_terminal_open(NULL, NULL) == DSD_TERMINAL_OPEN_OPENED);
    write_error("kept\n");
    clear_shown();
    dsd_terminal_close();
    assert(g_dup2_calls == 3);
    assert(g_endwin_at_dup2[2] == 0);
    assert(g_endwin_calls == 1);
    assert(g_delscreen_calls == 1);
    assert(g_close_calls == 1 && g_closed_fd[0] == 47);
    assert(dsd_console_test_hidden() == 0);
    assert(strncmp(g_shown, k_hidden_header, strlen(k_hidden_header)) == 0);
}

/* stdout redirected, a restore that keeps failing: endwin() would restore no mode through the null device and
   delscreen() would drop the saved ones, so the close keeps the screen and the kept errors; a later close restores
   stderr, ends the screen and shows them. */
static void
test_failed_restore_keeps_the_screen_when_modes_need_stderr(void) {
    reset_stubs();
    g_isatty_result = 1;
    g_stdout_isatty = 0;
    g_dup_result = 48;
    g_dup2_fail_call = 1;
    g_dup2_fail_count = 1;

    assert(dsd_terminal_open(NULL, NULL) == DSD_TERMINAL_OPEN_OPENED);
    write_error("kept for the later close\n");
    clear_shown();
    dsd_terminal_close();
    assert(g_dup2_calls == 2); /* EIO: not tried again */
    assert(g_endwin_calls == 0);
    assert(g_delscreen_calls == 0);
    assert(g_close_calls == 0);
    assert(dsd_console_test_hidden() == 1);
    assert(strcmp(g_shown, "") == 0);
    /* The screen is still open: an open keeps it. */
    assert(dsd_terminal_open(NULL, NULL) == DSD_TERMINAL_OPEN_OPENED);
    assert(g_newterm_calls == 1);

    dsd_terminal_close();
    assert(g_dup2_calls == 3);
    assert(g_endwin_at_dup2[2] == 0);
    assert(g_endwin_calls == 1);
    assert(g_delscreen_calls == 1);
    assert(g_close_calls == 1 && g_closed_fd[0] == 48);
    assert(strncmp(g_shown, k_hidden_header, strlen(k_hidden_header)) == 0);
    assert(strcmp(g_shown + strlen(k_hidden_header), "kept for the later close\n") == 0);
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
        assert(strcmp(g_last_open_error,
                      kErrs[i] == 0
                          ? "Cannot open the terminal UI: TERM names no usable terminal description; "
                            "set TERM to your terminal's type, or use --frontend none\n"
                          : "Cannot open the terminal UI: TERM is not set, or the terminfo database cannot be "
                            "read; set TERM, or use --frontend none\n")
               == 0);
        assert(g_init_pair_calls == 0);
        assert(g_dup_calls == 0);

        dsd_terminal_close();
        assert(g_endwin_calls == 0);
        assert(g_delscreen_calls == 0);
    }
}

/* A hard-copy terminal (TERM=lpr): ncurses refuses it with err 1 but leaves the description it loaded installed. The
   open fails with its own reason and releases that description, which every failed start would otherwise leak. */
static void
test_hardcopy_terminal_fails_and_releases_its_description(void) {
    reset_stubs();
    g_isatty_result = 1;
    g_setupterm_hardcopy = 1;

    assert(dsd_terminal_open(NULL, NULL) == DSD_TERMINAL_OPEN_FAILED);
    assert(g_setupterm_calls == 1);
    assert(g_del_curterm_calls == 1);
    assert(cur_term == NULL);
    assert(g_newterm_calls == 0);
    assert(g_open_errors == 1);
    assert(strcmp(g_last_open_error,
                  "Cannot open the terminal UI: TERM names a hard-copy terminal type, which cannot show it; set TERM "
                  "to your terminal's type, or use --frontend none\n")
           == 0);
    assert(g_init_pair_calls == 0);
    assert(g_dup_calls == 0);

    dsd_terminal_close();
    assert(g_endwin_calls == 0);
    assert(g_delscreen_calls == 0);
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
    assert(strcmp(g_last_open_error, "Cannot open the terminal UI: curses could not set it up; use --frontend none\n")
           == 0);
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
    /* stderr was never hidden: nothing is kept. */
    assert(dsd_console_test_hidden() == 0);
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

    /* stderr was never hidden: an error reaches it as it is written, and is not kept to be shown again. */
    assert(dsd_console_test_hidden() == 0);
    write_error("reached stderr\n");
    assert(strcmp(g_shown, "\nreached stderr\n") == 0); /* after the newline the open line needs */
    clear_shown();

    dsd_terminal_close();
    assert(g_dup2_calls == 1); /* nothing to restore */
    assert(g_close_calls == 1);
    assert(g_endwin_calls == 1);
    assert(strcmp(g_shown, "") == 0);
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
    write_error("kept across the retry\n");
    clear_shown();
    dsd_terminal_close();
    assert(g_dup2_calls == 2);
    assert(g_close_calls == 0);
    assert(dsd_console_test_state() == DSD_CONSOLE_LINE_CLOSED);
    /* Still hidden: the errors stay kept for the close that brings stderr back. */
    assert(dsd_console_test_hidden() == 1);
    assert(strcmp(g_shown, "") == 0);

    dsd_terminal_close();
    assert(dsd_console_test_hidden() == 0);
    /* The terminal's line was open: the header starts a line of its own. */
    assert(g_shown[0] == '\n');
    assert(strncmp(g_shown + 1, k_hidden_header, strlen(k_hidden_header)) == 0);
    assert(strcmp(g_shown + 1 + strlen(k_hidden_header), "kept across the retry\n") == 0);
    assert(g_dup2_calls == 3);
    assert(g_dup2_old[2] == 44);
    assert(g_dup2_new[2] == g_fileno_stderr);
    assert(g_close_calls == 1);
    assert(g_closed_fd[0] == 44);
    /* Back to the open line, which the shown errors then closed. */
    assert(dsd_console_test_state() == DSD_CONSOLE_LINE_CLOSED);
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
    test_error_on_unhidden_stderr_is_written_once();
    test_tty_stderr_suppressed_once_and_restored();
    test_modes_through_stderr_when_stdout_is_redirected();
    test_interrupted_restore_is_tried_again();
    test_failed_restore_keeps_the_screen_when_modes_need_stderr();
#ifndef DSD_USE_PDCURSES
    test_unknown_terminal_fails_before_newterm();
    test_hardcopy_terminal_fails_and_releases_its_description();
#endif
    test_failed_open_changes_nothing();
    test_reopen_after_close_makes_a_new_screen();
    test_devnull_open_failure_closes_backup();
    test_suppression_carries_the_line_state();
    test_failed_suppression_keeps_stderr();
    test_failed_restore_is_retried();
    test_payload_warning_only_when_stderr_will_be_suppressed();
    dsd_console_test_set_writer(NULL, NULL);
    return 0;
}

// NOLINTEND(misc-use-internal-linkage)
