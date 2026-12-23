// SPDX-License-Identifier: GPL-3.0-or-later
// Coverage fixtures intentionally use private-source inclusion, synthetic sentinels,
// invalid-value negative vectors, or wrapper symbols to exercise guarded behavior.
// NOLINTBEGIN(bugprone-unsafe-functions,cert-msc24-c,cert-msc33-c,clang-analyzer-unix.Errno)
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <dsd-neo/core/opts.h>
#include <dsd-neo/platform/audio.h>
#include <dsd-neo/platform/console_line.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/runtime/cli.h>
#include <dsd-neo/runtime/log.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if !defined(_WIN32)
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sys/types.h>
#include <termios.h>
#include <unistd.h>
#endif
#include "console_line_test_support.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"

static int g_enum_rc;
static dsd_audio_device g_inputs[16];
static dsd_audio_device g_outputs[16];
static int g_last_max_count;
static int g_last_asked; /* 1: inputs, 2: outputs */

void
dsd_neo_log_write(dsd_neo_log_level_t level, const char* format, ...) {
    (void)level;
    (void)format;
}

int
dsd_audio_enumerate_devices(dsd_audio_device* inputs, dsd_audio_device* outputs, int max_count) {
    g_last_max_count = max_count;
    g_last_asked = (inputs != NULL ? 1 : 0) | (outputs != NULL ? 2 : 0);
    if (g_enum_rc < 0) {
        return g_enum_rc;
    }
    if (inputs) {
        DSD_MEMCPY(inputs, g_inputs, sizeof g_inputs);
    }
    if (outputs) {
        DSD_MEMCPY(outputs, g_outputs, sizeof g_outputs);
    }
    return 0;
}

static int
expect_int(const char* tag, int got, int want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "%s: got %d want %d\n", tag, got, want);
        return 1;
    }
    return 0;
}

static int
expect_str(const char* tag, const char* got, const char* want) {
    if (strcmp(got, want) != 0) {
        DSD_FPRINTF(stderr, "%s: got '%s' want '%s'\n", tag, got, want);
        return 1;
    }
    return 0;
}

static void
reset_devices(void) {
    g_enum_rc = 0;
    g_last_max_count = 0;
    DSD_MEMSET(g_inputs, 0, sizeof g_inputs);
    DSD_MEMSET(g_outputs, 0, sizeof g_outputs);

    g_inputs[0].initialized = 1;
    DSD_SNPRINTF(g_inputs[0].name, sizeof g_inputs[0].name, "%s", "input-one");
    DSD_SNPRINTF(g_inputs[0].description, sizeof g_inputs[0].description, "%s", "Input One");
    g_inputs[1].initialized = 1;
    DSD_SNPRINTF(g_inputs[1].name, sizeof g_inputs[1].name, "%s", "input-two");
    DSD_SNPRINTF(g_inputs[1].description, sizeof g_inputs[1].description, "%s", "Input Two");

    g_outputs[0].initialized = 1;
    DSD_SNPRINTF(g_outputs[0].name, sizeof g_outputs[0].name, "%s", "output-one");
    DSD_SNPRINTF(g_outputs[0].description, sizeof g_outputs[0].description, "%s", "Output One");
    g_outputs[1].initialized = 1;
    DSD_SNPRINTF(g_outputs[1].name, sizeof g_outputs[1].name, "%s", "output-two");
    DSD_SNPRINTF(g_outputs[1].description, sizeof g_outputs[1].description, "%s", "Output Two");
}

#if !defined(_WIN32)
typedef void (*bootstrap_audio_fn)(dsd_opts* opts);

#if defined(__GNUC__) && !defined(__clang__) && __GNUC__ >= 13
/* dup2() returns the descriptor it wrote onto - one the process already owns
 * and must not close - but GCC's analyzer models the return as a freshly opened
 * descriptor and reports the redirect as a leak. GCC 13 is
 * where that check got its name: an older gcc rejects the option below as
 * unknown, which -Werror turns into a build failure. */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wanalyzer-fd-leak"
