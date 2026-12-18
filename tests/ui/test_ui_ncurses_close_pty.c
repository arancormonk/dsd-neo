// SPDX-License-Identifier: GPL-3.0-or-later
// NOLINTBEGIN(misc-use-internal-linkage)
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * The terminal's modes after the terminal UI closes with stdout redirected, on the host's real ncurses through a
 * pseudo-terminal (issue #1023).
 *
 * With stdout not a terminal, ncurses sets and puts back the terminal's modes through stderr, which the UI points at
 * the null device while it runs. dsd_terminal_open() (ncurses_init.c) must set the modes before it hides stderr, and
 * dsd_terminal_close() must give stderr back before endwin(). A restore that is interrupted (EINTR) is tried again; one
 * that keeps failing leaves the screen open, with the errors stderr hid, so a later close can put the modes back and
 * show them: endwin() through the null device would restore nothing, and delscreen() would drop the saved modes.
 *
 * stderr is the pty's slave, stdout and stdin the null device. The platform calls are thin wrappers on the C library
 * here; dsd_dup2() fails the restore as a case asks. ECHO and ICANON are read on the slave before the open, after it
 * and after each close. The master is read on a thread of its own the whole time: endwin() sets the modes with
 * TCSADRAIN, which macOS holds until the reader takes what was written.
 *
 * Exit 77 (skipped) when the host has no pty or no xterm-256color terminfo.
 */

#include <curses.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/atomic_compat.h>
#include <dsd-neo/platform/console_line.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/unicode.h>
#include <dsd-neo/ui/ncurses.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/types.h>
#include <term.h>
#include <termios.h>
#include <unistd.h>

#define SKIPPED 77

static int g_failures = 0;
static int g_report_fd = -1; /* the test's own stderr, kept for its messages */

/* All @p len bytes of @p bytes to @p fd, through short writes and interruptions: 0, or -1 when a write fails. */
static int
write_all(int fd, const char* bytes, size_t len) {
    while (len > 0U) {
        const ssize_t n = write(fd, bytes, len);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        bytes += n;
        len -= (size_t)n;
    }
    return 0;
}

/* A line of the test's own on its stderr. */
static void
report(const char* line) {
    if (write_all(g_report_fd, line, strlen(line)) != 0) {
        g_failures++;
    }
}

static void
check(int ok, const char* what) {
    if (!ok) {
        char line[256];
        if (DSD_SNPRINTF(line, sizeof line, "FAIL: %s\n", what) > 0) {
            report(line);
        }
        g_failures++;
    }
}

/* ---- The platform calls ncurses_init.c makes, on the C library ---- */

static int g_devnull_fd = -1;  /* the null device the UI hides stderr on */
static int g_restore_failures; /* restores (dup2() of anything but the null device) that fail next */
static int g_restore_errno;

int
dsd_fileno(FILE* fp) {
    return fileno(fp);
}

int
dsd_isatty(int fd) {
    return isatty(fd);
}

int
dsd_dup(int oldfd) {
    return dup(oldfd);
}

int
dsd_dup2(int oldfd, int newfd) {
    if (oldfd != g_devnull_fd && g_restore_failures > 0) {
        g_restore_failures--;
        errno = g_restore_errno;
        return -1;
    }
    return dup2(oldfd, newfd);
}

int
dsd_close(int fd) {
    return close(fd);
}

FILE*
dsd_fopen_private(const char* path, const char* mode) {
    (void)mode;
    const int fd = open(path, O_WRONLY);
    if (fd < 0) {
        return NULL;
    }
    FILE* file = fdopen(fd, "w");
    if (file == NULL) {
        (void)close(fd);
        return NULL;
    }
    g_devnull_fd = fd;
    return file;
}

const char*
dsd_null_device(void) {
    return "/dev/null";
}

void
dsd_unicode_init_locale(void) {}

/* Errors go through the console as LOG_ERROR's do (kept while stderr is hidden); nothing else is written. */
void
dsd_neo_log_write(dsd_neo_log_level_t level, const char* format, ...) {
    if (level != LOG_LEVEL_ERROR) {
        return;
    }
    char text[512];
    va_list args;
    va_start(args, format);
    const int n = DSD_VSNPRINTF(text, sizeof text, format, args);
    va_end(args);
    if (n > 0) {
        (void)dsd_console_write_error(DSD_CONSOLE_DIAGNOSTIC, text, strlen(text));
    }
}

/* ---- The pty ---- */

static int g_master = -1;
static int g_slave = -1;
static pthread_mutex_t g_out_lock = PTHREAD_MUTEX_INITIALIZER;
static char g_out[65536];
static size_t g_out_len;
static atomic_int g_stop_reader;

static void*
read_master(void* arg) {
    (void)arg;
    for (;;) {
        fd_set fds;
        FD_ZERO(&fds);
        FD_SET(g_master, &fds);
        struct timeval tv = {0, 20000};
        const int ready = select(g_master + 1, &fds, NULL, NULL, &tv);
        if (ready > 0) {
            char buf[4096];
            const ssize_t n = read(g_master, buf, sizeof buf);
            if (n > 0) {
                (void)pthread_mutex_lock(&g_out_lock);
                const size_t room = sizeof g_out - 1U - g_out_len;
                const size_t take = (size_t)n < room ? (size_t)n : room;
                DSD_MEMCPY(g_out + g_out_len, buf, take);
                g_out_len += take;
                g_out[g_out_len] = '\0';
                (void)pthread_mutex_unlock(&g_out_lock);
                continue;
            }
        }
        if (atomic_load(&g_stop_reader)) {
            return NULL;
        }
    }
}

/* How many times @p text reached the terminal so far. */
static int
times_shown(const char* text) {
    int n = 0;
    (void)pthread_mutex_lock(&g_out_lock);
    for (const char* at = strstr(g_out, text); at != NULL; at = strstr(at + 1, text)) {
        n++;
    }
    (void)pthread_mutex_unlock(&g_out_lock);
    return n;
}

/* Wait until the reader took what the process wrote: a marker written through the slave after it comes out of the
   master after it, so once the marker is read, so is the rest. Counted as a failure after 10 s. */
static void
let_the_reader_catch_up(void) {
    static int s_markers = 0;
    char marker[64];
    if (DSD_SNPRINTF(marker, sizeof marker, "[test marker %d]", ++s_markers) <= 0) {
        check(0, "a marker");
        return;
    }
    char line[80];
    if (DSD_SNPRINTF(line, sizeof line, "%s\n", marker) <= 0 || write_all(g_slave, line, strlen(line)) != 0) {
        check(0, "the marker written through the pty");
        return;
    }
    for (int waited_ms = 0; times_shown(marker) == 0; waited_ms += 5) {
        if (waited_ms >= 10000) {
            check(0, "the reader took the marker");
            return;
        }
        (void)usleep(5000);
    }
}

static tcflag_t
modes(void) {
    struct termios t;
    if (tcgetattr(g_slave, &t) != 0) {
        return (tcflag_t)~0U;
    }
    return t.c_lflag & (ECHO | ICANON);
}

static int
open_pty(const char** why) {
    g_master = posix_openpt(O_RDWR | O_NOCTTY);
    if (g_master < 0 || grantpt(g_master) != 0 || unlockpt(g_master) != 0) {
        *why = "no pty";
        return -1;
    }
    const char* name = ptsname(g_master);
    g_slave = name != NULL ? open(name, O_RDWR | O_NOCTTY) : -1;
    if (g_slave < 0) {
        *why = "no pty slave";
        return -1;
    }
    struct termios t;
    if (tcgetattr(g_slave, &t) != 0) {
        *why = "no pty modes";
        return -1;
    }
    t.c_lflag |= ECHO | ICANON;
    (void)tcsetattr(g_slave, TCSANOW, &t);
    (void)unsetenv("TERMINFO");
    (void)unsetenv("TERMINFO_DIRS");
    (void)setenv("TERM", "xterm-256color", 1);
    int err = 0;
    if (setupterm("xterm-256color", g_slave, &err) != OK) {
        *why = "no xterm-256color terminfo";
        return -1;
    }
    (void)del_curterm(cur_term);
    return 0;
}

/* One open and close of the UI with the restore failing @p failures times with @p failure_errno, an error @p kept
   logged while it runs. EINTR is tried again within the close; any other failure keeps the screen for a later close. */
static void
run_case(const char* label, int failures, int failure_errno, const char* kept) {
    const tcflag_t before = modes();
    check(before == (ECHO | ICANON), label);
    check(dsd_terminal_open(NULL, NULL) == DSD_TERMINAL_OPEN_OPENED, "the terminal opens");
    /* The modes were set through stderr before it was hidden. */
    check((modes() & (ECHO | ICANON)) == 0, "the open set cbreak and noecho on the terminal");
    LOG_ERROR("%s\n", kept); /* searched for without the newline, which the pty turns into CR LF */

    g_restore_failures = failures;
    g_restore_errno = failure_errno;
    dsd_terminal_close();
    let_the_reader_catch_up();
    if (failure_errno == EINTR) {
        /* Tried again at once: the close went on and put the modes back. */
        check(modes() == before, "an interrupted restore: the modes are back after the close");
        check(times_shown(kept) == 1, "an interrupted restore: the kept error is shown once");
    } else {
        /* Still hidden: the screen and the kept error stay for a later close. */
        check((modes() & (ECHO | ICANON)) == 0, "a failed restore: the screen is kept, its modes still set");
        check(times_shown(kept) == 0, "a failed restore: the kept error is not shown yet");
        g_restore_failures = 0;
        dsd_terminal_close();
        let_the_reader_catch_up();
        check(modes() == before, "a failed restore: the later close puts the modes back");
        check(times_shown(kept) == 1, "a failed restore: the later close shows the kept error once");
    }
    g_restore_failures = 0;
}

int
main(void) {
    g_report_fd = dup(STDERR_FILENO);
    if (g_report_fd < 0) {
        return 1;
    }
    const char* why = NULL;
    if (open_pty(&why) != 0) {
        char line[128];
        if (DSD_SNPRINTF(line, sizeof line, "UI_NCURSES_CLOSE_PTY: skipped: %s\n", why) > 0) {
            report(line);
        }
        return SKIPPED;
    }
    (void)alarm(60); /* a close that hangs fails the test instead */
    /* stdin and stdout on the null device, stderr on the pty; each closed again before the test ends. */
    int stdio_fds[3] = {-1, -1, -1};
    const int null_fd = open("/dev/null", O_RDWR);
    if (null_fd >= 0) {
        stdio_fds[0] = dup2(null_fd, STDIN_FILENO);
        stdio_fds[1] = dup2(null_fd, STDOUT_FILENO);
        (void)close(null_fd);
    }
    stdio_fds[2] = dup2(g_slave, STDERR_FILENO);
    pthread_t reader;
    if (stdio_fds[0] < 0 || stdio_fds[1] < 0 || stdio_fds[2] < 0) {
        check(0, "stdio on the null device and the pty");
    } else if (pthread_create(&reader, NULL, read_master, NULL) != 0) {
        check(0, "the reader thread");
    } else {
        run_case("interrupted restore: the terminal starts in cooked mode with echo", 1, EINTR,
                 "error kept across an interrupted restore");
        run_case("failed restore: the terminal starts in cooked mode with echo", 1000, EIO,
                 "error kept across a failed restore");
        atomic_store(&g_stop_reader, 1);
        (void)pthread_join(reader, NULL);
    }
    (void)fflush(stdout);
    (void)fflush(stderr);
    for (int i = 0; i < 3; i++) {
        if (stdio_fds[i] >= 0) {
            (void)close(stdio_fds[i]);
        }
    }
    if (g_failures != 0) {
        return 1;
    }
    report("UI_NCURSES_CLOSE_PTY: OK\n");
    return 0;
}

// NOLINTEND(misc-use-internal-linkage)
