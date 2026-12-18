// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * The staging queue that holds the P25 SM log, the event log (-J) and the frame log until a run's outputs open
 * (issue #1023): order across sinks and inside one shared file, whole event entries, the overflow latch and its
 * per-sink markers, an allocation failure, discard, consecutive sessions and the DIRECT default.
 */

#include <dsd-neo/core/events.h>
#include <dsd-neo/core/file_io.h>
#include <dsd-neo/core/init.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/staged_text.h>
#include <dsd-neo/core/state.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "dsd-neo/platform/file_compat.h"
#include "dsd-neo/platform/platform.h"
#include "dsd-neo/runtime/log.h"
#include "staged_text_test_support.h"
#include "test_support.h"

static dsd_opts* g_opts;
static dsd_state* g_state;
static Event_History_I g_history[2];
static char g_dir[DSD_TEST_PATH_MAX];
static int g_failures;

static const char* const k_files[] = {"sm.log", "frame.log", "events.log", "shared.log", "direct.log", NULL};

#define EXPECT(cond, ...)                                                                                              \
    do {                                                                                                               \
        if (!(cond)) {                                                                                                 \
            DSD_FPRINTF(stderr, "%s:%d: ", __func__, __LINE__);                                                        \
            DSD_FPRINTF(stderr, __VA_ARGS__);                                                                          \
            DSD_FPRINTF(stderr, "\n");                                                                                 \
            g_failures++;                                                                                              \
        }                                                                                                              \
    } while (0)

static void
path_in_dir(char* out, size_t out_size, const char* leaf) {
    if (dsd_test_path_join(out, out_size, g_dir, leaf) != 0) {
        DSD_FPRINTF(stderr, "path_join(%s) failed\n", leaf);
        exit(1);
    }
}

static int
file_exists(const char* path) {
    FILE* f = dsd_fopen_private(path, "rb");
    if (f == NULL) {
        return 0;
    }
    (void)fclose(f);
    return 1;
}

/* The whole file, NUL-terminated, or NULL when it cannot be read. The caller frees it. Read in text mode: the logs are
   written in text mode, so on Windows their lines end in CRLF on disk. */
static char*
read_file(const char* path) {
    FILE* f = dsd_fopen_private(path, "r");
    if (f == NULL) {
        return NULL;
    }
    const size_t cap = DSD_STAGED_TEXT_LIMIT_BYTES * 2U;
    char* buf = (char*)calloc(cap + 1U, 1U);
    if (buf != NULL) {
        size_t n = fread(buf, 1U, cap, f);
        buf[n] = '\0';
    }
    (void)fclose(f);
    return buf;
}

static int
count_lines(const char* text) {
    int lines = 0;
    for (const char* p = text; *p != '\0'; p++) {
        if (*p == '\n') {
            lines++;
        }
    }
    return lines;
}

static void
close_streams(void) {
    dsd_frame_log_close(g_opts);
    dsd_p25_sm_log_close(g_opts);
}

static void
remove_files(void) {
    for (size_t i = 0; k_files[i] != NULL; i++) {
        char path[DSD_TEST_PATH_MAX];
        path_in_dir(path, sizeof path, k_files[i]);
        (void)dsd_remove_file(path);
    }
}

/* Fresh options (DIRECT, nothing open) with each sink pointed at its own file in the test folder, or at one file. */
static void
reset_fixture(const char* sm, const char* frame, const char* events) {
    close_streams();
    remove_files();
    DSD_MEMSET(g_opts, 0, sizeof *g_opts);
    initOpts(g_opts);
    DSD_MEMSET(g_state, 0, sizeof *g_state);
    DSD_MEMSET(g_history, 0, sizeof g_history);
    g_state->event_history_s = g_history;
    path_in_dir(g_opts->p25_sm_log_file, sizeof g_opts->p25_sm_log_file, sm);
    path_in_dir(g_opts->frame_log_file, sizeof g_opts->frame_log_file, frame);
    path_in_dir(g_opts->event_out_file, sizeof g_opts->event_out_file, events);
}

/* One event-log entry: its rendered line, then a detail line for each of @p text and @p alias that is not NULL. */
static void
log_event(const char* tag, const char* text, const char* alias) {
    Event_History* row = &g_history[0].Event_History_Items[0];
    DSD_MEMSET(row, 0, sizeof *row);
    if (text != NULL) {
        DSD_SNPRINTF(row->text_message, sizeof row->text_message, "%s", text);
    }
    if (alias != NULL) {
        DSD_SNPRINTF(row->alias, sizeof row->alias, "%s", alias);
    }
    char line[256];
    DSD_SNPRINTF(line, sizeof line, "2026-01-02 03:04:05 %s;", tag);
    write_event_to_log_file(g_opts, g_state, 0, 0, line);
}

/* 1 when each of @p tags occurs in @p text, in that order. */
static int
in_order(const char* text, const char* const* tags) {
    const char* from = text;
    for (size_t i = 0; tags[i] != NULL; i++) {
        const char* at = strstr(from, tags[i]);
        if (at == NULL) {
            DSD_FPRINTF(stderr, "'%s' missing or out of order in:\n%s\n", tags[i], text);
            return 0;
        }
        from = at + strlen(tags[i]);
    }
    return 1;
}

static void
expect_file_lines(const char* leaf, const char* const* tags, int lines) {
    char path[DSD_TEST_PATH_MAX];
    path_in_dir(path, sizeof path, leaf);
    char* text = read_file(path);
    EXPECT(text != NULL, "%s was not written", leaf);
    if (text == NULL) {
        return;
    }
    EXPECT(in_order(text, tags), "%s: records out of order", leaf);
    EXPECT(count_lines(text) == lines, "%s: %d lines, want %d", leaf, count_lines(text), lines);
    free(text);
}

static void
expect_file_lacks(const char* leaf, const char* needle) {
    char path[DSD_TEST_PATH_MAX];
    path_in_dir(path, sizeof path, leaf);
    char* text = read_file(path);
    EXPECT(text != NULL && strstr(text, needle) == NULL, "%s holds '%s'", leaf, needle);
    free(text);
}

static void
expect_no_file(const char* leaf) {
    char path[DSD_TEST_PATH_MAX];
    path_in_dir(path, sizeof path, leaf);
    EXPECT(!file_exists(path), "%s exists", leaf);
}

static void
test_direct_is_the_default(void) {
    reset_fixture("sm.log", "frame.log", "events.log");
    EXPECT(dsd_staged_text_is_staging() == 0, "staging without begin");
    dsd_staged_text_activate(g_opts); /* Not staging: nothing happens. */
    dsd_frame_logf(g_opts, "direct-frame");
    dsd_p25_sm_logf(g_opts, "event=direct");
    EXPECT(dsd_p25_sm_log_generation(g_opts) != 0U, "a direct SM record did not open the log");
    log_event("direct-event", NULL, NULL);
    close_streams();
    const char* const frame[] = {"direct-frame", NULL};
    const char* const sm[] = {"event=direct", NULL};
    const char* const events[] = {"direct-event", NULL};
    expect_file_lines("frame.log", frame, 1);
    expect_file_lines("sm.log", sm, 1);
    expect_file_lines("events.log", events, 1);
}

static void
test_order_across_sinks(void) {
    reset_fixture("sm.log", "frame.log", "events.log");
    dsd_staged_text_begin();
    EXPECT(dsd_staged_text_is_staging() == 1, "begin did not stage");
    dsd_p25_sm_logf(g_opts, "event=sm-1\tkey=%d", 1);
    dsd_frame_logf(g_opts, "frame-1");
    log_event("event-1", NULL, NULL);
    dsd_p25_sm_logf(g_opts, "event=sm-2");
    dsd_frame_logf(g_opts, "frame-2");
    EXPECT(dsd_p25_sm_log_generation(g_opts) == 0U, "the SM log has a generation while staging");
    expect_no_file("sm.log");
    expect_no_file("frame.log");
    expect_no_file("events.log");

    dsd_staged_text_activate(g_opts);
    EXPECT(dsd_staged_text_is_staging() == 0, "activate left staging on");
    EXPECT(dsd_p25_sm_log_generation(g_opts) != 0U, "activation did not open the SM log");
    dsd_p25_sm_logf(g_opts, "event=sm-3");
    dsd_frame_logf(g_opts, "frame-3");
    close_streams();

    /* Sanitising and the stamp happen as the record is logged. */
    const char* const sm[] = {"event=sm-1 key=1", "event=sm-2", "event=sm-3", NULL};
    const char* const frame[] = {"frame-1", "frame-2", "frame-3", NULL};
    const char* const events[] = {"2026-01-02 03:04:05 event-1; \n", NULL};
    expect_file_lines("sm.log", sm, 3);
    expect_file_lines("frame.log", frame, 3);
    expect_file_lines("events.log", events, 1);
}

static void
test_shared_file_keeps_order(void) {
    reset_fixture("shared.log", "shared.log", "shared.log");
    /* Fully buffered retained streams (as _IOLBF is on Windows), so only the replay's flushes keep the order. */
    char path[DSD_TEST_PATH_MAX];
    path_in_dir(path, sizeof path, "shared.log");
    g_opts->p25_sm_log_f = dsd_fopen_private(path, "a");
    g_opts->frame_log_f = dsd_fopen_private(path, "a");
    EXPECT(g_opts->p25_sm_log_f != NULL && g_opts->frame_log_f != NULL, "cannot open %s", path);
    if (g_opts->p25_sm_log_f == NULL || g_opts->frame_log_f == NULL) {
        close_streams();
        return;
    }
    (void)setvbuf(g_opts->p25_sm_log_f, NULL, _IOFBF, 65536);
    (void)setvbuf(g_opts->frame_log_f, NULL, _IOFBF, 65536);
    dsd_staged_text_begin();
    dsd_p25_sm_logf(g_opts, "event=r1");
    dsd_frame_logf(g_opts, "r2");
    log_event("r3", "r3-text", NULL);
    dsd_p25_sm_logf(g_opts, "event=r4");
    dsd_p25_sm_logf(g_opts, "event=r5");
    dsd_frame_logf(g_opts, "r6");
    dsd_p25_sm_logf(g_opts, "event=r7");
    dsd_staged_text_activate(g_opts);
    log_event("r8", NULL, NULL);
    close_streams();

    const char* const tags[] = {
        "event=r1", " r2\n", "r3;", "Text: r3-text", "event=r4", "event=r5", " r6\n", "event=r7", "r8;", NULL,
    };
    expect_file_lines("shared.log", tags, 9);
}

static void
test_event_entry_is_one_record(void) {
    /* The same entries written through and staged give the same bytes: the rendered line and both detail lines. */
    /* A rendered line longer than the writer's stack buffer takes its heap path. */
    enum { k_long = 13000 };

    char* long_line = (char*)malloc((size_t)k_long + 32U);
    EXPECT(long_line != NULL, "out of memory");
    if (long_line == NULL) {
        return;
    }
    DSD_SNPRINTF(long_line, (size_t)k_long + 32U, "2026-01-02 03:04:05 long-");
    const size_t head = strlen(long_line);
    DSD_MEMSET(long_line + head, 'L', (size_t)k_long);
    DSD_SNPRINTF(long_line + head + k_long, 2U, ";");

    reset_fixture("sm.log", "frame.log", "direct.log");
    log_event("whole", "hello", "Unit 7");
    DSD_MEMSET(&g_history[0].Event_History_Items[0], 0, sizeof g_history[0].Event_History_Items[0]);
    write_event_to_log_file(g_opts, g_state, 0, 0, long_line);
    path_in_dir(g_opts->event_out_file, sizeof g_opts->event_out_file, "events.log");
    dsd_staged_text_begin();
    log_event("whole", "hello", "Unit 7");
    DSD_MEMSET(&g_history[0].Event_History_Items[0], 0, sizeof g_history[0].Event_History_Items[0]);
    write_event_to_log_file(g_opts, g_state, 0, 0, long_line);
    free(long_line);
    expect_no_file("events.log");
    dsd_frame_logf(g_opts, "after");
    dsd_staged_text_activate(g_opts);
    close_streams();

    char direct_path[DSD_TEST_PATH_MAX];
    char staged_path[DSD_TEST_PATH_MAX];
    path_in_dir(direct_path, sizeof direct_path, "direct.log");
    path_in_dir(staged_path, sizeof staged_path, "events.log");
    char* direct = read_file(direct_path);
    char* staged = read_file(staged_path);
    EXPECT(direct != NULL && staged != NULL, "an event log is missing");
    if (direct != NULL && staged != NULL) {
        EXPECT(strcmp(direct, staged) == 0, "staged entry differs:\n%s\nfrom:\n%s", staged, direct);
        const char* const tags[] = {"whole;", "Text: hello", "Talker Alias: Unit 7", "LLLL; \n", NULL};
        EXPECT(in_order(staged, tags), "entry lines out of order");
        EXPECT(count_lines(staged) == 4, "entries have %d lines, want 4", count_lines(staged));
    }
    free(direct);
    free(staged);
}

static void
test_overflow_latches_with_markers(void) {
    reset_fixture("sm.log", "frame.log", "events.log");

    /* Each frame record is "<date> <time> <line>\n": 21 bytes around a 4000-byte line. */
    enum { k_line = 4000, k_record = k_line + 21 };

    char* line = (char*)malloc((size_t)k_line + 1U);
    EXPECT(line != NULL, "out of memory");
    if (line == NULL) {
        return;
    }
    DSD_MEMSET(line, 'x', (size_t)k_line);
    line[k_line] = '\0';
    const int fit = (int)(DSD_STAGED_TEXT_LIMIT_BYTES / (size_t)k_record);
    const size_t room = DSD_STAGED_TEXT_LIMIT_BYTES - (size_t)fit * (size_t)k_record;

    dsd_test_capture_stderr cap;
    EXPECT(dsd_test_capture_stderr_begin(&cap, "staged_text_warn") == 0, "stderr capture failed");
    DSD_MEMCPY(line, "kept", 4);
    dsd_staged_text_begin();
    for (int i = 0; i < fit; i++) {
        dsd_frame_logf(g_opts, "%s", line);
    }
    /* An event entry whose detail line takes it past the bound: no part of it is kept. */
    char* text = (char*)calloc(room + 100U, 1U);
    EXPECT(text != NULL, "out of memory");
    if (text != NULL) {
        DSD_MEMSET(text, 't', room + 50U);
        log_event("too-big", text, NULL);
        free(text);
    }
    /* Small enough for the room that is left, but overflow is latched. */
    dsd_p25_sm_logf(g_opts, "event=late");
    dsd_frame_logf(g_opts, "late-1");
    dsd_frame_logf(g_opts, "late-2");
    dsd_staged_text_activate(g_opts);
    close_streams();
    (void)dsd_test_capture_stderr_end(&cap);
    char err[2048];
    (void)dsd_test_capture_stderr_read(&cap, err, sizeof err);
    free(line);

    const char* const frame[] = {"kept", "2 records were dropped before decoding started", NULL};
    const char* const sm[] = {"event=log_staging_overflow dropped=1", NULL};
    const char* const events[] = {"1 records were dropped before decoding started \n", NULL};
    expect_file_lines("frame.log", frame, fit + 1);
    expect_file_lines("sm.log", sm, 1);
    expect_file_lines("events.log", events, 1);
    expect_file_lacks("frame.log", "late-");
    expect_file_lacks("events.log", "too-big");
    expect_file_lacks("events.log", "Text:");
    EXPECT(strstr(err, "4 log records were dropped before decoding started") != NULL, "no warning: %s", err);
}

static int g_fail_alloc;

static void*
test_alloc(size_t size) {
    return g_fail_alloc ? NULL : malloc(size);
}

static void
test_allocation_failure_latches(void) {
    reset_fixture("sm.log", "frame.log", "events.log");
    dsd_test_quiet_stderr quiet;
    (void)dsd_test_quiet_stderr_begin(&quiet);
    dsd_staged_text_test_set_alloc(test_alloc);
    dsd_staged_text_begin();
    dsd_frame_logf(g_opts, "a1");
    g_fail_alloc = 1;
    dsd_p25_sm_logf(g_opts, "event=a2");
    g_fail_alloc = 0;
    dsd_frame_logf(g_opts, "a3");
    log_event("a4", NULL, NULL);
    dsd_staged_text_activate(g_opts);
    dsd_staged_text_test_set_alloc(NULL);
    close_streams();
    (void)dsd_test_quiet_stderr_end(&quiet);

    const char* const frame[] = {"a1", "1 records were dropped before decoding started", NULL};
    const char* const sm[] = {"event=log_staging_overflow dropped=1", NULL};
    const char* const events[] = {"1 records were dropped before decoding started", NULL};
    expect_file_lines("frame.log", frame, 2);
    expect_file_lines("sm.log", sm, 1);
    expect_file_lines("events.log", events, 1);
}

static void
test_discard_and_next_session(void) {
    reset_fixture("sm.log", "frame.log", "events.log");
    dsd_test_quiet_stderr quiet;
    (void)dsd_test_quiet_stderr_begin(&quiet);
    /* Session 1 never starts, and it had latched overflow. */
    dsd_staged_text_test_set_alloc(test_alloc);
    dsd_staged_text_begin();
    dsd_p25_sm_logf(g_opts, "event=s1");
    dsd_frame_logf(g_opts, "s1-frame");
    log_event("s1-event", "s1-text", NULL);
    g_fail_alloc = 1;
    dsd_frame_logf(g_opts, "s1-lost");
    g_fail_alloc = 0;
    dsd_staged_text_test_set_alloc(NULL);
    dsd_staged_text_discard();
    EXPECT(dsd_staged_text_is_staging() == 0, "discard left staging on");
    dsd_staged_text_activate(g_opts);
    expect_no_file("sm.log");
    expect_no_file("frame.log");
    expect_no_file("events.log");
    EXPECT(dsd_p25_sm_log_generation(g_opts) == 0U, "discard opened the SM log");

    /* Session 2 starts clean: only its own records, no marker; then DIRECT writes follow them. */
    dsd_staged_text_begin();
    dsd_frame_logf(g_opts, "s2-frame");
    dsd_p25_sm_logf(g_opts, "event=s2");
    dsd_staged_text_activate(g_opts);
    dsd_frame_logf(g_opts, "s2-direct");
    dsd_staged_text_activate(g_opts); /* A second activation writes nothing again. */
    close_streams();
    (void)dsd_test_quiet_stderr_end(&quiet);

    const char* const frame[] = {"s2-frame", "s2-direct", NULL};
    const char* const sm[] = {"event=s2", NULL};
    expect_file_lines("frame.log", frame, 2);
    expect_file_lines("sm.log", sm, 1);
    expect_no_file("events.log");
}

#if !DSD_PLATFORM_WIN_NATIVE
/* The write-failure lines each retained sink reported, through the log tap. */
static int g_sm_failures_said;
static int g_frame_failures_said;

static void
count_failure_lines(dsd_neo_log_level_t level, const char* text, void* ctx) {
    (void)level;
    (void)ctx;
    if (text != NULL && strstr(text, "Failed writing P25 SM log file") != NULL) {
        g_sm_failures_said++;
    }
    if (text != NULL && strstr(text, "Failed writing frame log file") != NULL) {
        g_frame_failures_said++;
    }
}

/* Both retained sinks on a device that refuses every flush (/dev/full), fully buffered so each record goes into the
   buffer, with their records alternating: each sink's failure is said once in the replay, not once per flush. */
static void
test_persistent_failure_is_said_once(void) {
    reset_fixture("sm.log", "frame.log", "events.log");
    DSD_SNPRINTF(g_opts->p25_sm_log_file, sizeof g_opts->p25_sm_log_file, "%s", "/dev/full");
    DSD_SNPRINTF(g_opts->frame_log_file, sizeof g_opts->frame_log_file, "%s", "/dev/full");
    g_opts->event_out_file[0] = '\0';
    FILE* probe = dsd_fopen_private("/dev/full", "a");
    if (probe == NULL) {
        DSD_FPRINTF(stderr, "no /dev/full: the persistent-failure case is skipped\n");
        return;
    }
    (void)fclose(probe);
    /* Fully buffered, as the logs' line buffering is on Windows: every reopened stream takes a record into its buffer. */
    dsd_staged_text_test_set_log_buffer_mode(_IOFBF);
    g_sm_failures_said = 0;
    g_frame_failures_said = 0;
    dsd_neo_log_set_tap(count_failure_lines, NULL);
    dsd_staged_text_begin();
    for (int i = 0; i < 3; i++) {
        dsd_p25_sm_logf(g_opts, "event=full-%d", i);
        dsd_frame_logf(g_opts, "full-%d", i);
    }
    dsd_staged_text_activate(g_opts);
    dsd_neo_log_set_tap(NULL, NULL);
    close_streams();
    dsd_staged_text_test_set_log_buffer_mode(-1);
    EXPECT(g_sm_failures_said == 1, "SM log failure said %d times, want 1", g_sm_failures_said);
    EXPECT(g_frame_failures_said == 1, "frame log failure said %d times, want 1", g_frame_failures_said);
}
#endif

int
main(void) {
    if (dsd_test_mkdtemp(g_dir, sizeof g_dir, "dsdneo_staged_text") == NULL) {
        DSD_FPRINTF(stderr, "mkdtemp failed: %s\n", strerror(errno));
        return 1;
    }
    g_opts = (dsd_opts*)calloc(1, sizeof *g_opts);
    g_state = (dsd_state*)calloc(1, sizeof *g_state);
    if (g_opts == NULL || g_state == NULL) {
        DSD_FPRINTF(stderr, "out of memory\n");
        free(g_opts);
        free(g_state);
        return 1;
    }
    initOpts(g_opts);
    test_direct_is_the_default();
    test_order_across_sinks();
    test_shared_file_keeps_order();
    test_event_entry_is_one_record();
    test_overflow_latches_with_markers();
    test_allocation_failure_latches();
    test_discard_and_next_session();
#if !DSD_PLATFORM_WIN_NATIVE
    test_persistent_failure_is_said_once();
#endif

    close_streams();
    free(g_state);
    free(g_opts);
    if (dsd_test_remove_temp_dir(g_dir, k_files) != 0) {
        DSD_FPRINTF(stderr, "a file was left in %s\n", g_dir);
        g_failures++;
    }
    if (g_failures != 0) {
        DSD_FPRINTF(stderr, "%d check(s) failed\n", g_failures);
        return 1;
    }
    return 0;
}