#endif
static int
with_stdin_text(const char* text, bootstrap_audio_fn fn, dsd_opts* opts) {
    int rc = 0;
    FILE* f = tmpfile();
    if (!f) {
        DSD_FPRINTF(stderr, "tmpfile failed: %s\n", strerror(errno));
        return 1;
    }
    if (fputs(text, f) < 0) {
        DSD_FPRINTF(stderr, "fputs failed\n");
        fclose(f);
        return 1;
    }
    if (fseek(f, 0, SEEK_SET) != 0) {
        DSD_FPRINTF(stderr, "fseek(input) failed: %s\n", strerror(errno));
        fclose(f);
        return 1;
    }
    clearerr(f);

    int stdin_fd = fileno(stdin);
    if (stdin_fd < 0) {
        DSD_FPRINTF(stderr, "fileno(stdin) failed: %s\n", strerror(errno));
        fclose(f);
        return 1;
    }
    int input_fd = fileno(f);
    if (input_fd < 0) {
        DSD_FPRINTF(stderr, "fileno(input) failed: %s\n", strerror(errno));
        fclose(f);
        return 1;
    }

    int saved = dup(stdin_fd);
    if (saved < 0) {
        DSD_FPRINTF(stderr, "dup(stdin) failed: %s\n", strerror(errno));
        fclose(f);
        return 1;
    }
    if (fflush(stdin) != 0) {
        DSD_FPRINTF(stderr, "fflush(stdin) failed: %s\n", strerror(errno));
        close(saved);
        fclose(f);
        return 1;
    }
    if (dup2(input_fd, stdin_fd) < 0) {
        DSD_FPRINTF(stderr, "dup2(input, stdin) failed: %s\n", strerror(errno));
        close(saved);
        fclose(f);
        return 1;
    }

    fn(opts);

    if (dup2(saved, stdin_fd) < 0) {
        DSD_FPRINTF(stderr, "dup2(saved, stdin) failed: %s\n", strerror(errno));
        rc = 1;
    }
    close(saved);
    fclose(f);
    return rc;
}
#if defined(__GNUC__) && !defined(__clang__) && __GNUC__ >= 13
#pragma GCC diagnostic pop
#endif

static int
test_output_selection_defaults_and_clamps(void) {
    int rc = 0;
    static dsd_opts opts;

    reset_devices();
    DSD_MEMSET(&opts, 0, sizeof opts);
    rc |= with_stdin_text("\n", dsd_bootstrap_choose_audio_output, &opts);
    rc |= expect_str("output-empty-default", opts.audio_out_dev, "pulse");
    rc |= expect_int("output-enum-max", g_last_max_count, 16);
    rc |= expect_int("output-enum-asks-for-outputs-only", g_last_asked, 2);

    reset_devices();
    DSD_MEMSET(&opts, 0, sizeof opts);
    rc |= with_stdin_text("2\n", dsd_bootstrap_choose_audio_output, &opts);
    rc |= expect_str("output-select-second", opts.audio_out_dev, "pulse:output-two");

    reset_devices();
    DSD_MEMSET(&opts, 0, sizeof opts);
    rc |= with_stdin_text("99\n", dsd_bootstrap_choose_audio_output, &opts);
    rc |= expect_str("output-clamp-high", opts.audio_out_dev, "pulse:output-two");

    reset_devices();
    DSD_MEMSET(&opts, 0, sizeof opts);
    rc |= with_stdin_text("bad\n", dsd_bootstrap_choose_audio_output, &opts);
    rc |= expect_str("output-invalid-default", opts.audio_out_dev, "pulse");

    return rc;
}

static int
test_input_selection_defaults_and_clamps(void) {
    int rc = 0;
    static dsd_opts opts;

    reset_devices();
    DSD_MEMSET(&opts, 0, sizeof opts);
    rc |= with_stdin_text("1\r\n", dsd_bootstrap_choose_audio_input, &opts);
    rc |= expect_int("input-enum-asks-for-inputs-only", g_last_asked, 1);
    rc |= expect_str("input-select-first", opts.audio_in_dev, "pulse:input-one");

    reset_devices();
    DSD_MEMSET(&opts, 0, sizeof opts);
    rc |= with_stdin_text("-2\n", dsd_bootstrap_choose_audio_input, &opts);
    rc |= expect_str("input-clamp-low", opts.audio_in_dev, "pulse");

    reset_devices();
    DSD_MEMSET(&opts, 0, sizeof opts);
    rc |= with_stdin_text("99\n", dsd_bootstrap_choose_audio_input, &opts);
    rc |= expect_str("input-clamp-high", opts.audio_in_dev, "pulse:input-two");

    return rc;
}

/* A device whose name is too long to open by (the backend's is longer than DSD_AUDIO_DEVICE_NAME_MAX bytes) is listed
   without a number: the numbers count only the devices that can be opened, so "1" and "2" pick the two around it, and
   nothing picks it, as the default or as a cut name. */
static int
test_too_long_name_is_not_pickable(void) {
    int rc = 0;
    dsd_opts* const opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    if (!opts) {
        return 1;
    }

    reset_devices();
    g_inputs[2] = g_inputs[1];
    DSD_MEMSET(&g_inputs[1], 0, sizeof g_inputs[1]);
    g_inputs[1].initialized = 1;
    g_inputs[1].name_too_long = 1;
    DSD_SNPRINTF(g_inputs[1].description, sizeof g_inputs[1].description, "%s", "Long Name Input");
    DSD_MEMSET(opts, 0, sizeof *opts);
    rc |= with_stdin_text("2\n", dsd_bootstrap_choose_audio_input, opts);
    rc |= expect_str("input-after-long-name", opts->audio_in_dev, "pulse:input-two");
    DSD_MEMSET(opts, 0, sizeof *opts);
    rc |= with_stdin_text("3\n", dsd_bootstrap_choose_audio_input, opts);
    rc |= expect_str("input-long-name-not-counted", opts->audio_in_dev, "pulse:input-two");

    reset_devices();
    g_outputs[0].name[0] = '\0';
    g_outputs[0].name_too_long = 1;
    DSD_MEMSET(opts, 0, sizeof *opts);
    rc |= with_stdin_text("1\n", dsd_bootstrap_choose_audio_output, opts);
    rc |= expect_str("output-long-name-skipped", opts->audio_out_dev, "pulse:output-two");

    free(opts);
    return rc;
}
#endif

static int
test_enumeration_failure_uses_default_devices(void) {
    int rc = 0;
    static dsd_opts opts;

    reset_devices();
    g_enum_rc = -1;
    DSD_MEMSET(&opts, 0, sizeof opts);
    dsd_bootstrap_choose_audio_output(&opts);
    rc |= expect_str("output-enum-fail", opts.audio_out_dev, "pulse");

    reset_devices();
    g_enum_rc = -1;
    DSD_MEMSET(&opts, 0, sizeof opts);
    dsd_bootstrap_choose_audio_input(&opts);
    rc |= expect_str("input-enum-fail", opts.audio_in_dev, "pulse");

    return rc;
}

#if !defined(_WIN32)
/* dsd_console_redirect() callback: points stderr's descriptor at *(const int*)ctx. */
static int
stderr_to_fd(const void* ctx) {
    return dsd_dup2(*(const int*)ctx, DSD_STDERR_FILENO) < 0 ? -1 : 0;
}

/* What the picker leaves when its answer is typed on a pseudo-terminal: stderr's line state after the answer, and what
   the terminal (or the stderr file) shows once a diagnostic follows. */
typedef struct {
    int available; /* a pseudo-terminal opened and took the picker's stdin and stderr */
    int typist_failed;
    int ran;
    dsd_console_line_state state;
    char shown[512];
} picker_on_terminal;

/* The person at the terminal: reads what the terminal shows until the question appears, then types the answer.
   Gives up after five seconds without output, and then still types Enter, so the picker's read returns and the test
   reports the failure instead of hanging. */
typedef struct {
    int master;
    char shown[512];
    size_t used;
    int failed;
} typist;

static int
typist_read(typist* t, int timeout_ms) {
    struct pollfd pfd = {t->master, POLLIN, 0};
    if (t->used + 1U >= sizeof t->shown || poll(&pfd, 1, timeout_ms) <= 0) {
        return 0;
    }
    const ssize_t n = read(t->master, t->shown + t->used, sizeof t->shown - 1U - t->used);
    if (n <= 0) {
        return 0;
    }
    t->used += (size_t)n;
    t->shown[t->used] = '\0';
    return 1;
}

static void*
typist_answer(void* arg) {
    typist* t = (typist*)arg;
    while (strstr(t->shown, "Select output sink [0]: ") == NULL) {
        if (!typist_read(t, 5000)) {
            t->failed = 1;
            break;
        }
    }
    if (t->failed) {
        if (write(t->master, "\n", 1U) != 1) {
            /* The newline could not go through: closing the master ends the picker's read instead. */
            (void)close(t->master);
            t->master = -1;
        }
        return NULL;
    }
    if (write(t->master, "1\n", 2U) != 2) {
        t->failed = 1;
    }
    return NULL;
}

/* How the test terminal echoes: nothing, everything (ECHO), or only the newline (canonical ECHONL). */
enum { TERM_SILENT = 0, TERM_ECHO = 1, TERM_ECHONL = 2 };

/* The picker reads "1\n" from a pseudo-terminal in @p echo mode, typed once the question shows; stderr is the same
   terminal, or a file. */
static void
pick_on_terminal(int echo, int stderr_on_terminal, picker_on_terminal* out) {
    static dsd_opts opts;
    static typist t;
    DSD_MEMSET(out, 0, sizeof *out);
    DSD_MEMSET(&t, 0, sizeof t);
    t.master = posix_openpt(O_RDWR | O_NOCTTY);
    if (t.master < 0) {
        return;
    }
    const char* name = grantpt(t.master) == 0 && unlockpt(t.master) == 0 ? ptsname(t.master) : NULL;
    const int terminal = name != NULL ? open(name, O_RDWR | O_NOCTTY) : -1;
    FILE* err_file = stderr_on_terminal ? NULL : tmpfile();
    int saved_in = dsd_dup(DSD_STDIN_FILENO);
    int saved_err = dsd_dup(DSD_STDERR_FILENO);
    struct termios mode;
    DSD_MEMSET(&mode, 0, sizeof mode);
    if (terminal >= 0 && (stderr_on_terminal || err_file != NULL) && saved_in >= 0 && saved_err >= 0
        && tcgetattr(terminal, &mode) == 0) {
        mode.c_lflag &= ~(tcflag_t)(ECHO | ECHONL);
        mode.c_lflag |= ICANON;
        if (echo == TERM_ECHO) {
            mode.c_lflag |= ECHO;
        } else if (echo == TERM_ECHONL) {
            mode.c_lflag |= ECHONL;
        }
        int err_fd = stderr_on_terminal ? terminal : fileno(err_file);
        dsd_console_line_state saved_state = DSD_CONSOLE_LINE_CLOSED;
        pthread_t person;
        int person_started = 0;
        if (tcsetattr(terminal, TCSANOW, &mode) == 0 && dsd_dup2(terminal, DSD_STDIN_FILENO) >= 0
            && dsd_console_redirect(stderr_to_fd, &err_fd, DSD_CONSOLE_LINE_CLOSED, &saved_state) == 0) {
            clearerr(stdin);
            out->available = 1;
            if (stderr_on_terminal) {
                person_started = pthread_create(&person, NULL, typist_answer, &t) == 0 ? 1 : 0;
            } else {
                person_started = write(t.master, "1\n", 2U) == 2 ? 2 : 0;
            }
            if (person_started != 0) {
                reset_devices();
                DSD_MEMSET(&opts, 0, sizeof opts);
                dsd_bootstrap_choose_audio_output(&opts);
                out->state = dsd_console_test_state();
                DSD_DIAG_FPRINTF(stderr, "NOTICE: next\n");
                out->ran = strcmp(opts.audio_out_dev, "pulse:output-one") == 0;
            }
            (void)dsd_console_redirect(stderr_to_fd, &saved_err, saved_state, NULL);
        }
        if (person_started == 1) {
            (void)pthread_join(person, NULL);
            out->typist_failed = t.failed;
        }
        (void)dsd_dup2(saved_in, DSD_STDIN_FILENO);
        clearerr(stdin);
        if (stderr_on_terminal) {
            if (t.master >= 0) {
                while (typist_read(&t, 100)) {}
            }
            DSD_SNPRINTF(out->shown, sizeof out->shown, "%s", t.shown);
        } else if (err_file != NULL && fseek(err_file, 0L, SEEK_SET) == 0) {
            const size_t n = fread(out->shown, 1U, sizeof out->shown - 1U, err_file);
            out->shown[n] = '\0';
        }
    }
    if (err_file != NULL) {
        (void)fclose(err_file);
    }
    if (saved_err >= 0) {
        (void)dsd_close(saved_err);
    }
    if (saved_in >= 0) {
        (void)dsd_close(saved_in);
    }
    if (terminal >= 0) {
        (void)close(terminal);
    }
    if (t.master >= 0) {
        (void)close(t.master);
    }
}

/* One picker row: 0 when it ran, 1 when its typist failed or the picker did not pick (each a test failure). */
static int
picker_row(const char* tag, const picker_on_terminal* run) {
    if (run->typist_failed) {
        DSD_FPRINTF(stderr, "%s: the question never showed on the terminal; shown: '%s'\n", tag, run->shown);
        return 1;
    }
    return expect_int(tag, run->ran, 1);
}

static int
expect_contains(const char* tag, const char* text, const char* needle) {
    if (strstr(text, needle) == NULL) {
        DSD_FPRINTF(stderr, "%s: '%s' not in '%s'\n", tag, needle, text);
        return 1;
    }
    return 0;
}

/* #1037: the terminal echoes an answer typed on it, newline included, so the prompt's line is closed and the next
   diagnostic needs no separator; a canonical terminal with only ECHONL echoes the newline alone, which closes it too.
   With echo off, or stderr in a file, nothing closed the line: the diagnostic gets one. A typist that never sees the
   question is a failure, not a missing pseudo-terminal. */
static int
test_typed_answer_closes_the_prompt_line_only_when_echoed(void) {
    int rc = 0;
    picker_on_terminal run;

    pick_on_terminal(TERM_ECHO, 1, &run);
    if (!run.available) {
        DSD_FPRINTF(stderr, "no pseudo-terminal here: the answer line rows are skipped\n");
        return 0;
    }
    rc |= picker_row("echo: ran", &run);
    rc |= expect_int("echo: line state", (int)run.state, (int)DSD_CONSOLE_LINE_CLOSED);
    rc |= expect_contains("echo: shown", run.shown, "Select output sink [0]: 1\r\nNOTICE: next\r\n");

    pick_on_terminal(TERM_ECHONL, 1, &run);
    rc |= picker_row("newline echo: ran", &run);
    rc |= expect_int("newline echo: line state", (int)run.state, (int)DSD_CONSOLE_LINE_CLOSED);
    rc |= expect_contains("newline echo: shown", run.shown, "Select output sink [0]: \r\nNOTICE: next\r\n");

    pick_on_terminal(TERM_SILENT, 1, &run);
    rc |= picker_row("no echo: ran", &run);
    rc |= expect_int("no echo: line state", (int)run.state, (int)DSD_CONSOLE_LINE_OPEN);
    rc |= expect_contains("no echo: shown", run.shown, "Select output sink [0]: \r\nNOTICE: next\r\n");

    pick_on_terminal(TERM_ECHO, 0, &run);
    rc |= picker_row("stderr in a file: ran", &run);
    rc |= expect_int("stderr in a file: line state", (int)run.state, (int)DSD_CONSOLE_LINE_OPEN);
    rc |= expect_contains("stderr in a file: shown", run.shown, "Select output sink [0]: \nNOTICE: next\n");
    return rc;
}
#endif

int
main(void) {
    int rc = 0;

    rc |= test_enumeration_failure_uses_default_devices();
#if !defined(_WIN32)
    rc |= test_output_selection_defaults_and_clamps();
    rc |= test_input_selection_defaults_and_clamps();
    rc |= test_too_long_name_is_not_pickable();
    rc |= test_typed_answer_closes_the_prompt_line_only_when_echoed();
#else
    DSD_FPRINTF(stderr, "stdin redirection coverage skipped on Windows\n");
#endif

    if (rc == 0) {
        printf("RUNTIME_BOOTSTRAP_AUDIO: OK\n");
    }
    return rc;
}

// NOLINTEND(bugprone-unsafe-functions,cert-msc24-c,cert-msc33-c,clang-analyzer-unix.Errno)
